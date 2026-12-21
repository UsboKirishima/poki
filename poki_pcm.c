/* poki_pcm.c - Streaming conversion to canonical 16 kHz mono S16LE PCM.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * The converter first mixes interleaved channels to mono and decodes each
 * sample to a float in [-1, 1]. It then streams that mono signal through a
 * linear resampler whose fractional position is carried between calls.
 *
 * Resampling picture (source frames on the line, output positions below):
 *
 *   source:  s0 -------- s1 -------- s2 -------- s3
 *   output:      ^    ^    ^    ^    ^    ^    ^
 *              p0   p1   p2   p3   p4   p5   p6      step < 1 (upsample)
 *
 * For each output position p we interpolate between floor(p) and floor(p)+1.
 * At the end of a chunk the first not-yet-emitted position is saved relative
 * to the last source sample, so the next chunk continues seamlessly.
 */

#include "poki_pcm.h"

#include <math.h>
#include <string.h>

/* Tolerance for comparing a fractional output position against the last
 * available sample. Doubles accumulate tiny rounding error; without this an
 * exact boundary sample could be skipped depending on the chunk size. */
#define POKI_PCM_EPSILON 1e-9

/* Initialize a converter. Formats are validated once here so the hot convert
 * loop can assume every frame has the expected stride. */
int pokiPcmConverterInit(pokiPcmConverter *c, const pokiAudioFormat *src, uint32_t dst_rate_hz) {
    if (c == NULL || src == NULL) return POKI_EINVAL;
    if (!pokiAudioFormatValid(src)) return POKI_EINVAL;
    if (dst_rate_hz == 0) return POKI_EINVAL;
    c->src = *src;
    c->dst_rate_hz = dst_rate_hz;
    c->step = (double)src->sample_rate_hz / (double)dst_rate_hz;
    c->pos = 0.0;
    c->prev = 0.0f;
    c->have_prev = 0;
    return POKI_OK;
}

/* Clear stream history without changing the configured formats. */
void pokiPcmConverterReset(pokiPcmConverter *c) {
    if (c == NULL) return;
    c->pos = 0.0;
    c->prev = 0.0f;
    c->have_prev = 0;
}

/* Decode one sample at `p` into a normalized double. The caller has already
 * checked that the sample format is supported, but keep a defensive fallback
 * so a corrupted format cannot read out of bounds. */
static double decodeSample(const unsigned char *p, int format) {
    if (format == POKI_AUDIO_FMT_S16LE) {
        int16_t s = 0;
        memcpy(&s, p, sizeof(s));
        return (double)s / 32768.0;
    }
    if (format == POKI_AUDIO_FMT_S32LE) {
        int32_t s = 0;
        memcpy(&s, p, sizeof(s));
        return (double)s / 2147483648.0;
    }
    if (format == POKI_AUDIO_FMT_F32LE) {
        float s = 0.0f;
        double v = 0.0;
        memcpy(&s, p, sizeof(s));
        v = (double)s;
        if (v > 1.0) v = 1.0;
        if (v < -1.0) v = -1.0;
        return v;
    }
    return 0.0;
}

/* Convert a block of source frames to canonical S16LE mono samples.
 *
 * The scratch buffer holds the current source block plus the previous block's
 * final sample, which is needed to interpolate across the chunk boundary. It
 * is bounded by POKI_PCM_MAX_INPUT_FRAMES (about 4 KiB on the stack). */
int pokiPcmConvert(pokiPcmConverter *c, const void *src, size_t src_frames, int16_t *dst,
                   size_t dst_cap, size_t *dst_frames_out) {
    float combined[POKI_PCM_MAX_INPUT_FRAMES + 1u];
    const unsigned char *in = NULL;
    size_t frame_bytes = 0;
    size_t sample_bytes = 0;
    size_t base = 0;
    size_t count = 0;
    size_t i = 0;
    double last = 0.0;
    double start = 0.0;
    double p = 0.0;
    size_t out_count = 0;
    size_t out = 0;

    if (c == NULL || dst_frames_out == NULL) return POKI_EINVAL;
    *dst_frames_out = 0;
    if (src_frames == 0) return POKI_OK;
    if (src == NULL || dst == NULL) return POKI_EINVAL;
    if (src_frames > POKI_PCM_MAX_INPUT_FRAMES) return POKI_EINVAL;
    if (!pokiAudioFormatValid(&c->src) || c->dst_rate_hz == 0) return POKI_EINVAL;
    if (c->step <= 0.0) return POKI_EINVAL;

    frame_bytes = pokiAudioFrameBytes(&c->src);
    sample_bytes = pokiAudioBytesPerSample((int)c->src.sample_format);
    if (frame_bytes == 0 || sample_bytes == 0) return POKI_EINVAL;

    in = (const unsigned char *)src;
    base = c->have_prev ? 1u : 0u;
    if (c->have_prev) combined[0] = c->prev;

    /* Mix every source frame down to one mono float. */
    for (i = 0; i < src_frames; i++) {
        const unsigned char *frame = in + i * frame_bytes;
        double acc = 0.0;
        uint16_t ch = 0;
        for (ch = 0; ch < c->src.channels; ch++) {
            const unsigned char *sp = frame + (size_t)ch * sample_bytes;
            acc += decodeSample(sp, (int)c->src.sample_format);
        }
        combined[base + i] = (float)(acc / (double)c->src.channels);
    }
    count = src_frames + base;

    /* First pass: count outputs so an undersized destination leaves converter
     * state untouched. */
    last = (double)(count - 1u);
    start = c->have_prev ? c->pos : 0.0;
    p = start;
    while (p <= last + POKI_PCM_EPSILON) {
        out_count++;
        if (out_count > dst_cap) return POKI_EFULL;
        p += c->step;
    }

    /* Second pass: interpolate and quantize. */
    p = start;
    while (p <= last + POKI_PCM_EPSILON) {
        size_t idx = (size_t)p;
        double frac = p - (double)idx;
        float v = 0.0f;
        long s = 0;
        if (idx + 1u < count) {
            v = combined[idx] + (combined[idx + 1u] - combined[idx]) * (float)frac;
        } else {
            v = combined[idx];
        }
        s = lrint((double)v * 32768.0);
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        dst[out++] = (int16_t)s;
        p += c->step;
    }

    /* Save the boundary sample and the first pending output position relative
     * to it. `p` is the first position that could not be emitted. */
    c->prev = combined[count - 1u];
    c->have_prev = 1;
    c->pos = p - last;
    *dst_frames_out = out;
    return POKI_OK;
}
