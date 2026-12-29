/* poki_vad.h - Energy-based voice activity detection with hangover.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Phase 2 ships a deliberately simple, deterministic VAD so the capture path
 * can be exercised end to end without a model or network dependency. It
 * computes the RMS level of each 20 ms frame, compares it against an adaptive
 * noise floor plus a threshold, and applies a hangover window so short pauses
 * between words do not split one utterance into many.
 *
 * This is not a replacement for a proper VAD (WebRTC/Silero) on noisy inputs;
 * it is a clear baseline behind a stable API. Callers should feed 20 ms frames
 * of canonical 16 kHz mono S16LE audio (POKI_VAD_FRAME_SAMPLES samples).
 *
 * Threading: a pokiVad belongs to one thread (normally the main/consumer side
 * of the capture pipeline). It performs no I/O and no allocation.
 */
#ifndef POKI_VAD_H
#define POKI_VAD_H

#include "poki_common.h"

#include <stddef.h>
#include <stdint.h>

/* 20 ms at 16 kHz. */
#define POKI_VAD_FRAME_MS 20u
#define POKI_VAD_FRAME_SAMPLES 320u

/* Consecutive non-candidate frames tolerated during speech onset (100 ms).
 * Long enough to bridge a syllable gap or a capture resampling dip, short
 * enough that isolated clicks cannot accumulate toward a speech start. */
#define POKI_VAD_ONSET_GAP_FRAMES 5u

/* Events returned by pokiVadProcessFrame(). A frame produces at most one. */
enum pokiVadEvent {
    POKI_VAD_EVENT_NONE = 0,
    POKI_VAD_EVENT_SPEECH_START = 1,
    POKI_VAD_EVENT_SPEECH_END = 2
};

/* Current detector state. */
enum pokiVadState { POKI_VAD_SILENCE = 0, POKI_VAD_SPEECH = 1 };

/* Tunables. Start from pokiVadConfigInit() and override what you need.
 *
 * threshold_db:
 *   A frame is a speech candidate when its level is at least this many dB
 *   above the adaptive noise floor. 8 dB is conservative enough to ignore
 *   steady hum while still catching normal speech.
 * min_db:
 *   Absolute gate in dBFS. Frames below this level are never speech, so the
 *   effective threshold is max(min_db, floor + threshold_db). It does NOT clamp
 *   the noise floor upward: in a quiet room, speech at -35 dBFS must still be
 *   heard even when the user sets a high threshold_db.
 * hangover_frames:
 *   Number of consecutive non-speech frames tolerated while in SPEECH before
 *   emitting SPEECH_END. 15 frames = 300 ms covers normal word gaps.
 * min_speech_frames:
 *   Candidate frames required before SPEECH_START. Brief pauses (up to
 *   POKI_VAD_ONSET_GAP_FRAMES) inside the onset are bridged, because even a
 *   short wake word can contain a 60-100 ms dip between syllables, and the
 *   capture path can drop a frame at a sample-rate boundary. 2 frames = 40 ms
 *   still rejects isolated clicks.
 * calibration_frames:
 *   Initial frames whose quietest level seeds the noise floor without emitting
 *   events. 5 frames = 100 ms. Set to 0 in tests that want frame-zero behavior.
 * adapt_noise:
 *   1 enables slow noise-floor adaptation while running; 0 freezes it.
 */
typedef struct pokiVadConfig {
    int threshold_db;
    int min_db;
    int hangover_frames;
    int min_speech_frames;
    int calibration_frames;
    int adapt_noise;
} pokiVadConfig;

/* Detector state and counters. Treat fields as read-only for callers. */
typedef struct pokiVad {
    pokiVadConfig cfg;      /* Effective (clamped) configuration. */
    int state;              /* enum pokiVadState. */
    int hangover_left;      /* Silent frames left before SPEECH_END. */
    int speech_run;         /* Candidate frames accumulated for onset. */
    int onset_gap_left;     /* Non-candidate frames tolerated for onset. */
    int last_db;            /* Last frame level in dBFS (rounded). */
    int last_speech;        /* 1 if the last frame was a candidate. */
    int calib_left;         /* Remaining calibration frames. */
    int calib_count;        /* Frames accumulated in calibration. */
    double calib_min;       /* Quietest calibration dB level. */
    double noise_db;        /* Adaptive noise floor in dBFS. */
    uint64_t frames;        /* Total frames processed. */
    uint64_t speech_frames; /* Frames classified as speech candidates. */
    uint64_t speech_starts; /* SPEECH_START events emitted. */
    uint64_t speech_ends;   /* SPEECH_END events emitted. */
} pokiVad;

/* Fill `cfg` with safe defaults (threshold 8 dB, floor -50 dBFS, 300 ms
 * hangover, 40 ms minimum speech, 100 ms calibration, adaptation on). */
POKI_API void pokiVadConfigInit(pokiVadConfig *cfg);

/* Initialize a detector. NULL `cfg` uses defaults. Out-of-range values are
 * clamped so a bad config file cannot produce undefined timing. */
POKI_API void pokiVadInit(pokiVad *v, const pokiVadConfig *cfg);

/* Reset state and counters, keeping the configured tunables. */
POKI_API void pokiVadReset(pokiVad *v);

/* Compute the RMS level of `count` S16LE samples in dBFS (rounded).
 *
 * Arguments:  samples is non-NULL when count > 0.
 * Returns:    integer dBFS, clamped to [-120, 0]. Silence returns -120.
 * Threading:  pure function, safe from any thread. */
POKI_API int pokiVadLevelDb(const int16_t *samples, size_t count);

/* Process one frame and return the resulting transition (if any).
 *
 * Arguments:  v is initialized; samples holds `count` S16LE samples; event_out
 *             receives POKI_VAD_EVENT_* (may be NULL if the caller only wants
 *             state updates).
 * Returns:    POKI_OK, or POKI_EINVAL on NULL/empty input.
 * Threading:  caller owns v; not thread-safe. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVadProcessFrame(pokiVad *v, const int16_t *samples,
                                                         size_t count, int *event_out);

/* Return 1 while the detector is in SPEECH, 0 otherwise. */
POKI_API int pokiVadIsSpeech(const pokiVad *v);

/* Return a stable name for a state ("speech", "silence", "unknown"). */
POKI_API const char *pokiVadStateName(int state);

#endif /* POKI_VAD_H */
