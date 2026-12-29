/* poki_test_worker.c - Unit tests for the bounded STT/LLM worker thread.
 *
 * Uses a tiny in-memory native model so transcription is deterministic,
 * offline and fast (no Whisper model or network required).
 */
#include "poki_test.h"

#include "poki_llm.h"
#include "poki_mem.h"
#include "poki_worker.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Minimal append-only builder for a valid POKISTT1 model (< 4 KiB). */
typedef struct modelBuf {
    unsigned char data[4096];
    size_t len;
} modelBuf;

/* Append raw bytes to the builder. */
static void putBytes(modelBuf *b, const void *src, size_t len) {
    if (b->len + len > sizeof(b->data)) abort();
    memcpy(b->data + b->len, src, len);
    b->len += len;
}

/* Append a little-endian 16-bit unsigned integer. */
static void putU16(modelBuf *b, uint16_t v) {
    unsigned char x[2];
    x[0] = (unsigned char)(v & 0xffu);
    x[1] = (unsigned char)((v >> 8) & 0xffu);
    putBytes(b, x, sizeof(x));
}

/* Append a little-endian 32-bit unsigned integer. */
static void putU32(modelBuf *b, uint32_t v) {
    unsigned char x[4];
    x[0] = (unsigned char)(v & 0xffu);
    x[1] = (unsigned char)((v >> 8) & 0xffu);
    x[2] = (unsigned char)((v >> 16) & 0xffu);
    x[3] = (unsigned char)((v >> 24) & 0xffu);
    putBytes(b, x, sizeof(x));
}

/* Append a little-endian IEEE-754 float. */
static void putF32(modelBuf *b, float v) {
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    putU32(b, bits);
}

/* Build a 26 -> 2 softmax model with fixed logits [1, 0] ("yes", 73%). */
static void buildSimpleModel(modelBuf *b) {
    uint32_t i = 0;

    memset(b, 0, sizeof(*b));
    putBytes(b, "POKISTT1", 8);
    putU32(b, 1);  /* Version. */
    putU32(b, 26); /* MFCC features. */
    putU32(b, 2);  /* Labels. */
    putU32(b, 1);  /* Layers. */
    putU32(b, 26); /* Layer input dim. */
    putU32(b, 2);  /* Layer output dim. */
    putU32(b, 2);  /* Softmax activation. */
    putU16(b, 3);
    putBytes(b, "yes", 3);
    putU16(b, 2);
    putBytes(b, "no", 2);
    putF32(b, 1.0f); /* Bias for "yes". */
    putF32(b, 0.0f); /* Bias for "no". */
    for (i = 0; i < 52; i++)
        putF32(b, 0.0f); /* Zero weights. */
}

