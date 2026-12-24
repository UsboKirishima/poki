/* poki_test_stt.c - Unit tests for the native STT engine and model loader. */
#include "poki_test.h"

#include "poki_mem.h"
#include "poki_stt.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Small append-only buffer used to build model files byte by byte. A test
 * model is under 4 KiB, so a fixed buffer keeps the builder trivial. */
typedef struct modelBuf {
    unsigned char data[4096];
    size_t len;
} modelBuf;

/* Append raw bytes to the builder. */
static void putBytes(modelBuf *b, const void *src, size_t len) {
    if (b->len + len > sizeof(b->data)) {
        fprintf(stderr, "model buffer overflow in test\n");
        abort();
    }
    memcpy(b->data + b->len, src, len);
    b->len += len;
}

/* Append a little-endian 16-bit integer. */
static void putU16(modelBuf *b, uint16_t v) {
    unsigned char x[2];
    x[0] = (unsigned char)(v & 0xffu);
    x[1] = (unsigned char)((v >> 8) & 0xffu);
    putBytes(b, x, sizeof(x));
}

/* Append a little-endian 32-bit integer. */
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

/* Start a model file with the standard header. */
static void modelHeader(modelBuf *b, uint32_t features, uint32_t labels, uint32_t layers) {
    memset(b, 0, sizeof(*b));
    putBytes(b, "POKISTT1", 8);
    putU32(b, 1);
    putU32(b, features);
    putU32(b, labels);
    putU32(b, layers);
}

/* Append one layer descriptor. */
static void modelLayer(modelBuf *b, uint32_t in_dim, uint32_t out_dim, uint32_t activation) {
    putU32(b, in_dim);
    putU32(b, out_dim);
    putU32(b, activation);
}

/* Append one length-prefixed label. */
static void modelLabel(modelBuf *b, const char *label) {
    size_t len = strlen(label);
    putU16(b, (uint16_t)len);
    putBytes(b, label, len);
}

/* Append `count` float biases/weights. */
static void modelFloats(modelBuf *b, const float *v, size_t count) {
    size_t i = 0;
    for (i = 0; i < count; i++)
        putF32(b, v[i]);
}

/* Write a builder's bytes to `path`. Returns 0 on success. */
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
    return close(fd) == 0 ? 0 : -1;
}

/* Create a temporary directory and copy its path into `out`. */
static int makeTempDir(char *out, size_t out_size) {
    const char *tmpl = "/tmp/poki_stt_test_XXXXXX";

    if (out_size < strlen(tmpl) + 1u) return -1;
    memcpy(out, tmpl, strlen(tmpl) + 1u);
    return mkdtemp(out) != NULL ? 0 : -1;
}

/* Recursively remove a temporary test directory. */
static void removeTree(const char *path) {
    struct stat st;

    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        struct dirent *ent = NULL;
        if (dir != NULL) {
            while ((ent = readdir(dir)) != NULL) {
                char child[1024];
                if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
                if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name) >=
                    (int)sizeof(child))
                    continue;
                removeTree(child);
            }
            closedir(dir);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

/* Fill `pcm` with a non-silent square-ish test tone. */
static void fillTone(int16_t *pcm, size_t count) {
    size_t i = 0;

    for (i = 0; i < count; i++) {
        int sign = ((i / 8u) % 2u) == 0 ? 1 : -1;
        pcm[i] = (int16_t)(sign * ((int)(i % 97u) * 50 + 4000));
    }
}

/* Build the simplest valid model: 26 -> 2 softmax with fixed logits [1, 0],
 * which yields confidence 73 for "yes" regardless of the input features. */
static void buildSimpleModel(modelBuf *b) {
    float bias[2] = {1.0f, 0.0f};
    float weights[52];
    memset(weights, 0, sizeof(weights));
    modelHeader(b, 26, 2, 1);
    modelLayer(b, 26, 2, 2);
    modelLabel(b, "yes");
    modelLabel(b, "no");
    modelFloats(b, bias, 2);
    modelFloats(b, weights, 52);
}

