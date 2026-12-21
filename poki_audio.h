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

/* Return a stable name for a sample format ("s16le", "s32le", "f32le").
 * Unknown formats return "unknown". */
POKI_API const char *pokiAudioFormatName(int format);

/* Parse a sample format name ("s16le", "s32le", "f32le") into a value.
 *
 * Arguments:  name is non-NULL; out receives enum pokiAudioSampleFormat.
 * Returns:    POKI_OK, POKI_EINVAL on NULL/unknown name.
 * Ownership:  `name` is borrowed; `out` is caller-owned. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAudioFormatParse(const char *name, int *out);

/* Fill `fmt` with the canonical 16 kHz mono S16LE format. NULL is a no-op. */
POKI_API void pokiAudioFormatCanonical(pokiAudioFormat *fmt);

/* =============================================================================
 * Capture backends
 * ==========================================================================*/

/* Opaque backend handle. Created by pokiAudioOpen(), freed by
 * pokiAudioClose(). It owns a capture thread after pokiAudioStart(). */
typedef struct pokiAudioBackend pokiAudioBackend;

/* Backend data callback. Called from the backend's audio thread with
 * interleaved PCM bytes in the backend's negotiated format
 * (pokiAudioBackendFormat()).
 *
 * End-of-stream convention: `bytes == 0` means the backend has finished
 * producing audio or stopped after an error; `data` is NULL. The audio thread
 * exits immediately afterwards. A normal pokiAudioStop() does not emit an
 * end-of-stream callback.
 *
 * Real-time contract: this callback MUST NOT allocate, free, take a lock, log,
 * or call anything that can block. The capture pipeline's implementation only
 * pushes bytes into the SPSC ring and writes a non-blocking eventfd. */
typedef void (*pokiAudioCallback)(void *user, const void *data, size_t bytes);

/* Open a capture backend by name.
 *
 * Arguments:  backend is "fake", "alsa" (when compiled in), "auto", or NULL
 *             for the default. "auto" and NULL pick the first compiled
 *             backend (ALSA before fake when WITH_ALSA=1).
 *             requested is the desired format; NULL means canonical. The
 *             backend may negotiate a different actual format; read it with
 *             pokiAudioBackendFormat().
 *             source is backend-specific: an ALSA device name (NULL means
 *             "default") or a fake backend raw PCM file path (required;
 *             bytes are in `requested` format).
 * Returns:    POKI_OK and *out set, or POKI_EINVAL / POKI_ENOTFOUND /
 *             POKI_EIO / POKI_ENOMEM. On failure *out is NULL.
 * Ownership:  caller releases with pokiAudioClose(). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAudioOpen(const char *backend,
                                                   const pokiAudioFormat *requested,
                                                   const char *source, pokiAudioBackend **out);

/* Return 1 if a backend with this name is compiled into the library. */
POKI_API int pokiAudioBackendAvailable(const char *backend);

/* Start the backend's capture thread.
 *
 * Arguments:  b is an open backend; cb is non-NULL; user is opaque.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_ESTATE (already running), POKI_EIO,
 *             or POKI_ENOMEM.
 * Threading:  may be called from the main thread; the callback runs on the
 *             backend-owned audio thread. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAudioStart(pokiAudioBackend *b, pokiAudioCallback cb,
                                                    void *user);

/* Stop the backend's capture thread and wait for it to exit.
 *
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ESTATE (not running).
 * Threading:  must be called from a thread other than the audio callback. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAudioStop(pokiAudioBackend *b);

/* Stop (if needed), close, and free a backend. NULL is a safe no-op. */
POKI_API void pokiAudioClose(pokiAudioBackend *b);

/* Return the backend's registered name, or "none" for NULL. Static storage. */
POKI_API const char *pokiAudioBackendName(const pokiAudioBackend *b);

/* Return the backend's negotiated format, or NULL if b is NULL. The pointer
 * remains valid until pokiAudioClose(b). */
POKI_API const pokiAudioFormat *pokiAudioBackendFormat(const pokiAudioBackend *b);

#endif /* POKI_AUDIO_H */
