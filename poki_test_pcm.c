/* poki_test_pcm.c - Tests for audio format helpers and poki_pcm. */
#include "poki_test.h"
#include "poki_audio.h"
#include "poki_pcm.h"

#include <string.h>

static int test_format_helpers(void) {
    pokiAudioFormat fmt;
    pokiAudioFormat bad;

    ASSERT_EQ((long long)pokiAudioBytesPerSample(POKI_AUDIO_FMT_S16LE), 2);
    ASSERT_EQ((long long)pokiAudioBytesPerSample(POKI_AUDIO_FMT_S32LE), 4);
    ASSERT_EQ((long long)pokiAudioBytesPerSample(POKI_AUDIO_FMT_F32LE), 4);
    ASSERT_EQ((long long)pokiAudioBytesPerSample(99), 0);

    pokiAudioFormatCanonical(&fmt);
    ASSERT_TRUE(pokiAudioFormatValid(&fmt));
    ASSERT_TRUE(pokiAudioFormatIsCanonical(&fmt));
    ASSERT_EQ((long long)pokiAudioFrameBytes(&fmt), 2);

    ASSERT_STR_EQ(pokiAudioFormatName(POKI_AUDIO_FMT_S16LE), "s16le");
    ASSERT_STR_EQ(pokiAudioFormatName(POKI_AUDIO_FMT_S32LE), "s32le");
    ASSERT_STR_EQ(pokiAudioFormatName(POKI_AUDIO_FMT_F32LE), "f32le");
    ASSERT_STR_EQ(pokiAudioFormatName(99), "unknown");

    bad = fmt;
    bad.reserved = 1;
    ASSERT_TRUE(!pokiAudioFormatValid(&bad));
    bad = fmt;
    bad.channels = 0;
    ASSERT_TRUE(!pokiAudioFormatValid(&bad));
    bad = fmt;
    bad.sample_rate_hz = 0;
    ASSERT_TRUE(!pokiAudioFormatValid(&bad));
    bad = fmt;
    bad.channels = (uint16_t)(POKI_AUDIO_MAX_CHANNELS + 1u);
    ASSERT_TRUE(!pokiAudioFormatValid(&bad));
    ASSERT_TRUE(!pokiAudioFormatValid(NULL));
    return 0;
}

static int test_identity_s16_mono(void) {
    static const int16_t input[] = {-32768, -1000, -1, 0, 1, 1000, 32767};
    int16_t out[16];
    pokiAudioFormat fmt;
    pokiPcmConverter conv;
    size_t out_count = 0;

    pokiAudioFormatCanonical(&fmt);
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, POKI_AUDIO_CANONICAL_RATE_HZ), POKI_OK);
    ASSERT_EQ(pokiPcmConvert(&conv, input, sizeof(input) / sizeof(input[0]), out, 16, &out_count),
              POKI_OK);
    ASSERT_EQ((long long)out_count, (long long)(sizeof(input) / sizeof(input[0])));
    ASSERT_EQ(memcmp(input, out, sizeof(input)), 0);
    return 0;
}

static int test_stereo_mix(void) {
    /* Stereo frames: (1000, 3000), (-2000, 2000). */
    static const int16_t input[] = {1000, 3000, -2000, 2000};
    int16_t out[4];
    pokiAudioFormat fmt;
    pokiPcmConverter conv;
    size_t out_count = 0;

    pokiAudioFormatCanonical(&fmt);
    fmt.channels = 2;
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, POKI_AUDIO_CANONICAL_RATE_HZ), POKI_OK);
    ASSERT_EQ(pokiPcmConvert(&conv, input, 2, out, 4, &out_count), POKI_OK);
    ASSERT_EQ((long long)out_count, 2);
    ASSERT_EQ(out[0], 2000);
    ASSERT_EQ(out[1], 0);
    return 0;
}

static int test_s32_and_f32(void) {
    int32_t s32 = 0x40000000; /* 0.5 full scale -> 16384 */
    float f32 = 0.5f;
    int16_t out[2];
    pokiAudioFormat fmt;
    pokiPcmConverter conv;
    size_t out_count = 0;

    pokiAudioFormatCanonical(&fmt);
    fmt.sample_format = POKI_AUDIO_FMT_S32LE;
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, POKI_AUDIO_CANONICAL_RATE_HZ), POKI_OK);
    ASSERT_EQ(pokiPcmConvert(&conv, &s32, 1, out, 2, &out_count), POKI_OK);
    ASSERT_EQ((long long)out_count, 1);
    ASSERT_EQ(out[0], 16384);

    fmt.sample_format = POKI_AUDIO_FMT_F32LE;
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, POKI_AUDIO_CANONICAL_RATE_HZ), POKI_OK);
    ASSERT_EQ(pokiPcmConvert(&conv, &f32, 1, out, 2, &out_count), POKI_OK);
    ASSERT_EQ((long long)out_count, 1);
    ASSERT_EQ(out[0], 16384);
    return 0;
}

static int test_downsample_constant(void) {
    enum { N = 480 };
    int16_t input[N];
    int16_t out[256];
    pokiAudioFormat fmt;
    pokiPcmConverter conv;
    size_t out_count = 0;
    size_t i = 0;

    for (i = 0; i < N; i++)
        input[i] = 1000;
    pokiAudioFormatCanonical(&fmt);
    fmt.sample_rate_hz = 48000;
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, POKI_AUDIO_CANONICAL_RATE_HZ), POKI_OK);
    ASSERT_EQ(pokiPcmConvert(&conv, input, N, out, 256, &out_count), POKI_OK);
    /* 480 frames at 48 kHz = 10 ms = 160 frames at 16 kHz. The streaming
     * converter leaves one boundary sample pending until more input arrives. */
    ASSERT_TRUE(out_count >= 159 && out_count <= 160);
    for (i = 0; i < out_count; i++)
        ASSERT_EQ(out[i], 1000);
    return 0;
}

