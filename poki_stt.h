/* poki_stt.h - Speech-to-text engine interface.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Speech-to-text is pluggable behind a small vtable so poki can ship a
 * dependency-free local engine now and add opt-in cloud engines later without
 * touching the daemon's capture path.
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
 * The engine does no network I/O and allocates nothing during Transcribe();
 * all scratch buffers are sized in Create(). Threading: an engine belongs to
 * one thread (normally a worker or the main loop), not the audio callback.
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
#define POKI_STT_TEXT_MAX 256u                               /* Recommended transcript buffer. */

/* Engine configuration. Zero-initialize then call pokiSttConfigInit(). */
typedef struct pokiSttConfig {
    int min_confidence; /* 0..100 percent; below this Transcribe emits "". */
} pokiSttConfig;

/* Opaque speech-to-text engine handle. */
typedef struct pokiStt pokiStt;

/* Fill `cfg` with defaults (min_confidence = 50). NULL is safe. */
POKI_API void pokiSttConfigInit(pokiSttConfig *cfg);

/* Return 1 if an engine named `engine` is compiled into the library.
 * "auto" is always available when at least one engine exists. */
POKI_API int pokiSttEngineAvailable(const char *engine);

/* Create a speech-to-text engine.
 *
 * Arguments:  engine is "native", "auto", or NULL ("auto" selects native);
 *             model_path is the native model file path (required for native);
 *             cfg may be NULL for defaults, values are clamped.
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
 * (60 s at 16 kHz). The engine does not modify the input. If the best
 * label's confidence is below cfg.min_confidence, `text_out` receives an empty
 * string while `*confidence_out` still reports the raw confidence. Digital
 * silence also produces an empty string with confidence 0.
 *
 * Arguments:  stt is an engine; pcm/sample_count are input audio; text_out is
 *             caller-owned with `text_size` bytes; confidence_out may be NULL
 *             and receives 0..100.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EFULL (label does not fit).
 * Threading:  engine owner thread only; not real-time safe. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiSttTranscribe(pokiStt *stt, const int16_t *pcm,
                                                       size_t sample_count, char *text_out,
                                                       size_t text_size, int *confidence_out);

/* Return the active engine name ("native", ...), or "none" for NULL. */
POKI_API const char *pokiSttEngineName(const pokiStt *stt);

#endif /* POKI_STT_H */
