/* poki_stt_internal.h - Private STT engine vtable and registry contract.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Engines implement pokiSttEngineOps and expose one const ops object.
 * poki_stt.c owns the registry table and the public wrapper calls; capture
 * and daemon code never include this header. Adding an engine touches only
 * its own source file and one line in the registry table. The optional
 * "whisper" engine is compiled only when WITH_WHISPER=1.
 */
#ifndef POKI_STT_INTERNAL_H
#define POKI_STT_INTERNAL_H

#include "poki_stt.h"

#include <stddef.h>

/* Engine operations. All calls happen on the engine owner's thread. */
typedef struct pokiSttEngineOps {
    const char *name; /* Stable engine id: "native". */
    POKI_WARN_UNUSED_RESULT int (*open)(pokiStt *stt, const char *model_path,
                                        const pokiSttConfig *cfg);
    void (*close)(pokiStt *stt);
    POKI_WARN_UNUSED_RESULT int (*transcribe)(pokiStt *stt, const int16_t *pcm, size_t sample_count,
                                              char *text_out, size_t text_size, int *confidence);
} pokiSttEngineOps;

/* Concrete handle definition. `impl` is engine-private and owned by close(). */
struct pokiStt {
    const pokiSttEngineOps *ops; /* Static vtable. */
    void *impl;                  /* Engine-private state. */
    pokiSttConfig cfg;           /* Clamped effective configuration. */
};

/* Built-in engine vtable (poki_stt_native.c). */
extern const pokiSttEngineOps pokiSttNativeOps;

#ifdef POKI_WITH_WHISPER
/* Optional whisper.cpp engine vtable (poki_stt_whisper.c). */
extern const pokiSttEngineOps pokiSttWhisperOps;
#endif

#endif /* POKI_STT_INTERNAL_H */
