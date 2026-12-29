/* poki_stt_whisper.c - Optional offline Whisper speech-to-text engine.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This is the ONLY translation unit that includes whisper.h. It wraps a
 * locally supplied whisper.cpp GGML model for open-vocabulary transcription
 * of canonical 16 kHz mono S16LE PCM:
 *
 *   canonical PCM (int16) --> validated GGML model file (O_NOFOLLOW, bounded)
 *          |                             |
 *          v                             v
 *   float samples [-1,1] ------ whisper_full() greedy decode
 *          |                             |
 *          +---------------------------> token text + token probabilities
 *                                        |
 *                                        v
 *                            UTF-8/control sanitized transcript
 *                            + mean token confidence percent
 *
 * Model loading validates the file descriptor before whisper.cpp sees it:
 * regular file, bounded size, little-endian GGML magic, and exact sequential
 * reads. No audio, model data, or transcript is logged or written to disk.
 * whisper.cpp's global logger is redirected to a no-op because its default
 * logger writes to stderr and its messages are global mutable state.
 *
 * Compiled only with WITH_WHISPER=1; see scripts/setup-whisper.sh.
 */

#include "poki_stt_internal.h"

#include "poki_mem.h"

#include <whisper.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* =============================================================================
 * Constants and engine-private state
 * ==========================================================================*/

/* GGML file magic 0x67676d6c stored as four little-endian bytes ("lmgg"). */
#define POKI_STT_WHISPER_MAGIC 0x67676d6cu

/* Smallest possible GGML Whisper model header (magic + dimensions). */
#define POKI_STT_WHISPER_MODEL_MIN_BYTES 16u

/* Upper bound on a model file. Small quantized models are 30..200 MiB; this
 * leaves room for medium q5 (about 540 MiB) while bounding hostile files. */
#define POKI_STT_WHISPER_MODEL_MAX_BYTES (1024u * 1024u * 1024u)

/* Minimum RMS level of an utterance, in dBFS, before Whisper is invoked.
 * VAD can trigger on a soft syllable or room hiss; feeding near-silence to a
 * tiny model produces confident hallucinations ("Poki" heard in static).
 * Spoken commands are typically -35 dBFS or louder, so -52 dBFS rejects
 * sub-threshold hiss without rejecting quiet speech. */
#define POKI_STT_WHISPER_MIN_RMS_DB -52

/* Whisper's `initial_prompt` is static vocabulary conditioning, not a command
 * interpreter: it only biases token probabilities toward the words in the
 * deterministic phrase tables, which sharply improves tiny-model accuracy on
 * short Italian/English commands. It is used only when stt.language is fixed,
 * so "auto" never biases language detection. Each string ends with a period
 * so the decoder treats it as completed context. */
#define POKI_STT_WHISPER_PROMPT_IT                                                                 \
    "Poki. Che ore sono? Che giorno e oggi? Alza il volume. Abbassa il volume. "                   \
    "Volume al 50. Metti il muto. Togli il muto. Metti in pausa. Metti play. "                     \
    "Traccia successiva. Traccia precedente."
#define POKI_STT_WHISPER_PROMPT_EN                                                                 \
    "Poki. What time is it? What date is it? Volume up. Volume down. "                             \
    "Set the volume to 50. Mute. Unmute. Pause. Play. Next track. Previous track."

/* whisper_context and fixed float conversion buffer. Audio scratch is sized
 * once here; whisper_full() itself allocates its working buffers internally,
 * which is why the daemon keeps this engine off the audio callback and on the
 * main/worker thread. */
typedef struct sttWhisper {
    struct whisper_context *ctx; /* Loaded GGML model, owned. */
    float *samples;              /* POKI_STT_MAX_SAMPLES floats, owned. */
    int multilingual;            /* 1 when the model has language tokens. */
} sttWhisper;

/* Sequential reader passed to whisper_init_with_params(). All fields are
 * owned by whisperOpen() and remain valid until whisper.cpp closes the
 * loader. `bad` records truncation, I/O errors, or malformed probes; `close`
 * may run before whisperOpen() checks those flags. */
typedef struct whisperFile {
    int fd;                 /* Open model descriptor, or -1 when closed. */
    size_t size;            /* File size from fstat, in bytes. */
    size_t pos;             /* Sequential read offset, 0..size. */
    size_t eof_probe_bytes; /* 0, 4, 8, or 12 while reading EOF sentinel. */
    int bad;                /* 1 when any read or EOF probe was malformed. */
    int io_error;           /* 1 when read(2) itself failed with an error. */
} whisperFile;