static int test_upsample_constant(void) {
    enum { N = 80 };
    int16_t input[N];
    int16_t out[352];
    pokiAudioFormat fmt;
    pokiPcmConverter conv;
    size_t out_count = 0;
    size_t i = 0;

    for (i = 0; i < N; i++)
        input[i] = -1000;
    pokiAudioFormatCanonical(&fmt);
    fmt.sample_rate_hz = 8000;
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, POKI_AUDIO_CANONICAL_RATE_HZ), POKI_OK);
    ASSERT_EQ(pokiPcmConvert(&conv, input, N, out, 352, &out_count), POKI_OK);
    ASSERT_TRUE(out_count >= 159 && out_count <= 161);
    for (i = 0; i < out_count; i++)
        ASSERT_EQ(out[i], -1000);
    return 0;
}

static int test_chunked_equals_single(void) {
    enum { N = 500 };
    int16_t input[N * 2];
    int16_t single[1024];
    int16_t chunked[1024];
    pokiAudioFormat fmt;
    pokiPcmConverter conv;
    size_t single_count = 0;
    size_t chunked_count = 0;
    size_t i = 0;
    size_t off = 0;

    for (i = 0; i < N; i++) {
        input[i * 2] = (int16_t)((int)((i * 131u) % 20000u) - 10000);
        input[i * 2 + 1] = (int16_t)((int)((i * 197u) % 20000u) - 10000);
    }
    pokiAudioFormatCanonical(&fmt);
    fmt.sample_rate_hz = 48000;
    fmt.channels = 2;
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, POKI_AUDIO_CANONICAL_RATE_HZ), POKI_OK);
    ASSERT_EQ(pokiPcmConvert(&conv, input, N, single, 1024, &single_count), POKI_OK);

    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, POKI_AUDIO_CANONICAL_RATE_HZ), POKI_OK);
    while (off < N) {
        size_t n = (off + 7u <= N) ? 7u : (N - off);
        size_t got = 0;
        ASSERT_EQ(pokiPcmConvert(&conv, &input[off * 2], n, &chunked[chunked_count],
                                 1024u - chunked_count, &got),
                  POKI_OK);
        chunked_count += got;
        off += n;
    }
    ASSERT_EQ((long long)chunked_count, (long long)single_count);
    ASSERT_EQ(memcmp(single, chunked, single_count * sizeof(int16_t)), 0);
    return 0;
}

static int test_efull_and_retry(void) {
    int16_t input[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    int16_t out[16];
    pokiAudioFormat fmt;
    pokiPcmConverter conv;
    size_t out_count = 99;

    pokiAudioFormatCanonical(&fmt);
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, POKI_AUDIO_CANONICAL_RATE_HZ), POKI_OK);
    ASSERT_EQ(pokiPcmConvert(&conv, input, 8, out, 4, &out_count), POKI_EFULL);
    ASSERT_EQ((long long)out_count, 0);
    ASSERT_EQ(pokiPcmConvert(&conv, input, 8, out, 16, &out_count), POKI_OK);
    ASSERT_EQ((long long)out_count, 8);
    ASSERT_EQ(memcmp(input, out, sizeof(input)), 0);
    return 0;
}

static int test_invalid_args(void) {
    int16_t out[4];
    int16_t in[4] = {0, 0, 0, 0};
    pokiAudioFormat fmt;
    pokiPcmConverter conv;
    size_t out_count = 0;

    pokiAudioFormatCanonical(&fmt);
    ASSERT_EQ(pokiPcmConverterInit(NULL, &fmt, 16000), POKI_EINVAL);
    ASSERT_EQ(pokiPcmConverterInit(&conv, NULL, 16000), POKI_EINVAL);
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, 0), POKI_EINVAL);
    ASSERT_EQ(pokiPcmConvert(NULL, in, 4, out, 4, &out_count), POKI_EINVAL);
    ASSERT_EQ(pokiPcmConverterInit(&conv, &fmt, 16000), POKI_OK);
    ASSERT_EQ(pokiPcmConvert(&conv, in, 4, out, 4, NULL), POKI_EINVAL);
    ASSERT_EQ(pokiPcmConvert(&conv, in, POKI_PCM_MAX_INPUT_FRAMES + 1u, out, 4, &out_count),
              POKI_EINVAL);
    ASSERT_EQ(pokiPcmConvert(&conv, NULL, 4, out, 4, &out_count), POKI_EINVAL);
    ASSERT_EQ(pokiPcmConvert(&conv, in, 4, NULL, 4, &out_count), POKI_EINVAL);
    ASSERT_EQ(pokiPcmConvert(&conv, in, 0, out, 4, &out_count), POKI_OK);
    ASSERT_EQ((long long)out_count, 0);
    ASSERT_EQ(pokiPcmConvert(&conv, in, 4, out, 4, &out_count), POKI_OK);
    pokiPcmConverterReset(&conv);
    ASSERT_EQ((long long)conv.have_prev, 0);
    return 0;
}

int main(void) {
    TEST(test_format_helpers);
    TEST(test_identity_s16_mono);
    TEST(test_stereo_mix);
    TEST(test_s32_and_f32);
    TEST(test_downsample_constant);
    TEST(test_upsample_constant);
    TEST(test_chunked_equals_single);
    TEST(test_efull_and_retry);
    TEST(test_invalid_args);
    TEST_SUMMARY();
}