static int test_api_and_engine_registry(void) {
    pokiSttConfig cfg;
    pokiStt *stt = (pokiStt *)0x1;
    int rc = POKI_OK;

    memset(&cfg, 0x5a, sizeof(cfg));
    cfg.min_confidence = 99;
    pokiSttConfigInit(&cfg);
    ASSERT_EQ(cfg.min_confidence, POKI_STT_MIN_CONFIDENCE_DEFAULT);
    ASSERT_STR_EQ(cfg.language, "auto");
    pokiSttConfigInit(NULL);

    ASSERT_TRUE(pokiSttLanguageValid("auto"));
    ASSERT_TRUE(pokiSttLanguageValid("en"));
    ASSERT_TRUE(pokiSttLanguageValid("it"));
    ASSERT_TRUE(!pokiSttLanguageValid(NULL));
    ASSERT_TRUE(!pokiSttLanguageValid(""));
    ASSERT_TRUE(!pokiSttLanguageValid("a"));
    ASSERT_TRUE(!pokiSttLanguageValid("eng"));
    ASSERT_TRUE(!pokiSttLanguageValid("EN"));
    ASSERT_TRUE(!pokiSttLanguageValid("e1"));

    ASSERT_TRUE(pokiSttEngineAvailable("native"));
    ASSERT_TRUE(pokiSttEngineAvailable("auto"));
#ifdef POKI_WITH_WHISPER
    ASSERT_TRUE(pokiSttEngineAvailable("whisper"));
#else
    ASSERT_TRUE(!pokiSttEngineAvailable("whisper"));
#endif
    ASSERT_TRUE(!pokiSttEngineAvailable(NULL));

    /* Invalid language is rejected before any model file is opened. */
    pokiSttConfigInit(&cfg);
    memcpy(cfg.language, "it-IT", 6);
    ASSERT_EQ(pokiSttCreate("native", "/no/such/model.bin", &cfg, &stt), POKI_EINVAL);
    ASSERT_NULL(stt);
    pokiSttConfigInit(&cfg);
    cfg.language[0] = '\0';
    ASSERT_EQ(pokiSttCreate("native", "/no/such/model.bin", &cfg, &stt), POKI_ENOTFOUND);
    ASSERT_NULL(stt);

    ASSERT_EQ(pokiSttCreate("native", NULL, NULL, &stt), POKI_EINVAL);
    ASSERT_NULL(stt);
    ASSERT_EQ(pokiSttCreate("native", "", NULL, &stt), POKI_EINVAL);
    ASSERT_NULL(stt);
    ASSERT_EQ(pokiSttCreate("native", "/no/such/model.bin", NULL, &stt), POKI_ENOTFOUND);
    ASSERT_NULL(stt);
    ASSERT_EQ(pokiSttCreate("bogus", "/no/such/model.bin", NULL, &stt), POKI_ENOTFOUND);
    ASSERT_EQ(pokiSttCreate(NULL, "/no/such/model.bin", NULL, &stt), POKI_ENOTFOUND);
    ASSERT_EQ(pokiSttCreate("native", "/no/such/model.bin", NULL, NULL), POKI_EINVAL);
    ASSERT_STR_EQ(pokiSttEngineName(NULL), "none");
    pokiSttFree(NULL);

    pokiMemFailAfter(0);
    rc = pokiSttCreate("native", "/no/such/model.bin", NULL, &stt);
    pokiMemFailReset();
    ASSERT_EQ(rc, POKI_ENOMEM);
    ASSERT_NULL(stt);
    return 0;
}

