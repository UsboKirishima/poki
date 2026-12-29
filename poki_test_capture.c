/* poki_test_capture.c - Tests for backend -> ring -> PCM -> VAD pipeline. */
#include "poki_test.h"
#include "poki_capture.h"

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Write a temporary raw PCM fixture. Returns 0 or -1. */
static int writeTempFile(char *path, size_t path_size, const void *data, size_t len) {
    int fd = -1;
    size_t off = 0;
    const unsigned char *bytes = (const unsigned char *)data;

    if (path_size < 32) return -1;
    memcpy(path, "/tmp/poki_test_capture_XXXXXX", 30);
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

/* Fill `out` with 30 canonical frames: 10 silence, 10 constant speech-level
 * frames, 10 silence. Constant values keep resampling behavior exact. */
static void fillCanonicalFixture(int16_t *out) {
    size_t i = 0;
    size_t total = 30u * POKI_VAD_FRAME_SAMPLES;

    for (i = 0; i < total; i++) {
        size_t frame = i / POKI_VAD_FRAME_SAMPLES;
        out[i] = (frame >= 10u && frame < 20u) ? 8000 : 0;
    }
}

/* Build a 48 kHz stereo source with the same 20 ms frame story: 10 silent,
 * 10 speech, 10 silent. Speech is left channel only, mixed to 4000. */
static void fillStereo48kFixture(int16_t *out) {
    size_t src_frames = 30u * 960u; /* 20 ms at 48 kHz. */
    size_t i = 0;

    for (i = 0; i < src_frames; i++) {
        size_t frame = i / 960u;
        int16_t sample = (frame >= 10u && frame < 20u) ? 8000 : 0;
        out[i * 2] = sample;
        out[i * 2 + 1] = 0;
    }
}

/* Short deterministic VAD config for a 30-frame fixture. */
static void fillVadConfig(pokiVadConfig *vad) {
    pokiVadConfigInit(vad);
    vad->calibration_frames = 2;
    vad->min_speech_frames = 2;
    vad->hangover_frames = 5;
    vad->adapt_noise = 0;
}

/* Drain and poll until EOS or failure. Returns 0 on success, 1 on failure. */
static int drainUntilEos(pokiCapture *cap, unsigned *events_out) {
    unsigned all = 0;
    int i = 0;

    for (i = 0; i < 100; i++) {
        struct pollfd pfd;
        unsigned ev = 0;
        int pr = 0;

        if (pokiCaptureDrain(cap, &ev) != POKI_OK) return 1;
        all |= ev;
        if (all & POKI_CAPTURE_EVENT_EOS) {
            *events_out = all;
            return 0;
        }
        pfd.fd = pokiCaptureFd(cap);
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, 2000);
        if (pr <= 0) return 1;
    }
    return 1;
}

static int test_create_errors(void) {
    pokiCaptureConfig cfg;
    pokiCapture *cap = NULL;
    pokiCaptureStats stats;

    ASSERT_EQ(pokiCaptureCreate(NULL, NULL), POKI_EINVAL);
    pokiCaptureConfigInit(NULL);
    pokiCaptureConfigInit(&cfg);
    ASSERT_NULL(cfg.backend);
    ASSERT_TRUE(cfg.ring_cap_bytes == 0);
    ASSERT_TRUE(cfg.utterance_max_samples == 0);
    ASSERT_EQ(cfg.utterance_wait_for_speech, 0);

    cfg.backend = "nope";
    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_ENOTFOUND);
    ASSERT_NULL(cap);

    cfg.backend = "fake";
    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_EINVAL);
    ASSERT_NULL(cap);

    cfg.source = "/definitely/not/here.pcm";
    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_EIO);
    ASSERT_NULL(cap);

    /* Oversized ring is rejected before opening anything. */
    cfg.source = NULL;
    cfg.ring_cap_bytes = (16u * 1024u * 1024u) + 1u;
    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_EINVAL);
    ASSERT_NULL(cap);
    cfg.ring_cap_bytes = 0;
    cfg.utterance_max_samples = POKI_CAPTURE_MAX_UTTERANCE_SAMPLES + 1u;
    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_EINVAL);
    ASSERT_NULL(cap);

    ASSERT_EQ(pokiCaptureFd(NULL), -1);
    ASSERT_STR_EQ(pokiCaptureBackendName(NULL), "none");
    ASSERT_NULL(pokiCaptureFormat(NULL));
    {
        size_t samples = 99;
        int truncated = 99;
        ASSERT_NULL(pokiCaptureUtterance(NULL, &samples, &truncated));
        ASSERT_EQ(samples, 0);
        ASSERT_EQ(truncated, 0);
        ASSERT_NULL(pokiCaptureUtterance(NULL, NULL, NULL));
    }
    ASSERT_EQ(pokiCaptureStart(NULL), POKI_EINVAL);
    ASSERT_EQ(pokiCaptureStop(NULL), POKI_EINVAL);
    memset(&stats, 0xAA, sizeof(stats));
    pokiCaptureGetStats(NULL, &stats);
    ASSERT_EQ((long long)stats.frames, 0);
    pokiCaptureGetStats(NULL, NULL);
    pokiCaptureFree(NULL);
    return 0;
}

