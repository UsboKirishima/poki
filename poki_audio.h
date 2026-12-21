/* poki_audio.h - Audio formats and capture backend interface.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * The rest of poki speaks one internal audio format: 16 kHz, mono, signed
 * 16-bit little-endian PCM (AGENTS.md section 19.13). Capture backends may
 * negotiate other rates or sample formats; the capture pipeline converts them
 * at the edge using poki_pcm before VAD or any future engine sees the samples.
 *
 * This header defines the format value types and helpers. Backends are kept
 * behind a vtable so capture code never depends on ALSA or any other library.
 */
#ifndef POKI_AUDIO_H
#define POKI_AUDIO_H

#include "poki_common.h"

#include <stddef.h>
#include <stdint.h>

/* =============================================================================
 * Canonical internal format
 * ==========================================================================*/

#define POKI_AUDIO_CANONICAL_RATE_HZ 16000u /* Samples per second, mono. */
#define POKI_AUDIO_CANONICAL_CHANNELS 1u    /* Single channel. */
#define POKI_AUDIO_MAX_CHANNELS 32u         /* Sanity cap for untrusted fmt. */

/* Sample encodings supported by the conversion layer. All are little-endian
 * because that is what Linux/PipeWire/ALSA expose on the target platforms. */
enum pokiAudioSampleFormat {
    POKI_AUDIO_FMT_S16LE = 0, /* Signed 16-bit PCM. */
    POKI_AUDIO_FMT_S32LE = 1, /* Signed 32-bit PCM. */
    POKI_AUDIO_FMT_F32LE = 2  /* IEEE-754 32-bit float, range [-1, 1]. */
};

/* Description of one interleaved PCM stream.
 *
 * Memory layout of one frame with `channels` channels and `sample_format`
 * S16LE:
 *
 *   +------+------+------+
 *   | L0   | R0   | L1   | ...   each cell is 2 bytes
 *   +------+------+------+
 *   ^ frame 0      ^ frame 1
 */
typedef struct pokiAudioFormat {
    uint32_t sample_rate_hz; /* > 0 */
    uint16_t channels;       /* 1..POKI_AUDIO_MAX_CHANNELS */
    uint8_t sample_format;   /* enum pokiAudioSampleFormat */
    uint8_t reserved;        /* Must be 0; keeps struct zero-initializable. */
} pokiAudioFormat;

/* Return bytes occupied by one sample of `format`, or 0 if unknown. */
POKI_API size_t pokiAudioBytesPerSample(int format);

/* Return bytes occupied by one interleaved frame, or 0 on invalid format. */
POKI_API size_t pokiAudioFrameBytes(const pokiAudioFormat *fmt);

/* Return 1 when `fmt` is fully valid (rate, channels, sample format). */
POKI_API int pokiAudioFormatValid(const pokiAudioFormat *fmt);

/* Return 1 when `fmt` is exactly the canonical 16 kHz mono S16LE format. */
POKI_API int pokiAudioFormatIsCanonical(const pokiAudioFormat *fmt);

/* Return a stable name for a sample format ("s16le", "s32le", "f32le"). */
POKI_API const char *pokiAudioFormatName(int format);

/* Fill `fmt` with the canonical 16 kHz mono S16LE format. NULL is a no-op. */
POKI_API void pokiAudioFormatCanonical(pokiAudioFormat *fmt);

#endif /* POKI_AUDIO_H */
