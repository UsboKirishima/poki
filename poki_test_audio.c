/* poki_test_audio.c - Tests for audio formats and capture backends. */
#include "poki_test.h"
#include "poki_audio.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Create a temporary file containing `data` and return its path in `path`. */
static int writeTempFile(char *path, size_t path_size, const void *data, size_t len) {
    int fd = -1;
    size_t off = 0;
    const unsigned char *bytes = (const unsigned char *)data;

    if (path_size < 32) return -1;
    memcpy(path, "/tmp/poki_test_audio_XXXXXX", 28);
    fd = mkstemp(path);
    if (fd < 0) return -1;
    while (off < len) {
        ssize_t n = write(fd, bytes + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(path);
            return -1;
        }
        off += (size_t)n;
    }
    if (close(fd) != 0) {
        unlink(path);
        return -1;
    }
    return 0;
}

/* Test callback accumulator. `out` is filled sequentially from offset 0 and
 * only read by the main thread after the capture thread is joined. */
typedef struct captureProbe {
    unsigned char *out;
    size_t out_cap;
    size_t bytes;
    size_t chunks;
    atomic_int eos;
} captureProbe;

static void probeCallback(void *user, const void *data, size_t bytes) {
    captureProbe *p = (captureProbe *)user;

    if (bytes == 0) {
        atomic_fetch_add(&p->eos, 1);
        return;
    }
    p->chunks++;
    if (p->out != NULL && p->bytes < p->out_cap) {
        size_t room = p->out_cap - p->bytes;
        size_t copy = bytes < room ? bytes : room;
        memcpy(p->out + p->bytes, data, copy);
    }
    p->bytes += bytes;
}

/* Wait until the probe observes end-of-stream, then stop the backend.
 * Uses short sleeps only as a test harness poll; capture itself is event
 * driven. Returns 1 if EOS was observed within the deadline. */
static int waitAndStop(pokiAudioBackend *b, captureProbe *p) {
    int i = 0;
    int saw_eos = 0;
    struct timespec ts;

    ts.tv_sec = 0;
    ts.tv_nsec = 1000000; /* 1 ms */
    for (i = 0; i < 2000; i++) {
        if (atomic_load(&p->eos) > 0) {
            saw_eos = 1;
            break;
        }
        (void)nanosleep(&ts, NULL);
    }
    ASSERT_EQ(pokiAudioStop(b), POKI_OK);
    return saw_eos;
}

static int test_format_parse(void) {
    int fmt = -1;

    ASSERT_EQ(pokiAudioFormatParse("s16le", &fmt), POKI_OK);
    ASSERT_EQ(fmt, POKI_AUDIO_FMT_S16LE);
    ASSERT_EQ(pokiAudioFormatParse("s32le", &fmt), POKI_OK);
    ASSERT_EQ(fmt, POKI_AUDIO_FMT_S32LE);
    ASSERT_EQ(pokiAudioFormatParse("f32le", &fmt), POKI_OK);
    ASSERT_EQ(fmt, POKI_AUDIO_FMT_F32LE);
    ASSERT_EQ(pokiAudioFormatParse("bogus", &fmt), POKI_EINVAL);
    ASSERT_EQ(pokiAudioFormatParse(NULL, &fmt), POKI_EINVAL);
    ASSERT_EQ(pokiAudioFormatParse("s16le", NULL), POKI_EINVAL);
    return 0;
}

