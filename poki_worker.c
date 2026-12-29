/* poki_worker.c - Bounded single-worker queue for STT and LLM jobs.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Whisper model loading / inference and libcurl LLM calls can take seconds.
 * Running them on pokid's epoll loop would stall IPC (including `poki ui`),
 * timers, capture draining and the GUI. This module owns one worker thread and
 * a fixed array of job slots; see poki_worker.h for the ownership diagram.
 *
 * Shared state is limited to the atomic slot states and the stop flag. Every
 * payload is written before a release store to QUEUED or DONE and read only
 * after the matching acquire load, so no mutex is needed.
 */

#include "poki_worker.h"

#include "poki_log.h"
#include "poki_mem.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

/* Slot lifecycle. Only the main thread moves FREE -> QUEUED and DONE -> FREE;
 * only the worker thread moves QUEUED -> RUNNING -> DONE. */
enum pokiWorkerSlotState {
    POKI_WORKER_SLOT_FREE = 0,
    POKI_WORKER_SLOT_QUEUED = 1,
    POKI_WORKER_SLOT_RUNNING = 2,
    POKI_WORKER_SLOT_DONE = 3
};

/* One queued or finished job. Allocated/freed by the main thread. */
typedef struct pokiWorkerJob {
    unsigned id;                      /* Monotonic id assigned at submit. */
    int kind;                         /* enum pokiWorkerKind. */
    int mode;                         /* Caller-opaque value. */
    char tag[POKI_WORKER_TAG_MAX];    /* Caller-opaque tag. */
    int status;                       /* Worker writes before DONE. */
    int confidence;                   /* Worker writes for STT. */
    int truncated;                    /* Caller-supplied for STT. */
    size_t samples;                   /* Caller-supplied for STT. */
    int16_t *pcm;                     /* Owned copy; worker never frees. */
    char text[POKI_WORKER_TEXT_MAX];  /* Result transcript or reply. */
    char prompt[POKI_LLM_PROMPT_MAX]; /* LLM request fields (owned copies). */
    char system_prompt[POKI_LLM_SYSTEM_MAX];
    char base_url[POKI_LLM_BASE_URL_MAX];
    char model[POKI_LLM_MODEL_MAX];
    char provider[POKI_WORKER_PROVIDER_MAX];
    int max_tokens;
    int timeout_ms;
} pokiWorkerJob;

typedef struct pokiWorkerSlot {
    _Atomic int state;  /* enum pokiWorkerSlotState; publishes the payload. */
    pokiWorkerJob *job; /* Non-NULL while state != FREE; main thread owns it. */
} pokiWorkerSlot;

struct pokiWorker {
    pthread_t thread;                    /* Single worker thread. */
    int started;                         /* 1 after pthread_create succeeded. */
    int req_fd;                          /* Main -> worker eventfd. */
    int done_fd;                         /* Worker -> main eventfd. */
    _Atomic int stop;                    /* Set by Free(), read by worker. */
    unsigned next_id;                    /* Main thread only. */
    char engine[POKI_WORKER_ENGINE_MAX]; /* STT engine id, copied at Create. */
    char model[POKI_WORKER_MODEL_MAX];   /* STT model path, copied at Create. */
    pokiSttConfig stt_cfg;               /* STT config, copied at Create. */
    int stt_failed;                      /* Worker thread only: log once. */
    pokiStt *stt;                        /* Worker thread only, lazy. */
    pokiWorkerSlot slots[POKI_WORKER_QUEUE_CAP];
};

/* =============================================================================
 * Eventfd and string helpers
 * ==========================================================================*/

/* Signal an eventfd by adding 1. EINTR is retried; other errors are reported. */
static int workerSignal(int fd) {
    uint64_t one = 1;
    ssize_t n = 0;

    for (;;) {
        n = write(fd, &one, sizeof(one));
        if (n == (ssize_t)sizeof(one)) return POKI_OK;
        if (n < 0 && errno == EINTR) continue;
        return POKI_EIO;
    }
}