static int test_canonical_pipeline_and_restart(void) {
    enum { FRAMES = 30, SAMPLES = FRAMES * (int)POKI_VAD_FRAME_SAMPLES };
    int16_t fixture[SAMPLES];
    char path[64];
    pokiCaptureConfig cfg;
    pokiVadConfig vad;
    pokiCapture *cap = NULL;
    pokiCaptureStats stats;
    unsigned events = 0;
    unsigned ev = 0;
    const pokiAudioFormat *fmt = NULL;
    int pass = 0;

    fillCanonicalFixture(fixture);
    ASSERT_EQ(writeTempFile(path, sizeof(path), fixture, sizeof(fixture)), 0);
    fillVadConfig(&vad);

    pokiCaptureConfigInit(&cfg);
    cfg.backend = "fake";
    cfg.source = path;
    cfg.vad = &vad;
    cfg.utterance_max_samples = (size_t)SAMPLES;

    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_OK);
    ASSERT_NOT_NULL(cap);
    ASSERT_STR_EQ(pokiCaptureBackendName(cap), "fake");
    fmt = pokiCaptureFormat(cap);
    ASSERT_NOT_NULL(fmt);
    ASSERT_TRUE(pokiAudioFormatIsCanonical(fmt));
    ASSERT_TRUE(pokiCaptureFd(cap) >= 0);

    ASSERT_EQ(pokiCaptureDrain(NULL, &events), POKI_EINVAL);
    ASSERT_EQ(pokiCaptureDrain(cap, NULL), POKI_EINVAL);

    for (pass = 0; pass < 2; pass++) {
        ASSERT_EQ(pokiCaptureStart(cap), POKI_OK);
        ASSERT_EQ(pokiCaptureStart(cap), POKI_ESTATE);
        events = 0;
        ASSERT_EQ(drainUntilEos(cap, &events), 0);
        ASSERT_TRUE((events & POKI_CAPTURE_EVENT_SPEECH_START) != 0);
        ASSERT_TRUE((events & POKI_CAPTURE_EVENT_SPEECH_END) != 0);
        ASSERT_TRUE((events & POKI_CAPTURE_EVENT_EOS) != 0);

        /* A second drain after EOS reports nothing new and keeps final stats. */
        ASSERT_EQ(pokiCaptureDrain(cap, &ev), POKI_OK);
        ASSERT_EQ(ev, 0);

        pokiCaptureGetStats(cap, &stats);
        ASSERT_EQ(stats.raw_bytes, sizeof(fixture));
        ASSERT_EQ(stats.dropped_bytes, 0);
        ASSERT_EQ(stats.ring_overruns, 0);
        ASSERT_EQ(stats.frames, FRAMES);
        ASSERT_EQ(stats.speech_frames, 10);
        ASSERT_EQ(stats.speech_starts, 1);
        ASSERT_EQ(stats.speech_ends, 1);
        ASSERT_EQ(stats.speech_active, 0);
        ASSERT_EQ(stats.speech_detected, 1);
        ASSERT_EQ(stats.eos, 1);
        ASSERT_EQ(stats.utterance_samples, SAMPLES);
        ASSERT_EQ(stats.utterance_truncated, 0);
        {
            size_t samples = 0;
            int truncated = 1;
            const int16_t *utter = pokiCaptureUtterance(cap, &samples, &truncated);
            ASSERT_NOT_NULL(utter);
            ASSERT_EQ(samples, SAMPLES);
            ASSERT_EQ(truncated, 0);
            ASSERT_TRUE(memcmp(utter, fixture, sizeof(fixture)) == 0);
        }

        ASSERT_EQ(pokiCaptureStop(cap), POKI_OK);
        ASSERT_EQ(pokiCaptureStop(cap), POKI_ESTATE);
    }

    pokiCaptureFree(cap);
    unlink(path);
    return 0;
}

