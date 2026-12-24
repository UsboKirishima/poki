/* poki_audio_alsa.c - Optional ALSA capture backend (built with WITH_ALSA=1).
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This is the only file that includes <alsa/asoundlib.h>. It opens a PCM
 * capture device, negotiates parameters near the requested format, and reads
 * non-blocking chunks from a dedicated thread with snd_pcm_wait() timeouts so
 * stop() cannot hang indefinitely.
 *
 * ALSA error recovery:
 *   -EPIPE     overrun; snd_pcm_prepare() and continue
 *   -ESTRPIPE  suspended; retry resume, fall back to prepare
 *   -EAGAIN    no frames ready yet; loop
 * Any other error logs a warning, emits the zero-byte end-of-stream callback,
 * and exits the thread.
 */

#include "poki_audio_internal.h"

#include "poki_log.h"
#include "poki_mem.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

#include <alsa/asoundlib.h>

/* How long snd_pcm_wait() may block before checking the stop flag. Keeps
 * stop latency bounded without waking too often while idle. */
#define POKI_ALSA_WAIT_MS 100

/* ALSA backend state. `pcm` and `buf` are created by open() and released by
 * close(); the capture thread touches them until joined. */
typedef struct pokiAudioAlsa {
    snd_pcm_t *pcm;                 /* Open capture PCM handle. */
    unsigned char *buf;             /* Thread-owned read buffer. */
    size_t frame_bytes;             /* Bytes per interleaved frame. */
    snd_pcm_uframes_t chunk_frames; /* Frames requested per read. */
    pthread_t thread;               /* Capture thread, valid when thread_started. */
    int thread_started;             /* 1 after successful start, cleared by stop. */
    atomic_int stop;                /* Set by stop(); read by the audio thread. */
} pokiAudioAlsa;

/* Map one of poki's sample encodings to an ALSA format constant. */
static int alsaFormatForPoki(int format, snd_pcm_format_t *out) {
    switch (format) {
        case POKI_AUDIO_FMT_S16LE:
            *out = SND_PCM_FORMAT_S16_LE;
            return POKI_OK;
        case POKI_AUDIO_FMT_S32LE:
            *out = SND_PCM_FORMAT_S32_LE;
            return POKI_OK;
        case POKI_AUDIO_FMT_F32LE:
            *out = SND_PCM_FORMAT_FLOAT_LE;
            return POKI_OK;
        default:
            return POKI_EINVAL;
    }
}

/* Map an ALSA format constant back to poki's enum. Only formats we request
 * are accepted; anything else fails closed. */
static int pokiFormatForAlsa(snd_pcm_format_t format, uint8_t *out) {
    switch (format) {
        case SND_PCM_FORMAT_S16_LE:
            *out = (uint8_t)POKI_AUDIO_FMT_S16LE;
            return POKI_OK;
        case SND_PCM_FORMAT_S32_LE:
            *out = (uint8_t)POKI_AUDIO_FMT_S32LE;
            return POKI_OK;
        case SND_PCM_FORMAT_FLOAT_LE:
            *out = (uint8_t)POKI_AUDIO_FMT_F32LE;
            return POKI_OK;
        default:
            return POKI_EINVAL;
    }
}

/* Prepare the PCM and explicitly start capture.
 *
 * snd_pcm_wait() only polls an already-running capture stream; in PREPARED
 * state it just times out and no frames are ever read. Every prepare after an
 * overrun or suspend therefore needs a matching snd_pcm_start(). */
static int alsaPrepareAndStart(snd_pcm_t *pcm) {
    int arc = snd_pcm_prepare(pcm);

    if (arc < 0) {
        pokiLogWarn("audio.alsa", "snd_pcm_prepare failed: %s", snd_strerror(arc));
        return POKI_EIO;
    }
    arc = snd_pcm_start(pcm);
    if (arc < 0) {
        pokiLogWarn("audio.alsa", "snd_pcm_start failed: %s", snd_strerror(arc));
        return POKI_EIO;
    }
    return POKI_OK;
}

/* Capture thread entry point. Uses snd_pcm_wait() so the stop flag is checked
 * at least every POKI_ALSA_WAIT_MS while no audio arrives. */
