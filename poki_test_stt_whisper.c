/* poki_test_stt_whisper.c - Unit tests for the optional Whisper engine.
 *
 * Hermetic tests cover the model-file boundary, argument/configuration
 * validation, and cleanup. Real transcription requires a downloaded GGML
 * model and is exercised separately with scripts/fetch-stt-model.sh.
 */
#include "poki_test.h"

#include "poki_mem.h"
#include "poki_stt.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define POKI_TEST_MODEL_MAX (1024u * 1024u * 1024u)

/* Create a temporary directory and copy its path into `out`. */
static int makeTempDir(char *out, size_t out_size) {
    const char *tmpl = "/tmp/poki_stt_whisper_test_XXXXXX";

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

/* Write a small binary fixture at `path`. */
static int writeBytes(const char *path, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    size_t off = 0;

    if (fd < 0) return -1;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    return close(fd) == 0 ? 0 : -1;
}

static int test_registration_and_open_errors(void) {
    char dir[256];
    char path[512];
    char linkpath[512];
    pokiSttConfig cfg;
    pokiStt *stt = (pokiStt *)0x1;
    unsigned char bad[32];
    int fd = -1;
    int rc = POKI_OK;

    ASSERT_TRUE(pokiSttEngineAvailable("whisper"));
    ASSERT_TRUE(pokiSttEngineAvailable("auto"));
    ASSERT_TRUE(pokiSttEngineAvailable("native"));

    ASSERT_EQ(pokiSttCreate("whisper", NULL, NULL, &stt), POKI_EINVAL);
    ASSERT_NULL(stt);
    ASSERT_EQ(pokiSttCreate("whisper", "", NULL, &stt), POKI_EINVAL);
    ASSERT_NULL(stt);
    ASSERT_EQ(pokiSttCreate("whisper", "/no/such/whisper.bin", NULL, &stt), POKI_ENOTFOUND);
    ASSERT_NULL(stt);
    ASSERT_EQ(pokiSttCreate("whisper", "/no/such/whisper.bin", NULL, NULL), POKI_EINVAL);

    pokiSttConfigInit(&cfg);
    memcpy(cfg.language, "it-IT", 6);
    ASSERT_EQ(pokiSttCreate("whisper", "/no/such/whisper.bin", &cfg, &stt), POKI_EINVAL);
    ASSERT_NULL(stt);

    ASSERT_EQ(makeTempDir(dir, sizeof(dir)), 0);
    snprintf(path, sizeof(path), "%s/model.bin", dir);
    snprintf(linkpath, sizeof(linkpath), "%s/link.bin", dir);

    /* Empty and tiny files fail the size/magic boundary. */
    ASSERT_EQ(writeBytes(path, bad, 0), 0);
    ASSERT_EQ(pokiSttCreate("whisper", path, NULL, &stt), POKI_EPARSE);
    ASSERT_NULL(stt);
    memset(bad, 0, sizeof(bad));
    ASSERT_EQ(writeBytes(path, bad, sizeof(bad)), 0);
    ASSERT_EQ(pokiSttCreate("whisper", path, NULL, &stt), POKI_EPARSE);
    ASSERT_NULL(stt);

    /* Correct GGML magic but malformed body: whisper must fail closed. */
    memcpy(bad, "lmgg", 4);
    ASSERT_EQ(writeBytes(path, bad, sizeof(bad)), 0);
    ASSERT_EQ(pokiSttCreate("whisper", path, NULL, &stt), POKI_EPARSE);
    ASSERT_NULL(stt);

    /* Symlink, directory, and oversized files are rejected. */
    ASSERT_EQ(writeBytes(path, bad, sizeof(bad)), 0);
    ASSERT_EQ(symlink(path, linkpath), 0);
    ASSERT_EQ(pokiSttCreate("whisper", linkpath, NULL, &stt), POKI_EINVAL);
    ASSERT_NULL(stt);
    ASSERT_EQ(pokiSttCreate("whisper", dir, NULL, &stt), POKI_EPARSE);
    ASSERT_NULL(stt);
    unlink(linkpath);
    fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    ASSERT_TRUE(fd >= 0);
    ASSERT_EQ(ftruncate(fd, (off_t)POKI_TEST_MODEL_MAX + 1), 0);
    ASSERT_EQ(close(fd), 0);
    ASSERT_EQ(pokiSttCreate("whisper", path, NULL, &stt), POKI_EPARSE);
    ASSERT_NULL(stt);

    /* Allocation failure after partial setup returns ENOMEM and cleans up. */
    ASSERT_EQ(writeBytes(path, bad, sizeof(bad)), 0);
    pokiMemFailAfter(0);
    rc = pokiSttCreate("whisper", path, NULL, &stt);
    pokiMemFailReset();
    ASSERT_EQ(rc, POKI_ENOMEM);
    ASSERT_NULL(stt);

    pokiSttConfigInit(&cfg);
    pokiMemFailAfter(1);
    rc = pokiSttCreate("whisper", "/no/such/whisper.bin", &cfg, &stt);
    pokiMemFailReset();
    ASSERT_EQ(rc, POKI_ENOMEM);
    ASSERT_NULL(stt);

    /* Failure while allocating the scratch sample buffer cleans up too. */
    ASSERT_EQ(writeBytes(path, bad, sizeof(bad)), 0);
    pokiMemFailAfter(2);
    rc = pokiSttCreate("whisper", path, NULL, &stt);
    pokiMemFailReset();
    ASSERT_EQ(rc, POKI_ENOMEM);
    ASSERT_NULL(stt);

    removeTree(dir);
    return 0;
}

int main(void) {
    TEST(test_registration_and_open_errors);
    TEST_SUMMARY();
}
