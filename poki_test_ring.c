/* poki_test_ring.c - Tests for poki_ring. */
#include "poki_test.h"
#include "poki_ring.h"

#include <pthread.h>
#include <string.h>
#include <stdint.h>

static int test_create_free(void) {
    pokiRing *r = pokiRingCreate(64);
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(pokiRingCap(r) >= 64);
    ASSERT_EQ((long long)pokiRingUsed(r), 0);
    pokiRingFree(r);
    pokiRingFree(NULL);
    return 0;
}

static int test_push_pop_basic(void) {
    pokiRing *r = pokiRingCreate(16);
    char in[] = "hello";
    char out[16];
    size_t n = 0;
    memset(out, 0, sizeof(out));
    ASSERT_NOT_NULL(r);
    n = pokiRingPush(r, in, 5);
    ASSERT_EQ((long long)n, 5);
    ASSERT_EQ((long long)pokiRingUsed(r), 5);
    n = pokiRingPop(r, out, sizeof(out));
    ASSERT_EQ((long long)n, 5);
    ASSERT_EQ(memcmp(out, "hello", 5), 0);
    ASSERT_EQ((long long)pokiRingUsed(r), 0);
    pokiRingFree(r);
    return 0;
}

static int test_wrap_around(void) {
    pokiRing *r = pokiRingCreate(8);
    char in1[6] = "123456";
    char in2[4] = "abcd";
    char out[8];
    size_t n = 0;
    ASSERT_NOT_NULL(r);
    ASSERT_EQ((long long)pokiRingPush(r, in1, 6), 6);
    memset(out, 0, sizeof(out));
    ASSERT_EQ((long long)pokiRingPop(r, out, 4), 4);
    ASSERT_EQ(memcmp(out, "1234", 4), 0);
    ASSERT_EQ((long long)pokiRingPush(r, in2, 4), 4); /* wraps */
    memset(out, 0, sizeof(out));
    ASSERT_EQ((long long)pokiRingPop(r, out, 6), 6);
    ASSERT_EQ(memcmp(out, "56abcd", 6), 0);
    pokiRingFree(r);
    return 0;
}

static int test_full_overrun(void) {
    pokiRing *r = pokiRingCreate(4);
    char in[8];
    memcpy(in, "abcdefgh", 8);
    size_t n = 0;
    ASSERT_NOT_NULL(r);
    n = pokiRingPush(r, in, 8);
    ASSERT_EQ((long long)n, 4);
    ASSERT_EQ((long long)pokiRingOverruns(r), 4);
    pokiRingFree(r);
    return 0;
}

struct ringCtx {
    pokiRing *r;
    size_t count;
};

static void *producerFn(void *arg) {
    struct ringCtx *ctx = (struct ringCtx *)arg;
    size_t i = 0;
    while (i < ctx->count) {
        unsigned char b = (unsigned char)(i & 0xff);
        size_t n = pokiRingPush(ctx->r, &b, 1);
        if (n == 1) i++;
    }
    return NULL;
}

static void *consumerFn(void *arg) {
    struct ringCtx *ctx = (struct ringCtx *)arg;
    size_t i = 0;
    unsigned char prev = 0;
    int have_prev = 0;
    while (i < ctx->count) {
        unsigned char b = 0;
        size_t n = pokiRingPop(ctx->r, &b, 1);
        if (n == 1) {
            unsigned char expected = (unsigned char)(i & 0xff);
            if (b != expected) return (void *)1;
            prev = b;
            have_prev = 1;
            (void)prev;
            (void)have_prev;
            i++;
        }
    }
    return NULL;
}

static int test_threaded_spsc(void) {
    pthread_t prod;
    pthread_t cons;
    struct ringCtx ctx;
    void *res = NULL;
    pokiRing *r = pokiRingCreate(1024);
    ASSERT_NOT_NULL(r);
    ctx.r = r;
    ctx.count = 200000;
    ASSERT_EQ(pthread_create(&prod, NULL, producerFn, &ctx), 0);
    ASSERT_EQ(pthread_create(&cons, NULL, consumerFn, &ctx), 0);
    ASSERT_EQ(pthread_join(prod, NULL), 0);
    ASSERT_EQ(pthread_join(cons, &res), 0);
    ASSERT_NULL(res);
    ASSERT_EQ((long long)pokiRingUsed(r), 0);
    pokiRingFree(r);
    return 0;
}

int main(void) {
    TEST(test_create_free);
    TEST(test_push_pop_basic);
    TEST(test_wrap_around);
    TEST(test_full_overrun);
    TEST(test_threaded_spsc);
    TEST_SUMMARY();
}