/* =============================================================================
 * Loader and log isolation
 * ==========================================================================*/

/* Redirect whisper.cpp/ggml logs to /dev/null. The library has no getter for
 * the previous callback, and this engine is the only whisper.cpp user in the
 * process, so setting the global sink once at open is sufficient. */
static void whisperDiscardLog(enum ggml_log_level level, const char *text, void *user_data) {
    (void)level;
    (void)text;
    (void)user_data;
}

/* Close the model descriptor once. Safe when already closed. */
static void whisperFileClose(whisperFile *f) {
    if (f == NULL || f->fd < 0) return;
    (void)close(f->fd); /* Cleanup path: nothing useful to do on close error. */
    f->fd = -1;
}

/* Sequential read callback for whisper_model_loader.
 *
 * whisper.cpp ignores short-read return values, so missing bytes are zeroed
 * and flagged in `bad`; whisperOpen() rejects the context after init if the
 * flag is set. The only accepted short read is the final 12-byte tensor-header
 * probe (three uint32 reads at exact EOF), which is how whisper.cpp detects
 * the end of the weight table. */
static size_t whisperFileRead(void *ctx, void *output, size_t read_size) {
    whisperFile *f = (whisperFile *)ctx;
    unsigned char *dst = (unsigned char *)output;
    size_t done = 0;

    if (f == NULL || dst == NULL || read_size == 0) return 0;
    if (f->pos >= f->size) {
        if (read_size == sizeof(uint32_t) && f->eof_probe_bytes <= 8u) {
            f->eof_probe_bytes += read_size;
            memset(dst, 0, read_size);
            return 0;
        }
        f->bad = 1;
        memset(dst, 0, read_size);
        return 0;
    }
    if (f->size - f->pos < read_size) {
        f->bad = 1;
        memset(dst, 0, read_size);
        return 0;
    }
    while (done < read_size) {
        ssize_t got = read(f->fd, dst + done, read_size - done);
        if (got < 0) {
            if (errno == EINTR) continue;
            f->bad = 1;
            f->io_error = 1;
            break;
        }
        if (got == 0) {
            f->bad = 1;
            break;
        }
        done += (size_t)got;
    }
    if (done != read_size) {
        memset(dst + done, 0, read_size - done);
        return 0;
    }
    f->pos += read_size;
    return read_size;
}

/* Close callback wrapper matching whisper_model_loader's void (*)(void *)
 * signature without an incompatible function-pointer cast. */
static void whisperLoaderClose(void *ctx) {
    whisperFileClose((whisperFile *)ctx);
}

/* EOF callback for whisper_model_loader. Normal EOF happens only after the
 * three-word tensor-header probe. Anything else sets `bad` so a truncated
 * model cannot be mistaken for a short one. */
static bool whisperFileEof(void *ctx) {
    whisperFile *f = (whisperFile *)ctx;

    if (f == NULL) return true;
    if (f->pos >= f->size) {
        if (f->eof_probe_bytes == 12u) {
            f->eof_probe_bytes = 0;
            return true;
        }
        f->bad = 1;
        return true;
    }
    return false;
}

/* Open and validate `path`, leaving it positioned at byte 0. Checks
 * O_NOFOLLOW, regular file, size bounds, and the GGML magic before passing
 * the descriptor to whisper.cpp. */
