/* poki_pcm.h - Streaming conversion to canonical 16 kHz mono S16LE PCM.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Capture backends may deliver other sample rates, channel counts, or sample
 * encodings. This module converts a stream of interleaved frames into the
 * canonical internal format before VAD or engines see it.
 *
 * The converter is streaming: it keeps the last source sample and the
 * fractional resampling position across calls, so feeding a stream in small
 * chunks produces the same samples as feeding it in one large chunk. It is
 * pure logic: no I/O, no allocation, no globals.
 *
 * Resampling uses linear interpolation. That is intentionally simple and
 * adequate for voice at 8-48 kHz; a band-limited resampler can replace it later
 * behind the same API without touching callers.
 */
#ifndef POKI_PCM_H
#define POKI_PCM_H

#include "poki_audio.h"

#include <stddef.h>
#include <stdint.h>

/* Maximum number of source frames accepted by one pokiPcmConvert() call.
 * Bounded so the converter's stack scratch buffer stays small. Callers with
 * larger blocks split them; capture uses 20 ms chunks which are far below this
 * limit even at 192 kHz. */
#define POKI_PCM_MAX_INPUT_FRAMES 1024u

/* Streaming converter state. Treat fields as private; use the API below. */
typedef struct pokiPcmConverter {
    pokiAudioFormat src;  /* Source stream format (fixed after init). */
    uint32_t dst_rate_hz; /* Output sample rate (fixed after init). */
    double step;          /* Source frames consumed per output frame. */
    double pos;           /* Next output position relative to `prev`. */
    float prev;           /* Last source sample, kept for interpolation. */
    int have_prev;        /* 1 after the first source frame was seen. */
} pokiPcmConverter;

/* Initialize a converter from `src` to `dst_rate_hz` mono S16LE.
 *
 * Arguments:  c is caller-owned; src is a valid format; dst_rate_hz > 0.
 * Returns:    POKI_OK or POKI_EINVAL.
 * Threading:  caller owns c; do not share one converter across threads. */
POKI_API POKI_WARN_UNUSED_RESULT int
pokiPcmConverterInit(pokiPcmConverter *c, const pokiAudioFormat *src, uint32_t dst_rate_hz);

/* Reset stream state but keep the configured formats. Useful between
 * utterances; equivalent to re-initializing with the same parameters. */
POKI_API void pokiPcmConverterReset(pokiPcmConverter *c);

/* Convert up to POKI_PCM_MAX_INPUT_FRAMES source frames into canonical S16LE
 * mono samples.
 *
 * Arguments:  c is an initialized converter.
 *             src points to `src_frames` interleaved frames in c->src format.
 *             src_frames <= POKI_PCM_MAX_INPUT_FRAMES (0 is a no-op).
 *             dst receives up to `dst_cap` output samples.
 *             dst_frames_out receives the number of samples written.
 * Returns:    POKI_OK on success; POKI_EINVAL for bad arguments or oversized
 *             input; POKI_EFULL when dst_cap cannot hold the converted output
 *             (state is left unchanged, so the caller can retry with a bigger
 *             buffer).
 * Ownership:  src and dst remain owned by the caller.
 * Threading:  caller owns c. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiPcmConvert(pokiPcmConverter *c, const void *src,
                                                    size_t src_frames, int16_t *dst, size_t dst_cap,
                                                    size_t *dst_frames_out);

#endif /* POKI_PCM_H */