static void *alsaThreadMain(void *arg) {
    pokiAudioBackend *b = (pokiAudioBackend *)arg;
    pokiAudioAlsa *a = (pokiAudioAlsa *)b->impl;

    while (!atomic_load_explicit(&a->stop, memory_order_acquire)) {
        int rc = snd_pcm_wait(a->pcm, POKI_ALSA_WAIT_MS);
        snd_pcm_sframes_t frames = 0;

        if (atomic_load_explicit(&a->stop, memory_order_acquire)) break;
        if (rc == 0) continue; /* Timeout: re-check stop and wait again. */
        if (rc < 0) {
            if (rc == -EINTR) continue;
            if (rc == -EPIPE) {
                if (alsaPrepareAndStart(a->pcm) != POKI_OK) {
                    b->cb(b->user, NULL, 0);
                    break;
                }
                continue;
            }
            pokiLogWarn("audio.alsa", "snd_pcm_wait failed: %s", snd_strerror(rc));
            b->cb(b->user, NULL, 0);
            break;
        }

        frames = snd_pcm_readi(a->pcm, a->buf, a->chunk_frames);
        if (frames > 0) {
            b->cb(b->user, a->buf, (size_t)frames * a->frame_bytes);
            continue;
        }
        if (frames == -EAGAIN || frames == -EINTR) continue;
        if (frames == -EPIPE) {
            if (alsaPrepareAndStart(a->pcm) != POKI_OK) {
                b->cb(b->user, NULL, 0);
                break;
            }
            continue;
        }
        if (frames == -ESTRPIPE) {
            /* Suspended by the system; resume may block briefly, so fall back
             * to prepare/start on any failure. */
            int rrc = snd_pcm_resume(a->pcm);
            if (rrc < 0 && alsaPrepareAndStart(a->pcm) != POKI_OK) {
                b->cb(b->user, NULL, 0);
                break;
            }
            continue;
        }
        pokiLogWarn("audio.alsa", "snd_pcm_readi failed: %s", snd_strerror((int)frames));
        b->cb(b->user, NULL, 0);
        break;
    }
    return NULL;
}

/* Open and configure the ALSA device, then allocate the read buffer. */
static int alsaOpen(pokiAudioBackend *b, const pokiAudioFormat *requested, const char *source) {
    const char *device = (source != NULL && source[0] != '\0') ? source : "default";
    pokiAudioAlsa *a = NULL;
    snd_pcm_t *pcm = NULL;
    snd_pcm_hw_params_t *params = NULL;
    snd_pcm_format_t alsa_fmt;
    unsigned int rate = 0;
    unsigned int channels = 0;
    int dir = 0;
    snd_pcm_uframes_t period = 0;
    snd_pcm_uframes_t buffer = 0;
    size_t frame_bytes = 0;
    size_t buf_bytes = 0;
    int rc = POKI_OK;
    int arc = 0;

    if (alsaFormatForPoki((int)requested->sample_format, &alsa_fmt) != POKI_OK) return POKI_EINVAL;
    a = pokiCalloc(1, sizeof(*a));
    if (a == NULL) return POKI_ENOMEM;
    a->pcm = NULL;

    arc = snd_pcm_open(&pcm, device, SND_PCM_STREAM_CAPTURE, 0);
    if (arc < 0) {
        pokiLogWarn("audio.alsa", "cannot open capture device '%s': %s", device, snd_strerror(arc));
        pokiFree(a);
        return POKI_EIO;
    }
    a->pcm = pcm;

    arc = snd_pcm_hw_params_malloc(&params);
    if (arc < 0) {
        rc = POKI_ENOMEM;
        goto fail;
    }
    arc = snd_pcm_hw_params_any(pcm, params);
    if (arc < 0) goto fail;
    arc = snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (arc < 0) goto fail;
    arc = snd_pcm_hw_params_set_format(pcm, params, alsa_fmt);
    if (arc < 0) goto fail;
    arc = snd_pcm_hw_params_set_channels(pcm, params, requested->channels);
    if (arc < 0) goto fail;

    rate = requested->sample_rate_hz;
    dir = 0;
    arc = snd_pcm_hw_params_set_rate_near(pcm, params, &rate, &dir);
    if (arc < 0) goto fail;

    /* Ask for ~20 ms periods and a 4-period buffer; ALSA may adjust these. */
    period = (snd_pcm_uframes_t)(rate / 50u);
    if (period < 64u) period = 64u;
    if (period > POKI_AUDIO_MAX_CHUNK_FRAMES) period = POKI_AUDIO_MAX_CHUNK_FRAMES;
    dir = 0;
    arc = snd_pcm_hw_params_set_period_size_near(pcm, params, &period, &dir);
    if (arc < 0) goto fail;
    buffer = period * 4u;
    dir = 0;
    arc = snd_pcm_hw_params_set_buffer_size_near(pcm, params, &buffer);
    if (arc < 0) goto fail;

    arc = snd_pcm_hw_params(pcm, params);
    if (arc < 0) goto fail;

    /* Read back what ALSA actually accepted so the converter matches. */
    rate = 0;
    channels = 0;
    arc = snd_pcm_hw_params_get_rate(params, &rate, &dir);
    if (arc < 0) goto fail;
    arc = snd_pcm_hw_params_get_channels(params, &channels);
    if (arc < 0) goto fail;
    arc = snd_pcm_hw_params_get_format(params, &alsa_fmt);
    if (arc < 0) goto fail;

    b->format.sample_rate_hz = (uint32_t)rate;
    b->format.channels = (uint16_t)channels;
    b->format.reserved = 0;
    if (pokiFormatForAlsa(alsa_fmt, &b->format.sample_format) != POKI_OK) {
        rc = POKI_EIO;
        goto fail;
    }
    if (!pokiAudioFormatValid(&b->format)) {
        rc = POKI_EIO;
        goto fail;
    }

    frame_bytes = pokiAudioFrameBytes(&b->format);
    a->frame_bytes = frame_bytes;
    a->chunk_frames = POKI_AUDIO_MAX_CHUNK_FRAMES;
    if (rate > 0) {
        snd_pcm_uframes_t want = (snd_pcm_uframes_t)(rate / 50u);
        if (want < 1u) want = 1u;
        if (want < a->chunk_frames) a->chunk_frames = want;
    }
    if (pokiMulSize((size_t)a->chunk_frames, frame_bytes, &buf_bytes) != POKI_OK) {
        rc = POKI_EINVAL;
        goto fail;
    }
    a->buf = pokiMalloc(buf_bytes);
    if (a->buf == NULL) {
        rc = POKI_ENOMEM;
        goto fail;
    }
    atomic_init(&a->stop, 0);

    snd_pcm_hw_params_free(params);
    b->impl = a;
    return POKI_OK;

fail:
    if (params != NULL) snd_pcm_hw_params_free(params);
    if (a->pcm != NULL) snd_pcm_close(a->pcm);
    pokiFree(a);
    return rc == POKI_OK ? POKI_EIO : rc;
}

