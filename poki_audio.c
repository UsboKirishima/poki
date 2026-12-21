/* poki_audio.c - Audio format helpers.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This file owns the small amount of format logic shared by capture backends,
 * the PCM converter, and tests. It has no OS dependencies and never allocates.
 */

#include "poki_audio.h"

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

/* Stable names are used in logs and doctor/status output. */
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

/* Fill the canonical format used inside poki. */
void pokiAudioFormatCanonical(pokiAudioFormat *fmt) {
    if (fmt == NULL) return;
    fmt->sample_rate_hz = POKI_AUDIO_CANONICAL_RATE_HZ;
    fmt->channels = (uint16_t)POKI_AUDIO_CANONICAL_CHANNELS;
    fmt->sample_format = (uint8_t)POKI_AUDIO_FMT_S16LE;
    fmt->reserved = 0;
}
