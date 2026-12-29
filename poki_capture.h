/* poki_capture.h - Audio capture pipeline: backend -> ring -> PCM -> VAD.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * The capture pipeline connects the real-time audio thread to the main event
 * loop without locks and without doing work in the audio callback:
 *
 *   audio thread (backend callback)
 *        |  bytes, whole frames only
 *        v
 *   +------------+    eventfd wakeup    +----------------------------+
 *   | SPSC ring  | --------------------> | main thread: Drain()       |
 *   +------------+                       |  pop -> pokiPcmConvert ->  |
 *                                        |  frame accumulator -> VAD  |
 *                                        +----------------------------+
 *
 * The callback runs on the backend's thread and only checks ring space,
 * copies bytes into the lock-free SPSC ring, and writes a non-blocking
 * eventfd. All conversion and VAD work happens in pokiCaptureDrain() on the
 * owning (main) thread, after registering pokiCaptureFd() in the event loop.
 *
 * Ring underrun/overflow policy: if a whole callback chunk does not fit, the
 * whole chunk is dropped and counted in stats.dropped_bytes. Dropping at frame
 * boundaries keeps the stream aligned; partial bytes would corrupt every
 * following frame.
 *
 * End of stream: when the backend emits its zero-byte callback, Drain()
 * processes all queued audio first and then returns POKI_CAPTURE_EVENT_EOS
 * once. The capture object remains usable for restart until freed.
 */
#ifndef POKI_CAPTURE_H
#define POKI_CAPTURE_H

#include "poki_audio.h"
#include "poki_vad.h"

#include <stddef.h>
#include <stdint.h>

/* Default ring capacity: 256 KiB, enough for several seconds of typical
 * capture input even if the main loop is briefly delayed. */
#define POKI_CAPTURE_DEFAULT_RING_BYTES (256u * 1024u)

/* Upper bound on collected utterance audio: 60 s at the canonical rate.
 * Collection is opt-in through pokiCaptureConfig.utterance_max_samples. */
#define POKI_CAPTURE_MAX_UTTERANCE_SAMPLES (60u * 16000u)

/* Default pre-roll kept while waiting for speech in continuous mode: 1 s at
 * the canonical 16 kHz rate. Enough for VAD ramp-up plus a lead-in margin. */
#define POKI_CAPTURE_PREROLL_SAMPLES 16000u

/* Event bits returned by pokiCaptureDrain(). */
#define POKI_CAPTURE_EVENT_SPEECH_START 0x01u /* VAD entered speech. */
#define POKI_CAPTURE_EVENT_SPEECH_END 0x02u   /* VAD left speech. */
#define POKI_CAPTURE_EVENT_EOS 0x04u          /* Backend reached end of stream. */

typedef struct pokiCapture pokiCapture;

/* Configuration for pokiCaptureCreate(). Zero-initialize then override; the
 * pointer fields are only borrowed for the duration of the create call. */
typedef struct pokiCaptureConfig {
    const char *backend;                     /* "fake", "alsa", "auto"/NULL. */
    const char *source;                      /* Device name or fake file path. */
    const pokiAudioFormat *requested_format; /* NULL means canonical. */
    const pokiVadConfig *vad;                /* NULL means VAD defaults. */
    size_t ring_cap_bytes;                   /* 0 means default (256 KiB). */
    size_t utterance_max_samples;            /* 0 disables utterance capture. */
    int utterance_wait_for_speech;           /* 1: slide pre-roll until SPEECH_START. */
} pokiCaptureConfig;