static int test_model_validation(void) {
    char dir[256];
    char path[512];
    char linkpath[512];
    modelBuf b;
    modelBuf good;
    pokiStt *stt = NULL;
    float weights[52];
    float bias[2] = {0.0f, 0.0f};
    int fd = -1;

    ASSERT_EQ(makeTempDir(dir, sizeof(dir)), 0);
    snprintf(path, sizeof(path), "%s/model.bin", dir);
    snprintf(linkpath, sizeof(linkpath), "%s/link.bin", dir);
    memset(weights, 0, sizeof(weights));

    /* Empty file. */
    b.len = 0;
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);
    ASSERT_NULL(stt);

    /* Bad magic. */
    buildSimpleModel(&b);
    b.data[0] = 'X';
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    /* Bad version. */
    buildSimpleModel(&b);
    b.data[8] = 2;
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    /* Feature dimension mismatch. */
    buildSimpleModel(&b);
    b.data[12] = 27;
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    /* Zero layers and zero labels. */
    modelHeader(&b, 26, 2, 0);
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);
    modelHeader(&b, 26, 0, 1);
    modelLayer(&b, 26, 1, 2);
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    /* Unknown activation, non-softmax tail, broken chain, wrong output dim. */
    modelHeader(&b, 26, 2, 1);
    modelLayer(&b, 26, 2, 9);
    modelLabel(&b, "a");
    modelLabel(&b, "b");
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    modelHeader(&b, 26, 2, 1);
    modelLayer(&b, 26, 2, 1);
    modelLabel(&b, "a");
    modelLabel(&b, "b");
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    modelHeader(&b, 26, 2, 2);
    modelLayer(&b, 25, 4, 1);
    modelLayer(&b, 4, 2, 2);
    modelLabel(&b, "a");
    modelLabel(&b, "b");
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    modelHeader(&b, 26, 2, 1);
    modelLayer(&b, 26, 3, 2);
    modelLabel(&b, "a");
    modelLabel(&b, "b");
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    /* Invalid labels: empty, newline, DEL, overlong UTF-8, valid UTF-8 ok. */
    modelHeader(&b, 26, 1, 1);
    modelLayer(&b, 26, 1, 2);
    modelLabel(&b, "");
    modelFloats(&b, bias, 1);
    modelFloats(&b, weights, 26);
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    modelHeader(&b, 26, 1, 1);
    modelLayer(&b, 26, 1, 2);
    putU16(&b, 4);
    putBytes(&b, "a\nb\0", 4);
    modelFloats(&b, bias, 1);
    modelFloats(&b, weights, 26);
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    modelHeader(&b, 26, 1, 1);
    modelLayer(&b, 26, 1, 2);
    putU16(&b, 2);
    putBytes(&b, "\xc0\x80", 2);
    modelFloats(&b, bias, 1);
    modelFloats(&b, weights, 26);
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    modelHeader(&b, 26, 1, 1);
    modelLayer(&b, 26, 1, 2);
    modelLabel(&b, "citt\xc3\xa0");
    modelFloats(&b, bias, 1);
    modelFloats(&b, weights, 26);
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_OK);
    pokiSttFree(stt);
    stt = NULL;

    /* Non-finite weights (NaN and infinity). */
    {
        int which = 0;
        for (which = 0; which < 2; which++) {
            unsigned char *tail = NULL;
            float bad = which == 0 ? NAN : INFINITY;
            uint32_t bits = 0;
            buildSimpleModel(&b);
            tail = b.data + b.len - 52u * 4u;
            memcpy(&bits, &bad, sizeof(bits));
            tail[0] = (unsigned char)(bits & 0xffu);
            tail[1] = (unsigned char)((bits >> 8) & 0xffu);
            tail[2] = (unsigned char)((bits >> 16) & 0xffu);
            tail[3] = (unsigned char)((bits >> 24) & 0xffu);
            ASSERT_EQ(writeFile(path, &b), 0);
            ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);
            ASSERT_NULL(stt);
        }
    }

    /* Truncated file and trailing garbage are rejected. */
    buildSimpleModel(&good);
    b = good;
    b.len -= 1u;
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);
    b = good;
    putU32(&b, 0);
    ASSERT_EQ(writeFile(path, &b), 0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    /* Symlink, directory, and oversized file are rejected. */
    ASSERT_EQ(writeFile(path, &good), 0);
    ASSERT_EQ(symlink(path, linkpath), 0);
    ASSERT_EQ(pokiSttCreate("native", linkpath, NULL, &stt), POKI_EINVAL);
    ASSERT_EQ(pokiSttCreate("native", dir, NULL, &stt), POKI_EPARSE);
    unlink(linkpath);
    fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    ASSERT_TRUE(fd >= 0);
    ASSERT_EQ(ftruncate(fd, 16 * 1024 * 1024 + 1), 0);
    close(fd);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_EPARSE);

    /* Fault injection at open time returns ENOMEM and cleans up. */
    ASSERT_EQ(writeFile(path, &good), 0);
    pokiMemFailAfter(0);
    ASSERT_EQ(pokiSttCreate("native", path, NULL, &stt), POKI_ENOMEM);
    pokiMemFailReset();
    ASSERT_NULL(stt);

    removeTree(dir);
    return 0;
}