/* Drain an eventfd. Returns 0 on success, -1 on a non-transient error. */
static int workerDrain(int fd) {
    uint64_t val = 0;
    ssize_t n = 0;

    for (;;) {
        n = read(fd, &val, sizeof(val));
        if (n == (ssize_t)sizeof(val) || (n < 0 && errno == EAGAIN)) return 0;
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
}

/* Copy a NUL-terminated string into a fixed buffer. Returns POKI_EINVAL when
 * `src` is NULL or does not fit (fail closed rather than truncating a path or
 * provider id). */
static int workerCopyStr(char *dst, size_t dst_size, const char *src) {
    size_t len = 0;

    if (src == NULL || dst_size == 0) return POKI_EINVAL;
    len = strlen(src);
    if (len >= dst_size) return POKI_EINVAL;
    memcpy(dst, src, len + 1u);
    return POKI_OK;
}

/* =============================================================================
 * Worker thread
 * ==========================================================================*/

/* Create the STT engine on the worker thread on first use. Model loading is
 * lazy and stays on this thread for the lifetime of the worker. Returns
 * POKI_OK or a negative error code; logs a warning once per worker. */
static int workerEnsureStt(pokiWorker *w) {
    int rc = POKI_OK;

    if (w->stt != NULL) return POKI_OK;
    if (w->model[0] == '\0') return POKI_EINVAL;
    rc = pokiSttCreate(w->engine, w->model, &w->stt_cfg, &w->stt);
    if (rc != POKI_OK) {
        w->stt = NULL;
        if (!w->stt_failed) {
            pokiLogWarn("stt", "cannot load model '%s' with engine '%s': %s", w->model, w->engine,
                        pokiStrError(rc));
            w->stt_failed = 1;
        }
    }
    return rc;
}

/* Execute one job and store its outcome in `job`. Never aborts or exits. */
static void workerRunJob(pokiWorker *w, pokiWorkerJob *job) {
    job->text[0] = '\0';
    job->status = POKI_EINVAL;

    if (job->kind == POKI_WORKER_STT) {
        char text[POKI_STT_TEXT_MAX];
        int confidence = 0;
        int rc = workerEnsureStt(w);
        int trc = POKI_OK;

        if (rc == POKI_OK && job->pcm != NULL && job->samples > 0) {
            trc =
                pokiSttTranscribe(w->stt, job->pcm, job->samples, text, sizeof(text), &confidence);
        }
        if (rc != POKI_OK) job->status = rc;
        else if (trc != POKI_OK) {
            job->status = trc;
            pokiLogWarn("stt", "transcription failed: %s", pokiStrError(trc));
        } else {
            snprintf(job->text, sizeof(job->text), "%s", text);
            job->confidence = confidence;
            job->status = POKI_OK;
            pokiLogInfo("stt", "transcribed %zu samples (confidence=%d, truncated=%d)",
                        job->samples, confidence, job->truncated);
            pokiLogDebug("stt", "transcript: %s", job->text);
        }
    } else if (job->kind == POKI_WORKER_LLM) {
        pokiLlmRequest req;
        int rc = POKI_OK;

        memset(&req, 0, sizeof(req));
        req.provider = job->provider;
        req.model = job->model;
        req.base_url = job->base_url[0] != '\0' ? job->base_url : NULL;
        req.system_prompt = job->system_prompt[0] != '\0' ? job->system_prompt : NULL;
        req.prompt = job->prompt;
        req.max_tokens = job->max_tokens;
        req.timeout_ms = job->timeout_ms;
        req.cancel = NULL;
        rc = pokiLlmComplete(&req, job->text, sizeof(job->text));
        job->status = rc;
        if (rc == POKI_OK)
            pokiLogInfo("llm", "reply from provider '%s' (%zu bytes)", job->provider,
                        strlen(job->text));
        else
            pokiLogWarn("llm", "provider '%s' request failed: %s", job->provider, pokiStrError(rc));
    }
}

/* Worker entry point: wait on req_fd, drain it, then process every QUEUED slot.
 * Draining the counter and scanning the whole array correctly handles
 * coalesced eventfd notifications. */
static void *workerMain(void *user) {
    pokiWorker *w = (pokiWorker *)user;
    unsigned i = 0;

    for (;;) {
        if (workerDrain(w->req_fd) != 0) {
            if (!atomic_load_explicit(&w->stop, memory_order_acquire))
                pokiLogWarn("worker", "request eventfd read failed");
            break;
        }
        if (atomic_load_explicit(&w->stop, memory_order_acquire)) break;

        for (i = 0; i < POKI_WORKER_QUEUE_CAP; i++) {
            pokiWorkerSlot *slot = &w->slots[i];
            pokiWorkerJob *job = NULL;

            if (atomic_load_explicit(&slot->state, memory_order_acquire) != POKI_WORKER_SLOT_QUEUED)
                continue;
            job = slot->job;
            if (job == NULL) continue;
            atomic_store_explicit(&slot->state, POKI_WORKER_SLOT_RUNNING, memory_order_relaxed);
            workerRunJob(w, job);
            atomic_store_explicit(&slot->state, POKI_WORKER_SLOT_DONE, memory_order_release);
            if (workerSignal(w->done_fd) != POKI_OK) break;
        }
    }
    pokiSttFree(w->stt);
    w->stt = NULL;
    return NULL;
}

/* Return an unused slot index, or a negative error code. Only the main thread
 * claims FREE slots, so a relaxed load is sufficient; the worker never sets a
 * slot back to FREE. */
static int workerFindFreeSlot(const pokiWorker *w) {
    unsigned i = 0;

    for (i = 0; i < POKI_WORKER_QUEUE_CAP; i++) {
        if (atomic_load_explicit(&w->slots[i].state, memory_order_relaxed) == POKI_WORKER_SLOT_FREE)
            return (int)i;
    }
    return POKI_EFULL;
}

/* Publish a completely initialized job into `slot_idx` with a release store.
 * The worker may only read `job` after the matching acquire load. */
static void workerPublishSlot(pokiWorker *w, int slot_idx, pokiWorkerJob *job) {
    job->id = ++w->next_id;
    w->slots[slot_idx].job = job;
    atomic_store_explicit(&w->slots[slot_idx].state, POKI_WORKER_SLOT_QUEUED, memory_order_release);
}

/* =============================================================================
 * Public API
 * ==========================================================================*/

/* Create the worker. See header for arguments, ownership and threading. */
pokiWorker *pokiWorkerCreate(const pokiWorkerConfig *cfg) {
    pokiWorker *w = NULL;
    int rc = POKI_OK;

    w = (pokiWorker *)pokiCalloc(1, sizeof(*w));
    if (w == NULL) return NULL;
    w->req_fd = -1;
    w->done_fd = -1;
    atomic_init(&w->stop, 0);
    pokiSttConfigInit(&w->stt_cfg);

    if (cfg != NULL) {
        const char *engine =
            cfg->stt_engine != NULL && cfg->stt_engine[0] != '\0' ? cfg->stt_engine : "auto";
        if (workerCopyStr(w->engine, sizeof(w->engine), engine) != POKI_OK ||
            workerCopyStr(w->model, sizeof(w->model),
                          cfg->stt_model != NULL ? cfg->stt_model : "") != POKI_OK) {
            pokiFree(w);
            return NULL;
        }
        if (cfg->stt_cfg != NULL) w->stt_cfg = *cfg->stt_cfg;
    } else {
        snprintf(w->engine, sizeof(w->engine), "auto");
    }

    w->req_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    w->done_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (w->req_fd < 0 || w->done_fd < 0) goto cleanup;

    rc = pthread_create(&w->thread, NULL, workerMain, w);
    if (rc != 0) goto cleanup;
    w->started = 1;
    return w;

cleanup:
    if (w->req_fd >= 0) close(w->req_fd);
    if (w->done_fd >= 0) close(w->done_fd);
    pokiFree(w);
    return NULL;
}

/* Stop the worker and release every resource. See header for ownership. */
void pokiWorkerFree(pokiWorker *w) {
    unsigned i = 0;

    if (w == NULL) return;
    atomic_store_explicit(&w->stop, 1, memory_order_release);
    /* req_fd is still open and its counter is drained by the worker, so this
     * write cannot fail with EAGAIN; EINTR is retried inside workerSignal().
     * Ignore the status only to keep shutdown best-effort if the fd broke. */
    if (w->req_fd >= 0) (void)workerSignal(w->req_fd);
    /* pthread_join is called once on a joinable thread created by Create. */
    if (w->started) (void)pthread_join(w->thread, NULL);

    /* After join the worker owns no slots; release any QUEUED/DONE payloads. */
    for (i = 0; i < POKI_WORKER_QUEUE_CAP; i++) {
        pokiWorkerJob *job = w->slots[i].job;
        if (job != NULL) {
            pokiFree(job->pcm);
            job->pcm = NULL;
            pokiFree(job);
            w->slots[i].job = NULL;
        }
        atomic_store_explicit(&w->slots[i].state, POKI_WORKER_SLOT_FREE, memory_order_release);
    }
    if (w->req_fd >= 0) close(w->req_fd);
    if (w->done_fd >= 0) close(w->done_fd);
    pokiSttFree(w->stt);
    pokiFree(w);
}

/* Return the result eventfd for the main loop. */
int pokiWorkerFd(const pokiWorker *w) {
    return w != NULL ? w->done_fd : -1;
}

/* Queue one STT job. See header for arguments, ownership and threading. */
int pokiWorkerSubmitStt(pokiWorker *w, const int16_t *pcm, size_t samples, int mode,
                        const char *tag, unsigned *id_out) {
    pokiWorkerJob *job = NULL;
    size_t bytes = 0;
    int slot_idx = POKI_EFULL;
    int rc = POKI_OK;

    if (id_out != NULL) *id_out = 0;
    if (w == NULL || pcm == NULL || samples == 0 || samples > POKI_STT_MAX_SAMPLES ||
        w->model[0] == '\0')
        return POKI_EINVAL;
    if (tag != NULL && strlen(tag) >= POKI_WORKER_TAG_MAX) return POKI_EINVAL;
    if (pokiMulSize(samples, sizeof(int16_t), &bytes) != POKI_OK) return POKI_EINVAL;

    slot_idx = workerFindFreeSlot(w);
    if (slot_idx < 0) return slot_idx;

    job = (pokiWorkerJob *)pokiCalloc(1, sizeof(*job));
    if (job == NULL) return POKI_ENOMEM;
    job->pcm = (int16_t *)pokiMalloc(bytes);
    if (job->pcm == NULL) {
        rc = POKI_ENOMEM;
        goto cleanup;
    }
    memcpy(job->pcm, pcm, bytes);
    job->kind = POKI_WORKER_STT;
    job->mode = mode;
    job->samples = samples;
    if (tag != NULL) snprintf(job->tag, sizeof(job->tag), "%s", tag);

    workerPublishSlot(w, slot_idx, job);
    if (workerSignal(w->req_fd) != POKI_OK) {
        /* Cannot wake the worker: stop it; pokiWorkerFree() releases slots. */
        atomic_store_explicit(&w->stop, 1, memory_order_release);
        if (id_out != NULL) *id_out = 0;
        return POKI_EIO;
    }
    if (id_out != NULL) *id_out = job->id;
    return POKI_OK;

cleanup:
    pokiFree(job);
    return rc;
}

/* Queue one LLM completion job. See header for arguments and ownership. */
int pokiWorkerSubmitLlm(pokiWorker *w, const pokiLlmRequest *req, int mode, const char *tag,
                        unsigned *id_out) {
    pokiWorkerJob *job = NULL;
    int slot_idx = POKI_EFULL;
    int rc = POKI_OK;

    if (id_out != NULL) *id_out = 0;
    if (w == NULL || req == NULL || req->provider == NULL || req->model == NULL ||
        req->prompt == NULL)
        return POKI_EINVAL;
    if (tag != NULL && strlen(tag) >= POKI_WORKER_TAG_MAX) return POKI_EINVAL;

    slot_idx = workerFindFreeSlot(w);
    if (slot_idx < 0) return slot_idx;

    job = (pokiWorkerJob *)pokiCalloc(1, sizeof(*job));
    if (job == NULL) return POKI_ENOMEM;
    job->kind = POKI_WORKER_LLM;
    job->mode = mode;
    job->max_tokens = req->max_tokens;
    job->timeout_ms = req->timeout_ms;
    if (tag != NULL) snprintf(job->tag, sizeof(job->tag), "%s", tag);
    if (workerCopyStr(job->provider, sizeof(job->provider), req->provider) != POKI_OK ||
        workerCopyStr(job->model, sizeof(job->model), req->model) != POKI_OK ||
        workerCopyStr(job->prompt, sizeof(job->prompt), req->prompt) != POKI_OK ||
        (req->base_url != NULL &&
         workerCopyStr(job->base_url, sizeof(job->base_url), req->base_url) != POKI_OK) ||
        (req->system_prompt != NULL && workerCopyStr(job->system_prompt, sizeof(job->system_prompt),
                                                     req->system_prompt) != POKI_OK)) {
        rc = POKI_EINVAL;
        goto cleanup;
    }

    workerPublishSlot(w, slot_idx, job);
    if (workerSignal(w->req_fd) != POKI_OK) {
        atomic_store_explicit(&w->stop, 1, memory_order_release);
        if (id_out != NULL) *id_out = 0;
        return POKI_EIO;
    }
    if (id_out != NULL) *id_out = job->id;
    return POKI_OK;

cleanup:
    pokiFree(job);
    return rc;
}

/* Pop one completed result. See header for arguments and return values. */
int pokiWorkerPoll(pokiWorker *w, pokiWorkerResult *out) {
    unsigned i = 0;

    if (w == NULL || out == NULL) return POKI_EINVAL;
    for (i = 0; i < POKI_WORKER_QUEUE_CAP; i++) {
        pokiWorkerSlot *slot = &w->slots[i];
        pokiWorkerJob *job = slot->job;

        if (atomic_load_explicit(&slot->state, memory_order_acquire) != POKI_WORKER_SLOT_DONE ||
            job == NULL)
            continue;
        memset(out, 0, sizeof(*out));
        out->id = job->id;
        out->kind = job->kind;
        out->mode = job->mode;
        snprintf(out->tag, sizeof(out->tag), "%s", job->tag);
        out->status = job->status;
        out->confidence = job->confidence;
        out->truncated = job->truncated;
        snprintf(out->text, sizeof(out->text), "%s", job->text);
        pokiFree(job->pcm);
        pokiFree(job);
        slot->job = NULL;
        atomic_store_explicit(&slot->state, POKI_WORKER_SLOT_FREE, memory_order_release);
        return 1;
    }
    return 0;
}
