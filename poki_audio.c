/* poki_audio.c - Audio format helpers and backend registry.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This file owns format helpers and the small registry that maps a backend
 * name to a static vtable. It has no OS dependencies beyond libc and performs
 * no allocations except when opening a backend handle.
 */

#include "poki_audio.h"

#include "poki_audio_internal.h"
#include "poki_mem.h"

#include <string.h>

/* =============================================================================
 * Format helpers
 * ==========================================================================*/

/* Return the size in bytes of one sample for a supported encoding.
 * Unknown formats return 0 so callers can fail closed. */
size_t pokiAudioBytesPerSample(int format) {
    switch (format) {
        case POKI_AUDIO_FMT_S16LE:
            return 2;
        case POKI_AUDIO_FMT_S32LE:
        case POKI_AUDIO_FMT_F32LE:
            return 4;
        default:
            return 0;
    }
}

/* Return the byte size of one interleaved frame, or 0 if the format is
 * invalid. The product is bounded by the channel cap and sample size, so no
 * overflow check is needed beyond the explicit validity checks. */
size_t pokiAudioFrameBytes(const pokiAudioFormat *fmt) {
    size_t sample_bytes = 0;

    if (fmt == NULL) return 0;
    sample_bytes = pokiAudioBytesPerSample((int)fmt->sample_format);
    if (sample_bytes == 0) return 0;
    if (fmt->channels == 0 || fmt->channels > POKI_AUDIO_MAX_CHANNELS) return 0;
    return sample_bytes * (size_t)fmt->channels;
}

/* A format is valid when the rate is non-zero, the channel count is in range,
 * the sample encoding is known, and the reserved byte is zero (zero-initialized
 * structs must be accepted, garbage must not). */
int pokiAudioFormatValid(const pokiAudioFormat *fmt) {
    if (fmt == NULL) return 0;
    if (fmt->sample_rate_hz == 0) return 0;
    if (fmt->channels == 0 || fmt->channels > POKI_AUDIO_MAX_CHANNELS) return 0;
    if (pokiAudioBytesPerSample((int)fmt->sample_format) == 0) return 0;
    if (fmt->reserved != 0) return 0;
    return 1;
}

/* Compare against the canonical internal format field by field. */
int pokiAudioFormatIsCanonical(const pokiAudioFormat *fmt) {
    if (fmt == NULL) return 0;
    return fmt->sample_rate_hz == POKI_AUDIO_CANONICAL_RATE_HZ &&
           fmt->channels == POKI_AUDIO_CANONICAL_CHANNELS &&
           fmt->sample_format == (uint8_t)POKI_AUDIO_FMT_S16LE && fmt->reserved == 0;
}

/* Stable names are used in logs and status output. */
const char *pokiAudioFormatName(int format) {
    switch (format) {
        case POKI_AUDIO_FMT_S16LE:
            return "s16le";
        case POKI_AUDIO_FMT_S32LE:
            return "s32le";
        case POKI_AUDIO_FMT_F32LE:
            return "f32le";
        default:
            return "unknown";
    }
}

/* Parse the names printed by pokiAudioFormatName(). */
int pokiAudioFormatParse(const char *name, int *out) {
    if (name == NULL || out == NULL) return POKI_EINVAL;
    if (strcmp(name, "s16le") == 0) {
        *out = POKI_AUDIO_FMT_S16LE;
        return POKI_OK;
    }
    if (strcmp(name, "s32le") == 0) {
        *out = POKI_AUDIO_FMT_S32LE;
        return POKI_OK;
    }
    if (strcmp(name, "f32le") == 0) {
        *out = POKI_AUDIO_FMT_F32LE;
        return POKI_OK;
    }
    return POKI_EINVAL;
}

/* Fill the canonical format used inside poki. */
void pokiAudioFormatCanonical(pokiAudioFormat *fmt) {
    if (fmt == NULL) return;
    fmt->sample_rate_hz = POKI_AUDIO_CANONICAL_RATE_HZ;
    fmt->channels = (uint16_t)POKI_AUDIO_CANONICAL_CHANNELS;
    fmt->sample_format = (uint8_t)POKI_AUDIO_FMT_S16LE;
    fmt->reserved = 0;
}