static int test_backend_availability_and_errors(void) {
    pokiAudioBackend *b = NULL;
    pokiAudioFormat bad;

    ASSERT_EQ(pokiAudioBackendAvailable("fake"), 1);
    ASSERT_EQ(pokiAudioBackendAvailable("nope"), 0);
    ASSERT_EQ(pokiAudioBackendAvailable(NULL), 0);
    ASSERT_EQ(pokiAudioBackendAvailable("auto"), 1);
#ifdef POKI_WITH_ALSA
    ASSERT_EQ(pokiAudioBackendAvailable("alsa"), 1);
#else
    ASSERT_EQ(pokiAudioBackendAvailable("alsa"), 0);
#endif

    ASSERT_EQ(pokiAudioOpen("fake", NULL, NULL, NULL), POKI_EINVAL);
    ASSERT_EQ(pokiAudioOpen("nope", NULL, NULL, &b), POKI_ENOTFOUND);
    ASSERT_NULL(b);
    ASSERT_EQ(pokiAudioOpen("fake", NULL, NULL, &b), POKI_EINVAL);
    ASSERT_NULL(b);
    ASSERT_EQ(pokiAudioOpen("fake", NULL, "/definitely/not/here.pcm", &b), POKI_EIO);
    ASSERT_NULL(b);

    pokiAudioFormatCanonical(&bad);
    bad.reserved = 1;
    ASSERT_EQ(pokiAudioOpen("fake", &bad, "/tmp/x", &b), POKI_EINVAL);
    ASSERT_NULL(b);

    ASSERT_STR_EQ(pokiAudioBackendName(NULL), "none");
    ASSERT_NULL(pokiAudioBackendFormat(NULL));
    pokiAudioClose(NULL);

    /* A non-regular source is rejected, not read forever. */
    ASSERT_EQ(pokiAudioOpen("fake", NULL, "/dev/null", &b), POKI_EINVAL);
    ASSERT_NULL(b);

    /* Default/auto resolves to the first compiled backend. With ALSA that is
     * "alsa" (use a bogus device so no real hardware is touched); without it
     * that is "fake", which needs a source path. */
#ifdef POKI_WITH_ALSA
    ASSERT_EQ(pokiAudioOpen(NULL, NULL, "poki_no_such_alsa_device", &b), POKI_EIO);
    ASSERT_NULL(b);
    ASSERT_EQ(pokiAudioOpen("auto", NULL, "poki_no_such_alsa_device", &b), POKI_EIO);
    ASSERT_NULL(b);
#else
    ASSERT_EQ(pokiAudioOpen(NULL, NULL, NULL, &b), POKI_EINVAL);
    ASSERT_NULL(b);
    ASSERT_EQ(pokiAudioOpen("auto", NULL, NULL, &b), POKI_EINVAL);
    ASSERT_NULL(b);
#endif
    return 0;
}

static int test_fake_stream_canonical(void) {
    enum { FRAMES = 800, CHUNK_FRAMES = 320 };
    int16_t input[FRAMES];
    unsigned char out[FRAMES * 2];
    char path[64];
    pokiAudioBackend *b = NULL;
    const pokiAudioFormat *fmt = NULL;
    captureProbe probe;
    int i = 0;
    int saw_eos = 0;

    for (i = 0; i < FRAMES; i++)
        input[i] = (int16_t)((i % 2 == 0) ? 1000 : -1000);
    ASSERT_EQ(writeTempFile(path, sizeof(path), input, sizeof(input)), 0);

    ASSERT_EQ(pokiAudioOpen("fake", NULL, path, &b), POKI_OK);
    ASSERT_NOT_NULL(b);
    ASSERT_STR_EQ(pokiAudioBackendName(b), "fake");
    fmt = pokiAudioBackendFormat(b);
    ASSERT_NOT_NULL(fmt);
    ASSERT_TRUE(pokiAudioFormatIsCanonical(fmt));

    ASSERT_EQ(pokiAudioStop(b), POKI_ESTATE);
    ASSERT_EQ(pokiAudioStart(b, NULL, NULL), POKI_EINVAL);

    memset(&probe, 0, sizeof(probe));
    probe.out = out;
    probe.out_cap = sizeof(out);
    atomic_init(&probe.eos, 0);

    ASSERT_EQ(pokiAudioStart(b, probeCallback, &probe), POKI_OK);
    ASSERT_EQ(pokiAudioStart(b, probeCallback, &probe), POKI_ESTATE);
    saw_eos = waitAndStop(b, &probe);
    ASSERT_EQ(saw_eos, 1);
    ASSERT_EQ(atomic_load(&probe.eos), 1);
    ASSERT_EQ(probe.bytes, sizeof(input));
    ASSERT_EQ(probe.chunks, (long long)((FRAMES + CHUNK_FRAMES - 1) / CHUNK_FRAMES));
    ASSERT_EQ(memcmp(out, input, sizeof(input)), 0);
    ASSERT_EQ(pokiAudioStop(b), POKI_ESTATE);

    /* Restart rewinds the file and delivers the same stream again. */
    memset(&probe, 0, sizeof(probe));
    probe.out = out;
    probe.out_cap = sizeof(out);
    atomic_init(&probe.eos, 0);
    ASSERT_EQ(pokiAudioStart(b, probeCallback, &probe), POKI_OK);
    saw_eos = waitAndStop(b, &probe);
    ASSERT_EQ(saw_eos, 1);
    ASSERT_EQ(probe.bytes, sizeof(input));
    ASSERT_EQ(memcmp(out, input, sizeof(input)), 0);

    pokiAudioClose(b);
    unlink(path);
    return 0;
}

