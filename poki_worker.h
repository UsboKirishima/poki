/* poki_worker.h - Bounded single-worker queue for heavy, blocking jobs.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * pokid's main thread owns the epoll loop, IPC, state machine and capture
 * session. Loading a Whisper model or calling an LLM provider can block for
 * seconds; doing that on the main loop freezes IPC, timers, capture draining
 * and the floating GUI. This module moves both blocking operations to one
 * dedicated worker thread communicating through a bounded slot array and two
 * eventfds:
 *
 *   main thread                         worker thread
 *   -----------                         -------------
 *   submitStt/submitLlm --> [slot QUEUED] --read(req_fd)--> STT / LLM
 *                                       [slot DONE] --write(done_fd)
 *   poll() <--- read(done_fd) ---------- result + free slot
 *
 * Ownership: slots transition FREE -> QUEUED -> RUNNING -> DONE -> FREE. Only
 * the main thread allocates/frees job structures and claims FREE slots; only
 * the worker thread claims QUEUED slots and writes results. Atomic release/
 * acquire stores on `state` publish the payload across the thread boundary.
 */
#ifndef POKI_WORKER_H
#define POKI_WORKER_H

#include "poki_common.h"
#include "poki_llm.h"
#include "poki_stt.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum pending jobs; submission returns POKI_EFULL when full. */
#define POKI_WORKER_QUEUE_CAP 4u
#define POKI_WORKER_TEXT_MAX 2048u /* Result text bytes including NUL. */
#define POKI_WORKER_TAG_MAX 32u    /* Caller-opaque tag bytes including NUL. */
#define POKI_WORKER_ENGINE_MAX 32u
#define POKI_WORKER_MODEL_MAX 512u
#define POKI_WORKER_PROVIDER_MAX 32u

/* Job kinds. */
enum pokiWorkerKind {
    POKI_WORKER_NONE = 0,
    POKI_WORKER_STT = 1, /* Transcribe canonical 16 kHz mono S16LE PCM. */
    POKI_WORKER_LLM = 2  /* Complete one opt-in LLM request. */
};

/* Opaque worker handle. */
typedef struct pokiWorker pokiWorker;

/* Configuration for the worker's lazily created STT engine. Copied by Create. */
typedef struct pokiWorkerConfig {
    const char *stt_engine;       /* "auto", "native", or "whisper". */
    const char *stt_model;        /* Model file path; required for STT jobs. */
    const pokiSttConfig *stt_cfg; /* Optional; defaults when NULL. */
} pokiWorkerConfig;

/* One completed job, copied out by pokiWorkerPoll() on the main thread.
 * `mode` and `tag` are caller-owned opaque values echoed back unchanged.
 * On success `status` is POKI_OK and `text` holds the transcript or reply;
 * on failure `text` is empty and `status` is a negative POKI_E* code. */
typedef struct pokiWorkerResult {
    unsigned id;                     /* Monotonic job id assigned at submit. */
    int kind;                        /* enum pokiWorkerKind. */
    int mode;                        /* Caller-opaque mode echoed back. */
    char tag[POKI_WORKER_TAG_MAX];   /* Caller-opaque tag echoed back. */
    int status;                      /* POKI_OK or negative error code. */
    int confidence;                  /* STT only: 0..100. */
    int truncated;                   /* STT only: 1 if utterance hit the cap. */
    char text[POKI_WORKER_TEXT_MAX]; /* Transcript or sanitized LLM reply. */
} pokiWorkerResult;

/* Create a worker and start its thread. No STT model is loaded here.
 *
 * Arguments:  cfg may be NULL (no STT config); its strings are copied.
 * Returns:    heap handle, or NULL on invalid config / OOM / thread failure.
 * Ownership:  caller releases with pokiWorkerFree().
 * Threading:  main thread only. */
POKI_API pokiWorker *pokiWorkerCreate(const pokiWorkerConfig *cfg);

/* Stop the worker thread and release all resources. NULL is safe.
 *
 * Waits for an in-flight job to finish and frees any still-queued jobs.
 * Threading:  main thread only (after unregistering pokiWorkerFd()). */
POKI_API void pokiWorkerFree(pokiWorker *w);

/* Return the eventfd that becomes readable when results are ready, or -1
 * when `w` is NULL. Register it for POKI_EV_READ in the main event loop;
 * drain it with one read before calling pokiWorkerPoll() in a loop. */
POKI_API int pokiWorkerFd(const pokiWorker *w);

/* Queue one STT job. `pcm` is copied so the caller may free its capture
 * immediately; `samples` must be 1..POKI_STT_MAX_SAMPLES.
 *
 * Arguments:  mode/tag are opaque caller values echoed in the result.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_ENOMEM, or POKI_EFULL (queue full).
 * On failure `*id_out` is set to 0 when non-NULL and no job is queued. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiWorkerSubmitStt(pokiWorker *w, const int16_t *pcm,
                                                         size_t samples, int mode, const char *tag,
                                                         unsigned *id_out);

/* Queue one LLM completion job. All request strings are copied into the job;
 * `req->cancel` is not copied (the daemon passes NULL). Returns the same
 * status codes as pokiWorkerSubmitStt(). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiWorkerSubmitLlm(pokiWorker *w, const pokiLlmRequest *req,
                                                         int mode, const char *tag,
                                                         unsigned *id_out);

/* Pop one completed job into `out` and release its slot.
 *
 * Returns:    1 when a result was copied, 0 when none is ready, or
 *             POKI_EINVAL for NULL arguments. */
POKI_API int pokiWorkerPoll(pokiWorker *w, pokiWorkerResult *out);

#ifdef __cplusplus
}
#endif
#endif /* POKI_WORKER_H */