/* =============================================================================
 * Backend registry
 * ==========================================================================*/

/* Compiled backends in default-preference order. Terminated by NULL so adding
 * a backend only touches this table and its own source file. */
static const pokiAudioBackendOps *const backend_registry[] = {
#ifdef POKI_WITH_ALSA
    &pokiAudioAlsaOps,
#endif
    &pokiAudioFakeOps, NULL /* Terminator. */
};

/* Look up a backend by name, or pick the default for NULL/"auto". */
static const pokiAudioBackendOps *findBackend(const char *name) {
    size_t i = 0;

    if (name == NULL || strcmp(name, "auto") == 0) return backend_registry[0];
    for (i = 0; backend_registry[i] != NULL; i++) {
        if (strcmp(backend_registry[i]->name, name) == 0) return backend_registry[i];
    }
    return NULL;
}

int pokiAudioBackendAvailable(const char *backend) {
    if (backend == NULL) return 0;
    if (strcmp(backend, "auto") == 0) return backend_registry[0] != NULL;
    return findBackend(backend) != NULL;
}

int pokiAudioOpen(const char *backend, const pokiAudioFormat *requested, const char *source,
                  pokiAudioBackend **out) {
    const pokiAudioBackendOps *ops = NULL;
    pokiAudioFormat fmt;
    pokiAudioBackend *b = NULL;
    int rc = POKI_OK;

    if (out == NULL) return POKI_EINVAL;
    *out = NULL;
    if (requested != NULL) {
        if (!pokiAudioFormatValid(requested)) return POKI_EINVAL;
        fmt = *requested;
    } else {
        pokiAudioFormatCanonical(&fmt);
    }
    ops = findBackend(backend);
    if (ops == NULL) return POKI_ENOTFOUND;

    b = pokiCalloc(1, sizeof(*b));
    if (b == NULL) return POKI_ENOMEM;
    b->ops = ops;
    rc = ops->open(b, &fmt, source);
    if (rc != POKI_OK) {
        pokiFree(b);
        return rc;
    }
    /* A driver must set a valid negotiated format; if it did not, treat the
     * backend as broken and close it cleanly. */
    if (!pokiAudioFormatValid(&b->format)) {
        ops->close(b);
        pokiFree(b);
        return POKI_EIO;
    }
    *out = b;
    return POKI_OK;
}

int pokiAudioStart(pokiAudioBackend *b, pokiAudioCallback cb, void *user) {
    int rc = POKI_OK;

    if (b == NULL || b->ops == NULL || cb == NULL) return POKI_EINVAL;
    if (b->running) return POKI_ESTATE;
    b->cb = cb;
    b->user = user;
    rc = b->ops->start(b);
    if (rc != POKI_OK) {
        b->cb = NULL;
        b->user = NULL;
        return rc;
    }
    b->running = 1;
    return POKI_OK;
}

int pokiAudioStop(pokiAudioBackend *b) {
    int rc = POKI_OK;

    if (b == NULL || b->ops == NULL) return POKI_EINVAL;
    if (!b->running) return POKI_ESTATE;
    rc = b->ops->stop(b);
    b->running = 0;
    b->cb = NULL;
    b->user = NULL;
    return rc;
}

void pokiAudioClose(pokiAudioBackend *b) {
    if (b == NULL) return;
    if (b->running) {
        int rc = pokiAudioStop(b);
        (void)rc;
    }
    if (b->ops != NULL && b->ops->close != NULL) b->ops->close(b);
    pokiFree(b);
}

const char *pokiAudioBackendName(const pokiAudioBackend *b) {
    if (b == NULL || b->ops == NULL || b->ops->name == NULL) return "none";
    return b->ops->name;
}

const pokiAudioFormat *pokiAudioBackendFormat(const pokiAudioBackend *b) {
    if (b == NULL) return NULL;
    return &b->format;
}