static int test_fake_stream_noncanonical(void) {
    enum { FRAMES = 300 };
    int16_t input[FRAMES * 2];
    unsigned char out[FRAMES * 2 * 2];
    char path[64];
    pokiAudioFormat req;
    pokiAudioBackend *b = NULL;
    const pokiAudioFormat *fmt = NULL;
    captureProbe probe;
    int i = 0;
    int saw_eos = 0;

    for (i = 0; i < FRAMES * 2; i++)
        input[i] = (int16_t)(i * 7 - 1000);
    ASSERT_EQ(writeTempFile(path, sizeof(path), input, sizeof(input)), 0);

    pokiAudioFormatCanonical(&req);
    req.sample_rate_hz = 8000;
    req.channels = 2;
    req.sample_format = POKI_AUDIO_FMT_S16LE;

    ASSERT_EQ(pokiAudioOpen("fake", &req, path, &b), POKI_OK);
    fmt = pokiAudioBackendFormat(b);
    ASSERT_NOT_NULL(fmt);
    ASSERT_EQ(fmt->sample_rate_hz, 8000);
    ASSERT_EQ(fmt->channels, 2);
    ASSERT_EQ(fmt->sample_format, POKI_AUDIO_FMT_S16LE);
    ASSERT_TRUE(!pokiAudioFormatIsCanonical(fmt));

    memset(&probe, 0, sizeof(probe));
    probe.out = out;
    probe.out_cap = sizeof(out);
    atomic_init(&probe.eos, 0);
    ASSERT_EQ(pokiAudioStart(b, probeCallback, &probe), POKI_OK);
    saw_eos = waitAndStop(b, &probe);
    ASSERT_EQ(saw_eos, 1);
    ASSERT_EQ(probe.bytes, sizeof(input));
    ASSERT_EQ(memcmp(out, input, sizeof(input)), 0);
    pokiAudioClose(b);
    unlink(path);
    return 0;
}

static int test_fake_empty_and_short_file(void) {
    unsigned char byte = 0xAB;
    char path[64];
    pokiAudioBackend *b = NULL;
    captureProbe probe;
    int saw_eos = 0;

    ASSERT_EQ(writeTempFile(path, sizeof(path), &byte, 0), 0);
    ASSERT_EQ(pokiAudioOpen("fake", NULL, path, &b), POKI_OK);
    memset(&probe, 0, sizeof(probe));
    atomic_init(&probe.eos, 0);
    ASSERT_EQ(pokiAudioStart(b, probeCallback, &probe), POKI_OK);
    saw_eos = waitAndStop(b, &probe);
    ASSERT_EQ(saw_eos, 1);
    ASSERT_EQ(probe.bytes, 0);
    pokiAudioClose(b);

    /* One byte is not a complete s16 frame; it is dropped, then EOS. */
    ASSERT_EQ(writeTempFile(path, sizeof(path), &byte, 1), 0);
    ASSERT_EQ(pokiAudioOpen("fake", NULL, path, &b), POKI_OK);
    memset(&probe, 0, sizeof(probe));
    atomic_init(&probe.eos, 0);
    ASSERT_EQ(pokiAudioStart(b, probeCallback, &probe), POKI_OK);
    saw_eos = waitAndStop(b, &probe);
    ASSERT_EQ(saw_eos, 1);
    ASSERT_EQ(probe.bytes, 0);
    pokiAudioClose(b);

    unlink(path);
    return 0;
}

int main(void) {
    TEST(test_format_parse);
    TEST(test_backend_availability_and_errors);
    TEST(test_fake_stream_canonical);
    TEST(test_fake_stream_noncanonical);
    TEST(test_fake_empty_and_short_file);
    TEST_SUMMARY();
}