/* Write `b` into `path` with mode 0600. Returns 0 on success. */
static int writeFile(const char *path, const modelBuf *b) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    size_t off = 0;

    if (fd < 0) return -1;
    while (off < b->len) {
        ssize_t n = write(fd, b->data + off, b->len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    return close(fd);
}

/* Create a temporary directory for the test model. */
static int makeTempDir(char *out, size_t out_size) {
    const char *tmpl = "/tmp/poki_worker_test_XXXXXX";

    if (out_size < strlen(tmpl) + 1u) return -1;
    memcpy(out, tmpl, strlen(tmpl) + 1u);
    return mkdtemp(out) != NULL ? 0 : -1;
}

/* Build a deterministic non-silent 16 kHz tone. */
static void fillTone(int16_t *pcm, size_t samples) {
    size_t i = 0;

    for (i = 0; i < samples; i++)
        pcm[i] = (int16_t)(12000 * ((i / 20) % 2 == 0 ? 1 : -1));
}

/* Wait until `fd` becomes readable within 3 seconds. Returns 1 on readiness,
 * 0 on timeout, -1 on error. */
static int waitReadable(int fd) {
    struct pollfd pfd;
    int rc = -1;

    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    do {
        rc = poll(&pfd, 1, 3000);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) return -1;
    return rc > 0 ? 1 : 0;
}

/* Drain one worker completion event. */
static void drainWorker(int fd) {
    uint64_t val = 0;
    ssize_t n = read(fd, &val, sizeof(val));
    (void)n;
}

/* Validate NULL/range rejection for the public API. */
static int test_validation(void) {
    pokiWorkerConfig cfg;
    pokiWorkerResult res;
    pokiLlmRequest req;
    int16_t pcm[320];
    unsigned id = 99;

    memset(&cfg, 0, sizeof(cfg));
    cfg.stt_model = "/no/such/model.bin";
    fillTone(pcm, 320);
    ASSERT_EQ(pokiWorkerPoll(NULL, &res), POKI_EINVAL);
    ASSERT_EQ(pokiWorkerSubmitStt(NULL, pcm, 320, 1, "tag", &id), POKI_EINVAL);
    ASSERT_EQ(id, 0u);
    ASSERT_EQ(pokiWorkerFd(NULL), -1);
    pokiWorkerFree(NULL);

    memset(&req, 0, sizeof(req));
    req.provider = "gemini";
    req.model = "gemini-2.5-flash";
    req.prompt = "ciao";
    ASSERT_EQ(pokiWorkerSubmitLlm(NULL, &req, 0, NULL, &id), POKI_EINVAL);

    {
        pokiWorker *w = pokiWorkerCreate(&cfg);
        ASSERT_NOT_NULL(w);
        ASSERT_TRUE(pokiWorkerFd(w) >= 0);
        ASSERT_EQ(pokiWorkerPoll(w, NULL), POKI_EINVAL);
        ASSERT_EQ(pokiWorkerSubmitStt(w, NULL, 320, 0, NULL, &id), POKI_EINVAL);
        ASSERT_EQ(pokiWorkerSubmitStt(w, pcm, 0, 0, NULL, &id), POKI_EINVAL);
        ASSERT_EQ(pokiWorkerSubmitStt(w, pcm, POKI_STT_MAX_SAMPLES + 1u, 0, NULL, &id),
                  POKI_EINVAL);
        ASSERT_EQ(
            pokiWorkerSubmitStt(w, pcm, 320, 0, "0123456789012345678901234567890123456789", &id),
            POKI_EINVAL);
        ASSERT_EQ(pokiWorkerSubmitLlm(w, NULL, 0, NULL, &id), POKI_EINVAL);
        ASSERT_EQ(pokiWorkerPoll(w, &res), 0);
        pokiWorkerFree(w);
    }
    return 0;
}

/* Submit STT jobs and verify results, eventfd wakeup, echo fields and that a
 * full bounded queue fails closed with POKI_EFULL. */
static int test_stt_jobs_and_queue_bound(void) {
    char dir[256];
    char path[512];
    modelBuf b;
    pokiWorkerConfig cfg;
    pokiWorker *w = NULL;
    pokiWorkerResult res;
    int16_t pcm[800];
    unsigned ids[POKI_WORKER_QUEUE_CAP];
    unsigned i = 0;
    size_t baseline = pokiMemLiveCount();

    ASSERT_EQ(makeTempDir(dir, sizeof(dir)), 0);
    snprintf(path, sizeof(path), "%s/model.bin", dir);
    buildSimpleModel(&b);
    ASSERT_EQ(writeFile(path, &b), 0);
    fillTone(pcm, 800);

    memset(&cfg, 0, sizeof(cfg));
    cfg.stt_engine = "native";
    cfg.stt_model = path;
    w = pokiWorkerCreate(&cfg);
    ASSERT_NOT_NULL(w);

    for (i = 0; i < POKI_WORKER_QUEUE_CAP; i++) {
        ASSERT_EQ(pokiWorkerSubmitStt(w, pcm, 800, 7 + (int)i, "speech", &ids[i]), POKI_OK);
        ASSERT_TRUE(ids[i] > 0u);
    }
    /* Bounded queue is full: the fifth job must fail without blocking. */
    ASSERT_EQ(pokiWorkerSubmitStt(w, pcm, 800, 99, "speech", &ids[0]), POKI_EFULL);

    for (i = 0; i < POKI_WORKER_QUEUE_CAP; i++) {
        ASSERT_EQ(waitReadable(pokiWorkerFd(w)), 1);
        drainWorker(pokiWorkerFd(w));
        ASSERT_EQ(pokiWorkerPoll(w, &res), 1);
        ASSERT_EQ(res.kind, POKI_WORKER_STT);
        ASSERT_EQ(res.status, POKI_OK);
        ASSERT_STR_EQ(res.text, "yes");
        ASSERT_EQ(res.confidence, 73);
        ASSERT_STR_EQ(res.tag, "speech");
        ASSERT_EQ(res.mode, 7 + (int)i);
    }
    ASSERT_EQ(pokiWorkerPoll(w, &res), 0);
    pokiWorkerFree(w);
    ASSERT_EQ(unlink(path), 0);
    ASSERT_EQ(rmdir(dir), 0);
    ASSERT_EQ(pokiMemLiveCount(), baseline);
    return 0;
}

/* An LLM job completes on the worker and propagates its status without
 * blocking the main thread or leaking the copied request strings. */
static int test_llm_job_and_shutdown(void) {
    pokiWorker *w = NULL;
    pokiWorkerConfig cfg;
    pokiWorkerResult res;
    pokiLlmRequest req;
    unsigned id = 0;
    size_t baseline = pokiMemLiveCount();

    memset(&cfg, 0, sizeof(cfg));
    w = pokiWorkerCreate(&cfg);
    ASSERT_NOT_NULL(w);
    memset(&req, 0, sizeof(req));
    /* Unknown provider fails validation before any network or credential use,
     * keeping the test hermetic even with WITH_CURL=1 and API keys in env. */
    req.provider = "bogus";
    req.model = "gemini-2.5-flash";
    req.prompt = "Che ore sono?";
    req.system_prompt = "Rispondi in italiano.";
    req.max_tokens = 128;
    req.timeout_ms = 1000;
    ASSERT_EQ(pokiWorkerSubmitLlm(w, &req, 1, "llm", &id), POKI_OK);
    ASSERT_TRUE(id > 0u);

    ASSERT_EQ(waitReadable(pokiWorkerFd(w)), 1);
    drainWorker(pokiWorkerFd(w));
    ASSERT_EQ(pokiWorkerPoll(w, &res), 1);
    ASSERT_EQ(res.kind, POKI_WORKER_LLM);
    ASSERT_EQ(res.id, id);
    ASSERT_EQ(res.mode, 1);
    ASSERT_STR_EQ(res.tag, "llm");
    ASSERT_EQ(res.status, pokiLlmAvailable() ? POKI_EINVAL : POKI_EPERM);
    ASSERT_STR_EQ(res.text, "");

    /* Freeing with no pending job is safe and leaks nothing. */
    pokiWorkerFree(w);
    ASSERT_EQ(pokiMemLiveCount(), baseline);
    return 0;
}

int main(void) {
    TEST(test_validation);
    TEST(test_stt_jobs_and_queue_bound);
    TEST(test_llm_job_and_shutdown);
    return 0;
}
