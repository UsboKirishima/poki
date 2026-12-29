/* poki_capture.c - Audio capture pipeline: backend -> ring -> PCM -> VAD.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This file owns the lock-free handoff between the backend audio thread and
 * the main-thread converter/VAD. See poki_capture.h for the overall diagram
 * and the real-time/threading contract.
 *
 * Shared state between threads (all lock-free):
 *   - cap->ring: SPSC byte ring; audio thread pushes, main thread pops.
 *   - cap->dropped_bytes: C11 atomic; audio thread adds dropped chunk bytes,
 *     main thread resets on start and reads during drain.
 *   - cap->eos: C11 atomic flag set by the zero-byte callback.
 *   - cap->event_fd: audio thread writes, main thread reads/drains.
 * Everything else belongs to the main thread.
 */

#include "poki_capture.h"

#include "poki_log.h"
#include "poki_mem.h"
#include "poki_pcm.h"
#include "poki_ring.h"

#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

/* Upper bound on converter output samples per source chunk. Protects against
 * an absurdly low configured source rate demanding a gigantic buffer. */
#define POKI_CAPTURE_MAX_CONV_SAMPLES (1024u * 1024u)

/* Upper bound on configured ring capacity (16 MiB) to reject typos early. */
#define POKI_CAPTURE_MAX_RING_BYTES (16u * 1024u * 1024u)

/* Main-thread capture pipeline state. */
struct pokiCapture {
    pokiAudioBackend *backend; /* Owned capture backend. */
    pokiRing *ring;            /* SPSC ring between audio thread and main. */
    int event_fd;              /* eventfd wakeup from audio thread. */
    int running;               /* 1 between successful start and stop. */

    /* Layout of the negotiated source stream (fixed after create). */
    size_t frame_bytes; /* Bytes per source frame. */

    /* Allocated scratch buffers, sized at create time. */
    unsigned char *raw_buf; /* Up to POKI_PCM_MAX_INPUT_FRAMES frames. */
    int16_t *conv_buf;      /* Converted canonical samples for one chunk. */
    size_t conv_cap;        /* Capacity of conv_buf in samples. */

    /* Main-thread conversion and detection state. */
    pokiPcmConverter conv;                     /* Streaming canonical converter. */
    pokiVad vad;                               /* Energy VAD state. */
    int16_t frame_buf[POKI_VAD_FRAME_SAMPLES]; /* Partial canonical frame. */
    size_t frame_len;                          /* Samples currently in frame_buf. */

    /* Optional utterance log for speech-to-text (main thread only). The
     * buffer is allocated at create time so Drain never allocates. */
    int16_t *utterance;            /* Canonical samples, or NULL when disabled. */
    size_t utterance_cap;          /* Capacity in samples. */
    size_t utterance_len;          /* Samples written in the current session. */
    size_t utterance_preroll;      /* Whole-frame pre-roll kept before speech. */
    int utterance_wait_for_speech; /* 1: slide pre-roll until SPEECH_START. */
    int utterance_truncated;       /* 1 once a complete frame did not fit. */

    /* Event/stat state and cross-thread atomics. */
    atomic_uint_fast64_t dropped_bytes; /* Audio thread adds dropped bytes. */
    atomic_int eos;                     /* Set once when backend signals EOS. */
    int eos_reported;                   /* Main thread: EOS event emitted. */
    pokiCaptureStats stats;             /* Main thread snapshot. */
};

/* Write one to the eventfd. Real-time safe: non-blocking. EAGAIN means the
 * counter saturated (already readable), and EINTR can simply be retried. */