static int whisperFileOpen(const char *path, whisperFile *f) {
    struct stat st;
    unsigned char magic[4];
    uint32_t magic_le = 0;
    size_t got = 0;

    memset(f, 0, sizeof(*f));
    f->fd = -1;
    if (path == NULL || path[0] == '\0') return POKI_EINVAL;
    f->fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (f->fd < 0) {
        if (errno == ENOENT) return POKI_ENOTFOUND;
        return errno == ELOOP ? POKI_EINVAL : POKI_EIO;
    }
    if (fstat(f->fd, &st) != 0) {
        whisperFileClose(f);
        return POKI_EIO;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size < (uintmax_t)POKI_STT_WHISPER_MODEL_MIN_BYTES ||
        (uintmax_t)st.st_size > (uintmax_t)POKI_STT_WHISPER_MODEL_MAX_BYTES ||
        (uintmax_t)st.st_size > (uintmax_t)SIZE_MAX) {
        whisperFileClose(f);
        return POKI_EPARSE;
    }
    while (got < sizeof(magic)) {
        ssize_t n = pread(f->fd, magic + got, sizeof(magic) - got, (off_t)got);
        if (n < 0) {
            if (errno == EINTR) continue;
            whisperFileClose(f);
            return POKI_EIO;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    if (got != sizeof(magic)) {
        whisperFileClose(f);
        return POKI_EPARSE;
    }
    magic_le = (uint32_t)magic[0] | ((uint32_t)magic[1] << 8) | ((uint32_t)magic[2] << 16) |
               ((uint32_t)magic[3] << 24);
    if (magic_le != POKI_STT_WHISPER_MAGIC) {
        whisperFileClose(f);
        return POKI_EPARSE;
    }
    f->size = (size_t)st.st_size;
    f->pos = 0;
    return POKI_OK;
}

/* =============================================================================
 * Transcript sanitization and confidence
 * ==========================================================================*/

/* Decode one strict UTF-8 code point. Returns its byte length (1..4), or 0
 * for overlong encodings, surrogates, out-of-range values, truncation, or
 * invalid continuation bytes. */
static size_t decodeUtf8(const unsigned char *s, size_t avail, uint32_t *cp) {
    unsigned char c = s[0];
    uint32_t v = 0;

    if (c < 0x80u) {
        *cp = c;
        return 1;
    }
    if (c >= 0xc2u && c <= 0xdfu) {
        if (avail < 2u || (s[1] & 0xc0u) != 0x80u) return 0;
        *cp = ((uint32_t)(c & 0x1fu) << 6) | (uint32_t)(s[1] & 0x3fu);
        return 2;
    }
    if (c >= 0xe0u && c <= 0xefu) {
        if (avail < 3u || (s[1] & 0xc0u) != 0x80u || (s[2] & 0xc0u) != 0x80u) return 0;
        v = ((uint32_t)(c & 0x0fu) << 12) | ((uint32_t)(s[1] & 0x3fu) << 6) |
            (uint32_t)(s[2] & 0x3fu);
        if (v < 0x800u || (v >= 0xd800u && v <= 0xdfffu)) return 0;
        *cp = v;
        return 3;
    }
    if (c >= 0xf0u && c <= 0xf4u) {
        if (avail < 4u || (s[1] & 0xc0u) != 0x80u || (s[2] & 0xc0u) != 0x80u ||
            (s[3] & 0xc0u) != 0x80u)
            return 0;
        v = ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(s[1] & 0x3fu) << 12) |
            ((uint32_t)(s[2] & 0x3fu) << 6) | (uint32_t)(s[3] & 0x3fu);
        if (v < 0x10000u || v > 0x10ffffu) return 0;
        *cp = v;
        return 4;
    }
    return 0;
}

/* Append output bytes while reserving one byte for the trailing NUL. Returns
 * POKI_OK or POKI_EFULL. */
static int transcriptEmit(char *out, size_t out_size, size_t *len, const unsigned char *src,
                          size_t n) {
    if (n >= out_size - *len) return POKI_EFULL;
    memcpy(out + *len, src, n);
    *len += n;
    out[*len] = '\0';
    return POKI_OK;
}

/* Sanitize all whisper segments into `text_out`: collapse ASCII whitespace
 * to single spaces, trim start/end, drop C0/C1 control code points and
 * invalid UTF-8 bytes, and append segments with one separating space. This
 * keeps terminal escapes and line-oriented log/IPC injection out of output,
 * and guarantees the emitted transcript is valid UTF-8. */
static int whisperCollectText(struct whisper_context *ctx, char *text_out, size_t text_size) {
    int n_segments = whisper_full_n_segments(ctx);
    int seg = 0;
    int pending_space = 0;
    size_t len = 0;

    text_out[0] = '\0';
    for (seg = 0; seg < n_segments; seg++) {
        const char *seg_text = whisper_full_get_segment_text(ctx, seg);
        const unsigned char *s = (const unsigned char *)(seg_text != NULL ? seg_text : "");
        size_t seg_len = strlen((const char *)s);
        size_t i = 0;

        if (len > 0) pending_space = 1;
        while (i < seg_len) {
            uint32_t cp = 0;
            size_t n = decodeUtf8(s + i, seg_len - i, &cp);
            int rc = POKI_OK;

            if (n == 0) {
                i += 1u; /* Skip one malformed UTF-8 byte. */
                continue;
            }
            if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\v' || cp == '\f') {
                if (len > 0) pending_space = 1;
                i += n;
                continue;
            }
            if (cp < 0x20u || cp == 0x7fu || (cp >= 0x80u && cp <= 0x9fu)) {
                i += n; /* Drop C0/DEL/C1 controls, including ESC. */
                continue;
            }
            if (pending_space) {
                static const unsigned char space = ' ';
                rc = transcriptEmit(text_out, text_size, &len, &space, 1u);
                if (rc != POKI_OK) return rc;
                pending_space = 0;
            }
            rc = transcriptEmit(text_out, text_size, &len, s + i, n);
            if (rc != POKI_OK) return rc;
            i += n;
        }
    }
    text_out[len] = '\0';
    return POKI_OK;
}

