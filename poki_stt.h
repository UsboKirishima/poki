/* poki_stt.h - Speech-to-text engine interface.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Speech-to-text is pluggable behind a small vtable so poki can ship a
 * dependency-free local engine now and add opt-in local or cloud engines
 * later without touching the daemon's capture path.
 *
 * The built-in "native" engine is implemented from scratch in C:
 *
 *   16 kHz mono S16LE PCM
 *        |  pre-emphasis, 25 ms frames / 10 ms hop, Hann window
 *        v
 *   radix-2 FFT -> power spectrum -> 26 mel filters -> log -> DCT-II
 *        |  13 MFCCs per frame, utterance mean + std => 26-dim feature vector
 *        v
 *   tiny MLP (linear/ReLU layers + softmax), weights from a validated
 *   little-endian model file (see docs/STT.md)
 *        |
 *        v
 *   label text + confidence in percent
 *
 * When poki is built with WITH_WHISPER=1 an optional "whisper" engine wraps a
 * local whisper.cpp GGML model for open-vocabulary transcription:
 *
 *   16 kHz mono S16LE PCM -> float [-1,1] -> whisper.cpp encoder/decoder
 *        |  greedy decoding, language fixed or auto-detected
 *        v
 *   token text -> whitespace/UTF-8 sanitized transcript + mean confidence
 *
 * Both engines do no network I/O. Poki's own scratch buffers are sized in
 * Create() and Transcribe() allocates none of its own; the optional Whisper
 * library allocates its internal decoding buffers during the call. Threading:
 * an engine belongs to one thread (normally a worker or the main loop), not
 * the audio callback.
 */
#ifndef POKI_STT_H
#define POKI_STT_H

#include "poki_common.h"

#include <stddef.h>
#include <stdint.h>

/* =============================================================================
 * Configuration and limits
 * ==========================================================================*/

#define POKI_STT_SAMPLE_RATE_HZ 16000u                       /* Canonical input sample rate. */
#define POKI_STT_MAX_SAMPLES (60u * POKI_STT_SAMPLE_RATE_HZ) /* 60 s utterance cap. */
#define POKI_STT_MIN_CONFIDENCE_DEFAULT 50                   /* Percent required to emit text. */
#define POKI_STT_TEXT_MAX 2048u                              /* Recommended transcript buffer. */
#define POKI_STT_LANGUAGE_MAX 8u /* "auto" or a two-letter ISO-639-1 code, with NUL. */

/* Engine configuration. Zero-initialize then call pokiSttConfigInit(). */
typedef struct pokiSttConfig {
    int min_confidence;                   /* 0..100 percent; below this Transcribe emits "". */
    char language[POKI_STT_LANGUAGE_MAX]; /* "auto" (default) or e.g. "it", "en". */
} pokiSttConfig;

/* Opaque speech-to-text engine handle. */
typedef struct pokiStt pokiStt;

/* Fill `cfg` with defaults (min_confidence = 50, language = "auto"). NULL is
 * safe. */
POKI_API void pokiSttConfigInit(pokiSttConfig *cfg);

/* Return 1 when `language` is "auto" or a two-letter lowercase ISO-639-1
 * code, 0 otherwise. NULL and empty strings are invalid here (config code
 * fills an empty value with "auto" before validation). */
POKI_API int pokiSttLanguageValid(const char *language);

/* Return 1 if an engine named `engine` is compiled into the library.
 * "auto" is always available when at least one engine exists. */
POKI_API int pokiSttEngineAvailable(const char *engine);

/* Create a speech-to-text engine.
 *
 * Arguments:  engine is "native", "whisper" (when compiled), "auto", or
 *             NULL ("auto" selects the first engine that parses the model);
 *             model_path is the model file path (required for both engines);
 *             cfg may be NULL for defaults; min_confidence is clamped to
 *             0..100 and language must be "auto" (or empty), which becomes
 *             "auto", or a two-letter lowercase ISO-639-1 code. Engines that
 *             do not use the language still validate it, and single-language
 *             Whisper models only accept "en" (or "auto").
 *             out receives the handle on success and NULL on failure.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_ENOTFOUND (unknown engine or
 *             missing model file), POKI_EPARSE (invalid model), POKI_EFULL,
 *             POKI_ENOMEM, or POKI_EIO.
 * Ownership:  caller releases with pokiSttFree(). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiSttCreate(const char *engine, const char *model_path,
                                                   const pokiSttConfig *cfg, pokiStt **out);

/* Free an engine. NULL is safe. */
POKI_API void pokiSttFree(pokiStt *stt);

/* Transcribe one utterance of canonical 16 kHz mono S16LE PCM.
 *
 * `pcm` must not be NULL and `sample_count` must be 1..POKI_STT_MAX_SAMPLES
 * (60 s at 16 kHz). The engine does not modify the input. If the transcript's
 * confidence is below cfg.min_confidence, `text_out` receives an empty string
 * while `*confidence_out` still reports the raw confidence. Digital silence
 * also produces an empty string with confidence 0.
 *
 * Arguments:  stt is an engine; pcm/sample_count are input audio; text_out is
 *             caller-owned with `text_size` bytes; confidence_out may be NULL
 *             and receives 0..100.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EFULL (transcript does not fit), or
 *             POKI_EIO (engine inference failed).
 * Threading:  engine owner thread only; not real-time safe. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiSttTranscribe(pokiStt *stt, const int16_t *pcm,
                                                       size_t sample_count, char *text_out,
                                                       size_t text_size, int *confidence_out);

/* Return the active engine name ("native", "whisper", ...), or "none" for NULL. */
POKI_API const char *pokiSttEngineName(const pokiStt *stt);

#endif /* POKI_STT_H */