static void captureWake(pokiCapture *cap) {
    uint64_t one = 1;
    ssize_t n = 0;

    do {
        n = write(cap->event_fd, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
}

/* Audio-thread callback. Drops the whole chunk if it does not fit so the
 * stream stays frame-aligned, otherwise pushes into the SPSC ring. Always
 * wakes the main thread, including for zero-byte EOS notifications. */
static void captureOnAudio(void *user, const void *data, size_t bytes) {
    pokiCapture *cap = (pokiCapture *)user;

    if (bytes == 0) {
        atomic_store_explicit(&cap->eos, 1, memory_order_release);
        captureWake(cap);
        return;
    }
    if (data == NULL) return;
    if (pokiRingFreeSpace(cap->ring) < bytes) {
        atomic_fetch_add_explicit(&cap->dropped_bytes, (uint_fast64_t)bytes, memory_order_relaxed);
        captureWake(cap);
        return;
    }
    {
        size_t written = pokiRingPush(cap->ring, data, bytes);
        if (written < bytes) {
            /* Unreachable: the free-space check above plus a single producer
             * guarantees room. Count defensively if it ever happens. */
            atomic_fetch_add_explicit(&cap->dropped_bytes, (uint_fast64_t)(bytes - written),
                                      memory_order_relaxed);
        }
    }
    captureWake(cap);
}

/* Drain every pending eventfd counter. Non-blocking; EAGAIN means empty. */
static void captureDrainEventFd(pokiCapture *cap) {
    uint64_t v = 0;

    for (;;) {
        ssize_t n = read(cap->event_fd, &v, sizeof(v));
        if (n < 0 && errno == EINTR) continue;
        if (n != (ssize_t)sizeof(v)) break;
    }
}

/* Refresh main-thread stats from the VAD and the cross-thread atomics. */
static void captureRefreshStats(pokiCapture *cap) {
    cap->stats.dropped_bytes =
        (uint64_t)atomic_load_explicit(&cap->dropped_bytes, memory_order_relaxed);
    cap->stats.ring_overruns = (uint64_t)pokiRingOverruns(cap->ring);
    cap->stats.frames = cap->vad.frames;
    cap->stats.speech_frames = cap->vad.speech_frames;
    cap->stats.speech_starts = cap->vad.speech_starts;
    cap->stats.speech_ends = cap->vad.speech_ends;
    cap->stats.speech_active = pokiVadIsSpeech(&cap->vad);
    if (cap->vad.speech_starts > 0) cap->stats.speech_detected = 1;
    cap->stats.eos = cap->eos_reported;
    cap->stats.utterance_samples = cap->utterance_len;
    cap->stats.utterance_truncated = cap->utterance_truncated;
}

/* Reset all main-thread state for a new capture session and discard any stale
 * ring data from a previous session. The backend must not be running. */
static void captureReset(pokiCapture *cap) {
    unsigned char sink[256];

    captureDrainEventFd(cap);
    while (pokiRingPop(cap->ring, sink, sizeof(sink)) > 0) {
    }
    pokiPcmConverterReset(&cap->conv);
    pokiVadReset(&cap->vad);
    cap->frame_len = 0;
    memset(cap->frame_buf, 0, sizeof(cap->frame_buf));
    cap->utterance_len = 0;
    cap->utterance_truncated = 0;
    memset(&cap->stats, 0, sizeof(cap->stats));
    atomic_store_explicit(&cap->dropped_bytes, 0, memory_order_relaxed);
    atomic_store_explicit(&cap->eos, 0, memory_order_relaxed);
    cap->eos_reported = 0;
}

void pokiCaptureConfigInit(pokiCaptureConfig *cfg) {
    if (cfg == NULL) return;
    cfg->backend = NULL;
    cfg->source = NULL;
    cfg->requested_format = NULL;
    cfg->vad = NULL;
    cfg->ring_cap_bytes = 0;
    cfg->utterance_max_samples = 0;
    cfg->utterance_wait_for_speech = 0;
}

int pokiCaptureCreate(const pokiCaptureConfig *cfg, pokiCapture **out) {
    pokiCaptureConfig defaults;
    const pokiCaptureConfig *c = cfg;
    const pokiAudioFormat *src_fmt = NULL;
    pokiCapture *cap = NULL;
    size_t ring_cap = 0;
    size_t raw_bytes = 0;
    size_t product = 0;
    size_t conv_bytes = 0;
    int rc = POKI_OK;

    if (out == NULL) return POKI_EINVAL;
    *out = NULL;
    if (c == NULL) {
        pokiCaptureConfigInit(&defaults);
        c = &defaults;
    }
    ring_cap = c->ring_cap_bytes == 0 ? POKI_CAPTURE_DEFAULT_RING_BYTES : c->ring_cap_bytes;
    if (ring_cap > POKI_CAPTURE_MAX_RING_BYTES) return POKI_EINVAL;
    if (c->utterance_max_samples > POKI_CAPTURE_MAX_UTTERANCE_SAMPLES) return POKI_EINVAL;

    cap = pokiCalloc(1, sizeof(*cap));
    if (cap == NULL) return POKI_ENOMEM;
    cap->event_fd = -1;

    rc = pokiAudioOpen(c->backend, c->requested_format, c->source, &cap->backend);
    if (rc != POKI_OK) goto fail;
    src_fmt = pokiAudioBackendFormat(cap->backend);
    if (src_fmt == NULL) {
        rc = POKI_EIO;
        goto fail;
    }
    cap->frame_bytes = pokiAudioFrameBytes(src_fmt);
    if (cap->frame_bytes == 0) {
        rc = POKI_EINVAL;
        goto fail;
    }

    cap->ring = pokiRingCreate(ring_cap);
    if (cap->ring == NULL) {
        rc = POKI_ENOMEM;
        goto fail;
    }
    cap->event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (cap->event_fd < 0) {
        rc = POKI_EIO;
        goto fail;
    }
    rc = pokiPcmConverterInit(&cap->conv, src_fmt, POKI_AUDIO_CANONICAL_RATE_HZ);
    if (rc != POKI_OK) goto fail;
    pokiVadInit(&cap->vad, c->vad);

    /* Source scratch: one maximum-size converter input chunk. */
    rc = pokiMulSize(POKI_PCM_MAX_INPUT_FRAMES, cap->frame_bytes, &raw_bytes);
    if (rc != POKI_OK || raw_bytes == 0) {
        rc = POKI_EINVAL;
        goto fail;
    }
    cap->raw_buf = pokiMalloc(raw_bytes);
    if (cap->raw_buf == NULL) {
        rc = POKI_ENOMEM;
        goto fail;
    }

    /* Destination scratch: enough samples for a full input chunk at the
     * canonical rate, plus a small margin for streaming boundary state. */
    rc = pokiMulSize(POKI_PCM_MAX_INPUT_FRAMES, POKI_AUDIO_CANONICAL_RATE_HZ, &product);
    if (rc != POKI_OK) {
        rc = POKI_EINVAL;
        goto fail;
    }
    cap->conv_cap = product / (size_t)src_fmt->sample_rate_hz + 4u;
    if (cap->conv_cap == 0 || cap->conv_cap > POKI_CAPTURE_MAX_CONV_SAMPLES) {
        rc = POKI_EINVAL;
        goto fail;
    }
    rc = pokiMulSize(cap->conv_cap, sizeof(int16_t), &conv_bytes);
    if (rc != POKI_OK) {
        rc = POKI_EINVAL;
        goto fail;
    }
    cap->conv_buf = pokiMalloc(conv_bytes);
    if (cap->conv_buf == NULL) {
        rc = POKI_ENOMEM;
        goto fail;
    }

    /* Optional utterance buffer: sized once, never grown in Drain. */
    if (c->utterance_max_samples > 0) {
        size_t utter_bytes = 0;
        rc = pokiMulSize(c->utterance_max_samples, sizeof(int16_t), &utter_bytes);
        if (rc != POKI_OK) {
            rc = POKI_EINVAL;
            goto fail;
        }
        cap->utterance = (int16_t *)pokiMalloc(utter_bytes);
        if (cap->utterance == NULL) {
            rc = POKI_ENOMEM;
            goto fail;
        }
        cap->utterance_cap = c->utterance_max_samples;
        cap->utterance_wait_for_speech = c->utterance_wait_for_speech ? 1 : 0;
        if (cap->utterance_wait_for_speech) {
            size_t keep = POKI_CAPTURE_PREROLL_SAMPLES;
            if (keep > cap->utterance_cap / 2u) keep = cap->utterance_cap / 2u;
            cap->utterance_preroll = (keep / POKI_VAD_FRAME_SAMPLES) * POKI_VAD_FRAME_SAMPLES;
        }
    }

    atomic_init(&cap->dropped_bytes, 0);
    atomic_init(&cap->eos, 0);
    captureReset(cap);

    *out = cap;
    return POKI_OK;

fail:
    if (cap->event_fd >= 0) close(cap->event_fd);
    pokiRingFree(cap->ring);
    pokiAudioClose(cap->backend);
    pokiFree(cap->utterance);
    pokiFree(cap->conv_buf);
    pokiFree(cap->raw_buf);
    pokiFree(cap);
    return rc;
}

void pokiCaptureFree(pokiCapture *cap) {
    if (cap == NULL) return;
    if (cap->running) {
        int rc = pokiCaptureStop(cap);
        (void)rc;
    }
    if (cap->event_fd >= 0) close(cap->event_fd);
    pokiRingFree(cap->ring);
    pokiAudioClose(cap->backend);
    pokiFree(cap->utterance);
    pokiFree(cap->conv_buf);
    pokiFree(cap->raw_buf);
    pokiFree(cap);
}

int pokiCaptureStart(pokiCapture *cap) {
    int rc = POKI_OK;

    if (cap == NULL) return POKI_EINVAL;
    if (cap->running) return POKI_ESTATE;
    captureReset(cap);
    rc = pokiAudioStart(cap->backend, captureOnAudio, cap);
    if (rc != POKI_OK) return rc;
    cap->running = 1;
    return POKI_OK;
}

int pokiCaptureStop(pokiCapture *cap) {
    int rc = POKI_OK;

    if (cap == NULL) return POKI_EINVAL;
    if (!cap->running) return POKI_ESTATE;
    rc = pokiAudioStop(cap->backend);
    cap->running = 0;
    return rc;
}

int pokiCaptureFd(const pokiCapture *cap) {
    if (cap == NULL) return -1;
    return cap->event_fd;
}

int pokiCaptureDrain(pokiCapture *cap, unsigned *events_out) {
    unsigned events = 0;
    int rc = POKI_OK;

    if (cap == NULL || events_out == NULL) return POKI_EINVAL;
    *events_out = 0;

    captureDrainEventFd(cap);

    for (;;) {
        size_t avail = pokiRingUsed(cap->ring);
        size_t avail_frames = avail / cap->frame_bytes;
        size_t want_frames = 0;
        size_t want_bytes = 0;
        size_t got = 0;
        size_t out_count = 0;
        size_t i = 0;

        if (avail_frames == 0) break;
        want_frames =
            avail_frames > POKI_PCM_MAX_INPUT_FRAMES ? POKI_PCM_MAX_INPUT_FRAMES : avail_frames;
        want_bytes = want_frames * cap->frame_bytes;
        got = pokiRingPop(cap->ring, cap->raw_buf, want_bytes);
        if (got == 0) break;
        want_frames = got / cap->frame_bytes;
        if (want_frames == 0) break;

        rc = pokiPcmConvert(&cap->conv, cap->raw_buf, want_frames, cap->conv_buf, cap->conv_cap,
                            &out_count);
        if (rc != POKI_OK) return rc;
        cap->stats.raw_bytes += (uint64_t)got;

        for (i = 0; i < out_count; i++) {
            cap->frame_buf[cap->frame_len++] = cap->conv_buf[i];
            if (cap->frame_len == POKI_VAD_FRAME_SAMPLES) {
                int waiting_for_speech =
                    cap->utterance_wait_for_speech && (cap->vad.speech_starts == 0);
                int ev = POKI_VAD_EVENT_NONE;
                rc = pokiVadProcessFrame(&cap->vad, cap->frame_buf, POKI_VAD_FRAME_SAMPLES, &ev);
                cap->frame_len = 0;
                if (rc != POKI_OK) return rc;
                /* Main thread only, and pokiLogDebug drops immediately when
                 * log_level is not debug. Never called from the audio callback. */
                pokiLogDebug("vad", "frame=%llu db=%d floor=%.1f run=%d speech=%d ev=%d",
                             (unsigned long long)cap->vad.frames, cap->vad.last_db,
                             cap->vad.noise_db, cap->vad.speech_run, cap->vad.last_speech, ev);
                if (cap->utterance != NULL) {
                    if (waiting_for_speech) {
                        /* Continuous wake mode: keep a bounded sliding window
                         * of recent frames while waiting for speech so long
                         * silence never fills or truncates the utterance
                         * buffer. On SPEECH_START trim to the pre-roll tail
                         * so the onset is preserved without old silence. */
                        size_t keep = cap->utterance_preroll;
                        if (keep > 0) {
                            size_t limit = keep * 2u;
                            if (limit > cap->utterance_cap) limit = cap->utterance_cap;
                            if (ev == POKI_VAD_EVENT_SPEECH_START) {
                                size_t tail = keep - POKI_VAD_FRAME_SAMPLES;
                                if (cap->utterance_len > tail) {
                                    memmove(cap->utterance,
                                            cap->utterance + (cap->utterance_len - tail),
                                            tail * sizeof(int16_t));
                                    cap->utterance_len = tail;
                                }
                            } else if (cap->utterance_len + POKI_VAD_FRAME_SAMPLES > limit) {
                                size_t tail = keep;
                                if (tail + POKI_VAD_FRAME_SAMPLES > cap->utterance_cap)
                                    tail = cap->utterance_cap - POKI_VAD_FRAME_SAMPLES;
                                if (tail > cap->utterance_len) tail = cap->utterance_len;
                                memmove(cap->utterance,
                                        cap->utterance + (cap->utterance_len - tail),
                                        tail * sizeof(int16_t));
                                cap->utterance_len = tail;
                            }
                            memcpy(cap->utterance + cap->utterance_len, cap->frame_buf,
                                   POKI_VAD_FRAME_SAMPLES * sizeof(int16_t));
                            cap->utterance_len += POKI_VAD_FRAME_SAMPLES;
                        } else if (ev == POKI_VAD_EVENT_SPEECH_START &&
                                   POKI_VAD_FRAME_SAMPLES <= cap->utterance_cap) {
                            memcpy(cap->utterance, cap->frame_buf,
                                   POKI_VAD_FRAME_SAMPLES * sizeof(int16_t));
                            cap->utterance_len = POKI_VAD_FRAME_SAMPLES;
                        }
                    } else if (cap->utterance_len + POKI_VAD_FRAME_SAMPLES <= cap->utterance_cap) {
                        memcpy(cap->utterance + cap->utterance_len, cap->frame_buf,
                               POKI_VAD_FRAME_SAMPLES * sizeof(int16_t));
                        cap->utterance_len += POKI_VAD_FRAME_SAMPLES;
                    } else {
                        cap->utterance_truncated = 1;
                    }
                }
                if (ev == POKI_VAD_EVENT_SPEECH_START) events |= POKI_CAPTURE_EVENT_SPEECH_START;
                else if (ev == POKI_VAD_EVENT_SPEECH_END) events |= POKI_CAPTURE_EVENT_SPEECH_END;
            }
        }
    }

    /* EOS is reported after queued audio has been converted and detected. */
    if (atomic_load_explicit(&cap->eos, memory_order_acquire) &&
        pokiRingUsed(cap->ring) < cap->frame_bytes && !cap->eos_reported) {
        cap->eos_reported = 1;
        events |= POKI_CAPTURE_EVENT_EOS;
    }

    captureRefreshStats(cap);
    *events_out = events;
    return POKI_OK;
}

const int16_t *pokiCaptureUtterance(const pokiCapture *cap, size_t *samples_out,
                                    int *truncated_out) {
    if (samples_out != NULL) *samples_out = 0;
    if (truncated_out != NULL) *truncated_out = 0;
    if (cap == NULL || cap->utterance == NULL) return NULL;
    if (samples_out != NULL) *samples_out = cap->utterance_len;
    if (truncated_out != NULL) *truncated_out = cap->utterance_truncated;
    return cap->utterance_len > 0 ? cap->utterance : NULL;
}

void pokiCaptureGetStats(const pokiCapture *cap, pokiCaptureStats *out) {
    if (out == NULL) return;
    if (cap == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = cap->stats;
}

const char *pokiCaptureBackendName(const pokiCapture *cap) {
    if (cap == NULL) return "none";
    return pokiAudioBackendName(cap->backend);
}

const pokiAudioFormat *pokiCaptureFormat(const pokiCapture *cap) {
    if (cap == NULL) return NULL;
    return pokiAudioBackendFormat(cap->backend);
}