static int test_inference_and_thresholds(void) {
    char dir[256];
    char path[512];
    modelBuf b;
    pokiStt *stt = NULL;
    pokiSttConfig cfg;
    int16_t pcm[1600];
    char text[64];
    int conf = -1;
    int rc = POKI_OK;

    ASSERT_EQ(makeTempDir(dir, sizeof(dir)), 0);
    snprintf(path, sizeof(path), "%s/simple.bin", dir);
    buildSimpleModel(&b);
    ASSERT_EQ(writeFile(path, &b), 0);
    fillTone(pcm, sizeof(pcm) / sizeof(pcm[0]));

    pokiSttConfigInit(&cfg);
    ASSERT_EQ(pokiSttCreate("native", path, &cfg, &stt), POKI_OK);
    ASSERT_NOT_NULL(stt);
    ASSERT_STR_EQ(pokiSttEngineName(stt), "native");

    rc = pokiSttTranscribe(stt, pcm, sizeof(pcm) / sizeof(pcm[0]), text, sizeof(text), &conf);
    ASSERT_EQ(rc, POKI_OK);
    ASSERT_STR_EQ(text, "yes");
    ASSERT_EQ(conf, 73);

    /* Threshold is inclusive at the boundary; below it emits empty text but
     * still reports the raw confidence. */
    pokiSttFree(stt);
    stt = NULL;
    cfg.min_confidence = 73;
    ASSERT_EQ(pokiSttCreate("auto", path, &cfg, &stt), POKI_OK);
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 800, text, sizeof(text), &conf), POKI_OK);
    ASSERT_STR_EQ(text, "yes");
    ASSERT_EQ(conf, 73);
    pokiSttFree(stt);
    stt = NULL;

    cfg.min_confidence = 74;
    ASSERT_EQ(pokiSttCreate("native", path, &cfg, &stt), POKI_OK);
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 800, text, sizeof(text), &conf), POKI_OK);
    ASSERT_STR_EQ(text, "");
    ASSERT_EQ(conf, 73);

    /* Confidence is clamped for out-of-range thresholds. */
    pokiSttFree(stt);
    cfg.min_confidence = 200;
    ASSERT_EQ(pokiSttCreate("native", path, &cfg, &stt), POKI_OK);
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 800, text, sizeof(text), &conf), POKI_OK);
    ASSERT_STR_EQ(text, "");
    pokiSttFree(stt);
    cfg.min_confidence = -10;
    ASSERT_EQ(pokiSttCreate("native", path, &cfg, &stt), POKI_OK);
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 800, text, sizeof(text), &conf), POKI_OK);
    ASSERT_STR_EQ(text, "yes");

    /* Insufficient output buffer fails closed. */
    text[0] = 'x';
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 800, text, 3, &conf), POKI_EFULL);
    ASSERT_STR_EQ(text, "");
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 800, text, 4, NULL), POKI_OK);
    ASSERT_STR_EQ(text, "yes");

    /* Digital silence yields empty text and confidence 0. */
    memset(pcm, 0, sizeof(pcm));
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 800, text, sizeof(text), &conf), POKI_OK);
    ASSERT_STR_EQ(text, "");
    ASSERT_EQ(conf, 0);

    /* Argument validation. */
    fillTone(pcm, sizeof(pcm) / sizeof(pcm[0]));
    ASSERT_EQ(pokiSttTranscribe(NULL, pcm, 800, text, sizeof(text), &conf), POKI_EINVAL);
    ASSERT_EQ(pokiSttTranscribe(stt, NULL, 800, text, sizeof(text), &conf), POKI_EINVAL);
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 0, text, sizeof(text), &conf), POKI_EINVAL);
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, POKI_STT_MAX_SAMPLES + 1u, text, sizeof(text), &conf),
              POKI_EINVAL);
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 800, NULL, sizeof(text), &conf), POKI_EINVAL);
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, 800, text, 0, &conf), POKI_EINVAL);

    pokiSttFree(stt);
    removeTree(dir);
    return 0;
}