/* Return mean probability of non-special text tokens as 0..100 percent. No
 * text tokens yields 0, which also keeps silent/no-speech segments at zero. */
static int whisperConfidence(struct whisper_context *ctx) {
    int n_segments = whisper_full_n_segments(ctx);
    whisper_token eot = whisper_token_eot(ctx);
    float sum = 0.0f;
    size_t count = 0;
    int seg = 0;
    int conf = 0;

    for (seg = 0; seg < n_segments; seg++) {
        int n_tokens = whisper_full_n_tokens(ctx, seg);
        int tok = 0;
        for (tok = 0; tok < n_tokens; tok++) {
            whisper_token id = whisper_full_get_token_id(ctx, seg, tok);
            float p = 0.0f;

            if (id >= eot) continue; /* Skip special/timestamp tokens. */
            p = whisper_full_get_token_p(ctx, seg, tok);
            if (!(p >= 0.0f && p <= 1.0f)) continue;
            sum += p;
            count += 1u;
        }
    }
    if (count == 0) return 0;
    conf = (int)((sum / (float)count) * 100.0f + 0.5f);
    if (conf < 0) conf = 0;
    if (conf > 100) conf = 100;
    return conf;
}

/* Return 1 when `text` contains at least one Unicode letter or digit. Tiny
 * models occasionally emit punctuation-only hallucinations ("...", ",,")
 * on noise; such text must be treated as no transcript rather than a command
 * or an LLM question. Only ASCII letters/digits are required here because
 * every deterministic pattern and every supported language uses alphabetic
 * words, and non-ASCII scripts are still accepted by the >= 0x80 check. */
static int whisperHasWord(const char *text) {
    const unsigned char *s = (const unsigned char *)text;
    size_t i = 0;

    if (s == NULL) return 0;
    for (i = 0; s[i] != '\0'; i++) {
        if ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
            (s[i] >= '0' && s[i] <= '9') || s[i] >= 0x80u)
            return 1;
    }
    return 0;
}

/* Return the static vocabulary prompt for a fixed language, or NULL when the
 * language is "auto" (so auto-detection is not biased toward one language). */
static const char *whisperPromptForLanguage(const char *language) {
    if (strcmp(language, "it") == 0) return POKI_STT_WHISPER_PROMPT_IT;
    if (strcmp(language, "en") == 0) return POKI_STT_WHISPER_PROMPT_EN;
    return NULL;
}

/* =============================================================================
 * Engine vtable implementation
 * ==========================================================================*/