/* Prepare and start the PCM, then spawn the capture thread. */
static int alsaStart(pokiAudioBackend *b) {
    pokiAudioAlsa *a = (pokiAudioAlsa *)b->impl;
    int rc = 0;

    rc = alsaPrepareAndStart(a->pcm);
    if (rc != POKI_OK) return rc;
    atomic_store_explicit(&a->stop, 0, memory_order_release);
    rc = pthread_create(&a->thread, NULL, alsaThreadMain, b);
    if (rc != 0) return POKI_EIO;
    a->thread_started = 1;
    return POKI_OK;
}

/* Stop and join the capture thread. Prints a short warning if the device
 * stays in a bad state while draining; the descriptors are closed in close. */
static int alsaStop(pokiAudioBackend *b) {
    pokiAudioAlsa *a = (pokiAudioAlsa *)b->impl;
    int rc = 0;

    if (!a->thread_started) return POKI_ESTATE;
    atomic_store_explicit(&a->stop, 1, memory_order_release);
    rc = pthread_join(a->thread, NULL);
    a->thread_started = 0;
    return rc == 0 ? POKI_OK : POKI_EIO;
}

/* Close the PCM handle and free all backend state. */
static void alsaClose(pokiAudioBackend *b) {
    pokiAudioAlsa *a = (pokiAudioAlsa *)b->impl;

    if (a == NULL) return;
    if (a->thread_started) {
        atomic_store_explicit(&a->stop, 1, memory_order_release);
        (void)pthread_join(a->thread, NULL);
        a->thread_started = 0;
    }
    if (a->pcm != NULL) snd_pcm_close(a->pcm);
    pokiFree(a->buf);
    pokiFree(a);
    b->impl = NULL;
}

const pokiAudioBackendOps pokiAudioAlsaOps = {
    .name = "alsa",
    .open = alsaOpen,
    .start = alsaStart,
    .stop = alsaStop,
    .close = alsaClose,
};