static int test_multilayer_relu_and_unicode(void) {
    char dir[256];
    char path[512];
    modelBuf b;
    pokiStt *stt = NULL;
    pokiSttConfig cfg;
    int16_t pcm[1000];
    char text[64];
    int conf = -1;
    float hidden_bias[4] = {-1.0f, -1.0f, 5.0f, -1.0f};
    float hidden_weights[4 * 26];
    float out_bias[3] = {0.0f, 0.0f, 0.0f};
    float out_weights[3 * 4];
    int i = 0;

    ASSERT_EQ(makeTempDir(dir, sizeof(dir)), 0);
    snprintf(path, sizeof(path), "%s/mlp.bin", dir);
    memset(hidden_weights, 0, sizeof(hidden_weights));
    memset(out_weights, 0, sizeof(out_weights));
    out_weights[0 * 4 + 2] = 1.0f; /* alpha logit = 5 */
    out_weights[1 * 4 + 2] = 0.2f; /* beta logit = 1 */
    /* gamma logit = 0 */

    modelHeader(&b, 26, 3, 2);
    modelLayer(&b, 26, 4, 1);
    modelLayer(&b, 4, 3, 2);
    modelLabel(&b, "alpha");
    modelLabel(&b, "beta");
    modelLabel(&b, "gamma");
    modelFloats(&b, hidden_bias, 4);
    modelFloats(&b, hidden_weights, 4 * 26);
    modelFloats(&b, out_bias, 3);
    modelFloats(&b, out_weights, 3 * 4);
    ASSERT_EQ(writeFile(path, &b), 0);

    pokiSttConfigInit(&cfg);
    cfg.min_confidence = 90;
    ASSERT_EQ(pokiSttCreate("native", path, &cfg, &stt), POKI_OK);
    fillTone(pcm, sizeof(pcm) / sizeof(pcm[0]));
    ASSERT_EQ(pokiSttTranscribe(stt, pcm, sizeof(pcm) / sizeof(pcm[0]), text, sizeof(text), &conf),
              POKI_OK);
    ASSERT_STR_EQ(text, "alpha");
    ASSERT_TRUE(conf >= 95 && conf <= 99);

    /* Same input gives identical output; silence still overrides to empty. */
    for (i = 0; i < 2; i++) {
        char again[64];
        int conf2 = 0;
        ASSERT_EQ(pokiSttTranscribe(stt, pcm, 1000, again, sizeof(again), &conf2), POKI_OK);
        ASSERT_STR_EQ(again, "alpha");
        ASSERT_TRUE(conf2 >= 95 && conf2 <= 99);
    }
    pokiSttFree(stt);

    /* Unicode labels round-trip as valid UTF-8. */
    {
        float one_bias[1] = {0.0f};
        float one_weights[26];
        memset(one_weights, 0, sizeof(one_weights));
        modelHeader(&b, 26, 1, 1);
        modelLayer(&b, 26, 1, 2);
        modelLabel(&b, "citt\xc3\xa0");
        modelFloats(&b, one_bias, 1);
        modelFloats(&b, one_weights, 26);
        ASSERT_EQ(writeFile(path, &b), 0);
        cfg.min_confidence = 0;
        ASSERT_EQ(pokiSttCreate("native", path, &cfg, &stt), POKI_OK);
        ASSERT_EQ(pokiSttTranscribe(stt, pcm, 1000, text, sizeof(text), &conf), POKI_OK);
        ASSERT_STR_EQ(text, "citt\xc3\xa0");
        ASSERT_EQ(conf, 100);
        pokiSttFree(stt);
    }

    removeTree(dir);
    return 0;
}

int main(void) {
    TEST(test_api_and_engine_registry);
    TEST(test_model_validation);
    TEST(test_inference_and_thresholds);
    TEST(test_multilayer_relu_and_unicode);
    TEST_SUMMARY();
}