/* Counters and current detector state, refreshed by pokiCaptureDrain(). */
typedef struct pokiCaptureStats {
    uint64_t raw_bytes;         /* Raw backend bytes popped from ring. */
    uint64_t dropped_bytes;     /* Chunks dropped because the ring was full. */
    uint64_t ring_overruns;     /* Defensive: bytes lost inside the ring itself. */
    uint64_t frames;            /* Canonical 20 ms VAD frames processed. */
    uint64_t speech_frames;     /* Frames classified as speech candidates. */
    uint64_t speech_starts;     /* SPEECH_START events emitted. */
    uint64_t speech_ends;       /* SPEECH_END events emitted. */
    uint64_t utterance_samples; /* Canonical samples kept for STT. */
    int speech_active;          /* 1 while VAD state is speech. */
    int speech_detected;        /* 1 once any speech has started. */
    int eos;                    /* 1 once the EOS event was emitted. */
    int utterance_truncated;    /* 1 when the utterance buffer filled up. */
} pokiCaptureStats;

/* Fill `cfg` with defaults: auto backend, canonical format, default VAD and
 * ring sizes. NULL is a safe no-op. */
POKI_API void pokiCaptureConfigInit(pokiCaptureConfig *cfg);

/* Create a capture pipeline. Opens the backend and allocates all buffers up
 * front; no allocation happens after create or in the audio callback.
 *
 * Arguments:  cfg may be NULL for all defaults; out receives the handle.
 * Returns:    POKI_OK and *out set, or POKI_EINVAL / POKI_ENOTFOUND /
 *             POKI_EIO / POKI_ENOMEM. On failure *out is NULL.
 * Ownership:  caller releases with pokiCaptureFree(). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiCaptureCreate(const pokiCaptureConfig *cfg,
                                                       pokiCapture **out);

/* Stop if needed, close the backend, and free all resources. NULL is safe. */
POKI_API void pokiCaptureFree(pokiCapture *cap);

/* Reset the converter/VAD/stats, discard stale ring data, and start capture.
 *
 * Returns:    POKI_OK, POKI_EINVAL, POKI_ESTATE (already running), or an
 *             error propagated from the backend. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiCaptureStart(pokiCapture *cap);

/* Stop the backend thread and wait for it to exit.
 *
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ESTATE (not running). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiCaptureStop(pokiCapture *cap);

/* Return the eventfd to register with epoll/poll, or -1 if cap is NULL.
 * The fd stays owned by the capture object. */
POKI_API int pokiCaptureFd(const pokiCapture *cap);

/* Drain the eventfd and all currently queued audio, running conversion and
 * VAD. Must be called from the capture owner's thread (not the audio thread).
 *
 * Arguments:  cap is a created pipeline; events_out receives a bitmask of
 *             POKI_CAPTURE_EVENT_* (may be zero).
 * Returns:    POKI_OK, POKI_EINVAL on bad arguments, or an internal
 *             conversion error.
 * Threading:  main/consumer thread only. The audio thread may run. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiCaptureDrain(pokiCapture *cap, unsigned *events_out);

/* Borrow the canonical PCM collected for the current session.
 *
 * Collection is enabled only when pokiCaptureConfig.utterance_max_samples is
 * non-zero. Frames are appended as VAD consumes them; the buffer stops growing
 * at the configured cap and sets the truncated flag. The pointer is valid until
 * the next start/reset or pokiCaptureFree().
 *
 * Arguments:  cap is a created pipeline (NULL yields NULL); samples_out may be
 *             NULL and receives the sample count; truncated_out may be NULL and
 *             receives 0/1.
 * Returns:    pointer to cap->utterance, or NULL when disabled/empty.
 * Ownership:  borrowed; the caller must not free or modify it.
 * Threading:  main/consumer thread only. */
POKI_API const int16_t *pokiCaptureUtterance(const pokiCapture *cap, size_t *samples_out,
                                             int *truncated_out);

/* Copy the latest stats into *out. NULL `out` is a no-op; NULL `cap` zeroes
 * *out. Main thread only. */
POKI_API void pokiCaptureGetStats(const pokiCapture *cap, pokiCaptureStats *out);

/* Return the backend name ("fake", "alsa", ...) or "none" for NULL. */
POKI_API const char *pokiCaptureBackendName(const pokiCapture *cap);

/* Return the backend's negotiated source format, or NULL for NULL cap. */
POKI_API const pokiAudioFormat *pokiCaptureFormat(const pokiCapture *cap);

#endif /* POKI_CAPTURE_H */