static int test_utterance_truncation(void) {
    enum { FRAMES = 30, SAMPLES = FRAMES * (int)POKI_VAD_FRAME_SAMPLES };
    int16_t fixture[SAMPLES];
    char path[64];
    pokiCaptureConfig cfg;
    pokiVadConfig vad;
    pokiCapture *cap = NULL;
    pokiCaptureStats stats;
    unsigned events = 0;
    const int16_t *utter = NULL;
    size_t samples = 0;
    int truncated = 0;

    fillCanonicalFixture(fixture);
    ASSERT_EQ(writeTempFile(path, sizeof(path), fixture, sizeof(fixture)), 0);
    fillVadConfig(&vad);

    pokiCaptureConfigInit(&cfg);
    cfg.backend = "fake";
    cfg.source = path;
    cfg.vad = &vad;
    /* Room for exactly one 20 ms frame: later frames set truncation. */
    cfg.utterance_max_samples = POKI_VAD_FRAME_SAMPLES;
    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_OK);
    ASSERT_EQ(pokiCaptureStart(cap), POKI_OK);
    ASSERT_EQ(drainUntilEos(cap, &events), 0);
    utter = pokiCaptureUtterance(cap, &samples, &truncated);
    ASSERT_NOT_NULL(utter);
    ASSERT_EQ(samples, POKI_VAD_FRAME_SAMPLES);
    ASSERT_EQ(truncated, 1);
    ASSERT_TRUE(memcmp(utter, fixture, POKI_VAD_FRAME_SAMPLES * sizeof(int16_t)) == 0);
    pokiCaptureGetStats(cap, &stats);
    ASSERT_EQ(stats.utterance_samples, POKI_VAD_FRAME_SAMPLES);
    ASSERT_EQ(stats.utterance_truncated, 1);
    ASSERT_EQ(pokiCaptureStop(cap), POKI_OK);
    pokiCaptureFree(cap);
    unlink(path);
    return 0;
}

static int test_utterance_wait_for_speech(void) {
    /* 20 silent frames, 4 speech frames, 4 silent frames: long silence before
     * speech must slide without truncating and must keep the speech frames. */
    enum {
        FRAMES = 28,
        SAMPLES = FRAMES * (int)POKI_VAD_FRAME_SAMPLES,
        CAP_SAMPLES = 12 * (int)POKI_VAD_FRAME_SAMPLES
    };
    int16_t fixture[SAMPLES];
    char path[64];
    pokiCaptureConfig cfg;
    pokiVadConfig vad;
    pokiCapture *cap = NULL;
    pokiCaptureStats stats;
    unsigned events = 0;
    const int16_t *utter = NULL;
    size_t samples = 0;
    size_t i = 0;
    int truncated = 1;
    int saw_speech_sample = 0;

    for (i = 0; i < (size_t)SAMPLES; i++) {
        size_t frame = i / POKI_VAD_FRAME_SAMPLES;
        fixture[i] = (frame >= 20u && frame < 24u) ? 8000 : 0;
    }
    ASSERT_EQ(writeTempFile(path, sizeof(path), fixture, sizeof(fixture)), 0);
    fillVadConfig(&vad);

    pokiCaptureConfigInit(&cfg);
    cfg.backend = "fake";
    cfg.source = path;
    cfg.vad = &vad;
    cfg.utterance_max_samples = (size_t)CAP_SAMPLES;
    cfg.utterance_wait_for_speech = 1;

    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_OK);
    ASSERT_EQ(pokiCaptureStart(cap), POKI_OK);
    ASSERT_EQ(drainUntilEos(cap, &events), 0);
    ASSERT_TRUE((events & POKI_CAPTURE_EVENT_SPEECH_START) != 0);

    utter = pokiCaptureUtterance(cap, &samples, &truncated);
    ASSERT_NOT_NULL(utter);
    ASSERT_EQ(truncated, 0);
    ASSERT_TRUE(samples > 0 && samples <= (size_t)CAP_SAMPLES);
    for (i = 0; i < samples; i++) {
        if (utter[i] == 8000) {
            saw_speech_sample = 1;
            break;
        }
    }
    ASSERT_TRUE(saw_speech_sample);
    pokiCaptureGetStats(cap, &stats);
    ASSERT_EQ(stats.utterance_truncated, 0);
    ASSERT_EQ(stats.utterance_samples, samples);

    ASSERT_EQ(pokiCaptureStop(cap), POKI_OK);
    pokiCaptureFree(cap);
    unlink(path);
    return 0;
}

