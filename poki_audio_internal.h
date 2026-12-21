/* poki_audio_internal.h - Private backend vtable and registry contract.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Backends implement pokiAudioBackendOps and expose one const ops object.
 * poki_audio.c owns the registry table and the public wrapper calls; capture
 * code never includes this header and only uses the public poki_audio.h API.
 */
#ifndef POKI_AUDIO_INTERNAL_H
#define POKI_AUDIO_INTERNAL_H

#include "poki_audio.h"

#include <stddef.h>

/* Maximum source frames a backend hands to one callback invocation. Bounds
 * the backend's scratch buffer and keeps chunks below the converter limit. */
#define POKI_AUDIO_MAX_CHUNK_FRAMES 1024u

/* Backend operations. Each function is called on the main thread except the
 * data callback, which the backend's capture thread invokes with the
 * pokiAudioBackend fields `cb` and `user` already set by pokiAudioStart().
 *
 * `open` fills b->impl and b->format. On failure it must free any partial
 * state it allocated and return a POKI_E* code. `start` creates the capture
 * thread and may fail; `stop` joins it (called only after a successful start);
 * `close` releases impl and is called once after stop (if running). */
typedef struct pokiAudioBackendOps {
    const char *name; /* Stable backend id: "alsa", "fake". */
    POKI_WARN_UNUSED_RESULT int (*open)(pokiAudioBackend *b, const pokiAudioFormat *requested,
                                        const char *source);
    POKI_WARN_UNUSED_RESULT int (*start)(pokiAudioBackend *b);
    POKI_WARN_UNUSED_RESULT int (*stop)(pokiAudioBackend *b);
    void (*close)(pokiAudioBackend *b);
} pokiAudioBackendOps;

/* Concrete handle definition. `impl` and `format` are written by open();
 * `cb`/`user` by pokiAudioStart() before the thread starts; `running` is main
 * thread only. */
struct pokiAudioBackend {
    const pokiAudioBackendOps *ops; /* Registered vtable; static storage. */
    void *impl;                     /* Backend-private state; owned by close. */
    pokiAudioFormat format;         /* Negotiated actual format. */
    pokiAudioCallback cb;           /* Data callback, valid while running. */
    void *user;                     /* Opaque callback argument. */
    int running;                    /* 1 between successful start and stop. */
};

/* Built-in backend vtables, linked when their source file is compiled. */
extern const pokiAudioBackendOps pokiAudioFakeOps;

#ifdef POKI_WITH_ALSA
extern const pokiAudioBackendOps pokiAudioAlsaOps;
#endif

#endif /* POKI_AUDIO_INTERNAL_H */