/* Open a validated Whisper GGML model and allocate fixed scratch buffers. */
static int whisperOpen(pokiStt *stt, const char *model_path, const pokiSttConfig *cfg) {
    sttWhisper *w = NULL;
    whisperFile file;
    struct whisper_model_loader loader;
    struct whisper_context_params cparams;
    int rc = POKI_OK;

    if (stt == NULL || cfg == NULL) return POKI_EINVAL;
    memset(&file, 0, sizeof(file));
    file.fd = -1;
    w = (sttWhisper *)pokiCalloc(1, sizeof(*w));
    if (w == NULL) return POKI_ENOMEM;
    stt->impl = w;
    w->samples = (float *)pokiMalloc((size_t)POKI_STT_MAX_SAMPLES * sizeof(float));
    if (w->samples == NULL) {
        rc = POKI_ENOMEM;
        goto fail;
    }

    rc = whisperFileOpen(model_path, &file);
    if (rc != POKI_OK) goto fail;

    whisper_log_set(whisperDiscardLog, NULL);
    memset(&loader, 0, sizeof(loader));
    loader.context = &file;
    loader.read = whisperFileRead;
    loader.eof = whisperFileEof;
    loader.close = whisperLoaderClose;
    cparams = whisper_context_default_params();
    cparams.use_gpu = false; /* Local CPU model; no GPU stack is required. */
    w->ctx = whisper_init_with_params(&loader, cparams);
    /* whisper_init_with_params calls loader.close on both success and error. */
    whisperFileClose(&file);
    if (w->ctx == NULL || file.bad || file.eof_probe_bytes != 0) {
        rc = file.io_error ? POKI_EIO : POKI_EPARSE;
        goto fail;
    }
    w->multilingual = whisper_is_multilingual(w->ctx) ? 1 : 0;
    if (!w->multilingual && strcmp(cfg->language, "auto") != 0 &&
        strcmp(cfg->language, "en") != 0) {
        rc = POKI_EINVAL;
        goto fail;
    }
    return POKI_OK;

fail:
    whisperFileClose(&file);
    if (w->ctx != NULL) whisper_free(w->ctx);
    pokiFree(w->samples);
    pokiFree(w);
    stt->impl = NULL;
    return rc;
}

/* Free the loaded model and all engine-private buffers. */
static void whisperClose(pokiStt *stt) {
    sttWhisper *w = NULL;

    if (stt == NULL || stt->impl == NULL) return;
    w = (sttWhisper *)stt->impl;
    if (w->ctx != NULL) whisper_free(w->ctx);
    pokiFree(w->samples);
    pokiFree(w);
    stt->impl = NULL;
}

/* Transcribe one canonical PCM utterance with whisper.cpp. */
static int whisperTranscribe(pokiStt *stt, const int16_t *pcm, size_t sample_count, char *text_out,
                             size_t text_size, int *confidence) {
    sttWhisper *w = NULL;
    struct whisper_full_params params;
    int conf = 0;
    int trc = POKI_OK;
    size_t i = 0;
    double energy = 0.0;
    double rms_db = 0.0;

    if (stt == NULL || stt->impl == NULL || pcm == NULL || sample_count == 0 ||
        sample_count > POKI_STT_MAX_SAMPLES || text_out == NULL || text_size == 0)
        return POKI_EINVAL;
    if (confidence != NULL) *confidence = 0;
    text_out[0] = '\0';
    w = (sttWhisper *)stt->impl;

    /* Convert once and measure RMS in the same pass. Silence or sub-threshold
     * hiss never reaches Whisper: a tiny model otherwise hallucinates words
     * (including false wake words) out of noise. */
    for (i = 0; i < sample_count; i++) {
        float s = (float)pcm[i] * (1.0f / 32768.0f);
        w->samples[i] = s;
        energy += (double)s * (double)s;
    }
    energy /= (double)sample_count;
    if (energy > 0.0) {
        rms_db = 10.0 * log10(energy);
        if (rms_db < (double)POKI_STT_WHISPER_MIN_RMS_DB) return POKI_OK;
    } else {
        return POKI_OK; /* Digital silence. */
    }

    params = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    params.print_special = false;
    params.print_progress = false;
    params.print_realtime = false;
    params.print_timestamps = false;
    params.translate = false;
    params.no_context = true;
    params.no_timestamps = true;
    params.single_segment = true;
    params.detect_language = false;
    params.language = w->multilingual ? stt->cfg.language : "en";
    params.initial_prompt = w->multilingual ? whisperPromptForLanguage(stt->cfg.language) : NULL;

    trc = whisper_full(w->ctx, params, w->samples, (int)sample_count);
    if (trc != 0) return POKI_EIO;

    conf = whisperConfidence(w->ctx);
    if (confidence != NULL) *confidence = conf;
    if (conf < stt->cfg.min_confidence) return POKI_OK;

    trc = whisperCollectText(w->ctx, text_out, text_size);
    if (trc != POKI_OK) {
        text_out[0] = '\0';
        return trc;
    }
    if (!whisperHasWord(text_out)) {
        text_out[0] = '\0';
        if (confidence != NULL) *confidence = 0;
    }
    return POKI_OK;
}

/* Optional Whisper engine vtable exported to the registry in poki_stt.c. */
const pokiSttEngineOps pokiSttWhisperOps = {
    .name = "whisper",
    .open = whisperOpen,
    .close = whisperClose,
    .transcribe = whisperTranscribe,
};