static int test_overflow_drops_whole_chunks(void) {
    enum { FRAMES = 30, SAMPLES = FRAMES * (int)POKI_VAD_FRAME_SAMPLES };
    int16_t fixture[SAMPLES];
    char path[64];
    pokiCaptureConfig cfg;
    pokiVadConfig vad;
    pokiCapture *cap = NULL;
    pokiCaptureStats stats;
    unsigned events = 0;

    fillCanonicalFixture(fixture);
    ASSERT_EQ(writeTempFile(path, sizeof(path), fixture, sizeof(fixture)), 0);
    fillVadConfig(&vad);

    pokiCaptureConfigInit(&cfg);
    cfg.backend = "fake";
    cfg.source = path;
    cfg.vad = &vad;
    /* One 20 ms callback chunk is 640 bytes, larger than the ring. */
    cfg.ring_cap_bytes = 64;

    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_OK);
    ASSERT_EQ(pokiCaptureStart(cap), POKI_OK);
    ASSERT_EQ(drainUntilEos(cap, &events), 0);
    /* Nothing fits, so every chunk is dropped whole and the stream stays
     * aligned; no VAD frames or events are produced. */
    ASSERT_EQ(events, POKI_CAPTURE_EVENT_EOS);
    pokiCaptureGetStats(cap, &stats);
    ASSERT_EQ(stats.raw_bytes, 0);
    ASSERT_EQ(stats.dropped_bytes, sizeof(fixture));
    ASSERT_EQ(stats.ring_overruns, 0);
    ASSERT_EQ(stats.frames, 0);
    ASSERT_EQ(stats.speech_detected, 0);
    ASSERT_EQ(stats.eos, 1);
    ASSERT_EQ(pokiCaptureStop(cap), POKI_OK);
    pokiCaptureFree(cap);
    unlink(path);
    return 0;
}

static int test_stereo_48k_conversion(void) {
    enum { SRC_FRAMES = 30 * 960, SAMPLES = SRC_FRAMES * 2 };
    int16_t fixture[SAMPLES];
    char path[64];
    pokiAudioFormat req;
    pokiCaptureConfig cfg;
    pokiVadConfig vad;
    pokiCapture *cap = NULL;
    pokiCaptureStats stats;
    const pokiAudioFormat *fmt = NULL;
    unsigned events = 0;

    fillStereo48kFixture(fixture);
    ASSERT_EQ(writeTempFile(path, sizeof(path), fixture, sizeof(fixture)), 0);
    fillVadConfig(&vad);

    pokiAudioFormatCanonical(&req);
    req.sample_rate_hz = 48000;
    req.channels = 2;
    req.sample_format = POKI_AUDIO_FMT_S16LE;

    pokiCaptureConfigInit(&cfg);
    cfg.backend = "fake";
    cfg.source = path;
    cfg.requested_format = &req;
    cfg.vad = &vad;

    ASSERT_EQ(pokiCaptureCreate(&cfg, &cap), POKI_OK);
    fmt = pokiCaptureFormat(cap);
    ASSERT_NOT_NULL(fmt);
    ASSERT_EQ(fmt->sample_rate_hz, 48000);
    ASSERT_EQ(fmt->channels, 2);
    ASSERT_TRUE(!pokiAudioFormatIsCanonical(fmt));

    ASSERT_EQ(pokiCaptureStart(cap), POKI_OK);
    ASSERT_EQ(drainUntilEos(cap, &events), 0);
    ASSERT_TRUE((events & POKI_CAPTURE_EVENT_SPEECH_START) != 0);
    ASSERT_TRUE((events & POKI_CAPTURE_EVENT_SPEECH_END) != 0);
    ASSERT_TRUE((events & POKI_CAPTURE_EVENT_EOS) != 0);
    pokiCaptureGetStats(cap, &stats);
    ASSERT_EQ(stats.raw_bytes, sizeof(fixture));
    ASSERT_EQ(stats.dropped_bytes, 0);
    ASSERT_EQ(stats.frames, 30);
    ASSERT_EQ(stats.speech_frames, 10);
    ASSERT_EQ(stats.speech_starts, 1);
    ASSERT_EQ(stats.speech_ends, 1);
    ASSERT_EQ(stats.speech_detected, 1);
    ASSERT_EQ(stats.speech_active, 0);
    ASSERT_EQ(pokiCaptureStop(cap), POKI_OK);
    pokiCaptureFree(cap);
    unlink(path);
    return 0;
}

int main(void) {
    TEST(test_create_errors);
    TEST(test_canonical_pipeline_and_restart);
    TEST(test_utterance_truncation);
    TEST(test_utterance_wait_for_speech);
    TEST(test_overflow_drops_whole_chunks);
    TEST(test_stereo_48k_conversion);
    TEST_SUMMARY();
}
