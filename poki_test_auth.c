/* poki_test_auth.c - Unit tests for the credential store. */
#include "poki_test.h"

#include "poki_auth.h"
#include "poki_mem.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Create a private temporary directory and copy its path into `out`. */
static int makeTempDir(char *out, size_t out_size) {
    const char *base = "/tmp/poki_auth_test_XXXXXX";

    if (out_size < strlen(base) + 1u) return -1;
    memcpy(out, base, strlen(base) + 1u);
    if (mkdtemp(out) == NULL) return -1;
    return 0;
}

/* Recursively remove a temporary directory tree used by these tests. Uses
 * dirent/stat directly so the test never shells out to `rm`. */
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

/* Write raw bytes to `path` with the requested mode bits. */
static int writeRaw(const char *path, const char *data, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    size_t off = 0;

    if (fd < 0) return -1;
    if (fchmod(fd, mode) != 0) {
        close(fd);
        return -1;
    }
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    if (close(fd) != 0) return -1;
    return 0;
}

/* Write a NUL-terminated text file with explicit mode bits. */
static int writeText(const char *path, const char *text, mode_t mode) {
    return writeRaw(path, text, strlen(text), mode);
}

static int test_validate_secret(void) {
    char long_ok[POKI_AUTH_SECRET_MAX];
    char too_long[POKI_AUTH_SECRET_MAX + 8];

    ASSERT_TRUE(pokiAuthValidateSecret("a"));
    ASSERT_TRUE(pokiAuthValidateSecret("sk-test_ABC.123-xyz"));
    ASSERT_TRUE(!pokiAuthValidateSecret(NULL));
    ASSERT_TRUE(!pokiAuthValidateSecret(""));
    ASSERT_TRUE(!pokiAuthValidateSecret("has space"));
    ASSERT_TRUE(!pokiAuthValidateSecret("line\nbreak"));
    ASSERT_TRUE(!pokiAuthValidateSecret("tab\tkey"));
    ASSERT_TRUE(!pokiAuthValidateSecret("non-ascii-\xc3\xa9"));
    memset(long_ok, 'x', sizeof(long_ok) - 1u);
    long_ok[sizeof(long_ok) - 1u] = '\0';
    ASSERT_TRUE(pokiAuthValidateSecret(long_ok));
    memset(too_long, 'x', sizeof(too_long) - 1u);
    too_long[sizeof(too_long) - 1u] = '\0';
    ASSERT_TRUE(!pokiAuthValidateSecret(too_long));
    return 0;
}

static int test_default_path(void) {
    char buf[256];

    ASSERT_TRUE(setenv("XDG_CONFIG_HOME", "/x", 1) == 0);
    ASSERT_STR_EQ(pokiAuthDefaultPath(buf, sizeof(buf)), "/x/poki/credentials");
    ASSERT_TRUE(unsetenv("XDG_CONFIG_HOME") == 0);
    ASSERT_TRUE(setenv("HOME", "/h", 1) == 0);
    ASSERT_STR_EQ(pokiAuthDefaultPath(buf, sizeof(buf)), "/h/.config/poki/credentials");
    ASSERT_TRUE(unsetenv("HOME") == 0);
    ASSERT_STR_EQ(pokiAuthDefaultPath(buf, sizeof(buf)), ".config/poki/credentials");
    ASSERT_NULL(pokiAuthDefaultPath(NULL, sizeof(buf)));
    ASSERT_NULL(pokiAuthDefaultPath(buf, 0));
    ASSERT_NULL(pokiAuthDefaultPath(buf, 4));
    ASSERT_STR_EQ(buf, "");
    return 0;
}

static int test_set_get_remove(void) {
    pokiAuthStore *store = pokiAuthCreate();
    const char *secret = NULL;
    char masked[64];
    size_t i = 0;
    char name[32];

    ASSERT_NOT_NULL(store);
    ASSERT_EQ(pokiAuthCount(store), 0);
    ASSERT_EQ(pokiAuthGet(store, "openai", &secret), POKI_ENOTFOUND);
    ASSERT_NULL(secret);
    ASSERT_EQ(pokiAuthSet(store, "openai", "sk-first"), POKI_OK);
    ASSERT_EQ(pokiAuthCount(store), 1);
    ASSERT_EQ(pokiAuthGet(store, "openai", &secret), POKI_OK);
    ASSERT_STR_EQ(secret, "sk-first");
    ASSERT_EQ(pokiAuthGetMasked(store, "openai", masked, sizeof(masked)), POKI_OK);
    ASSERT_STR_EQ(masked, "****");
    ASSERT_EQ(pokiAuthSet(store, "openai", "sk-replaced-long-tail-9876"), POKI_OK);
    ASSERT_EQ(pokiAuthCount(store), 1);
    ASSERT_EQ(pokiAuthGetMasked(store, "openai", masked, sizeof(masked)), POKI_OK);
    ASSERT_STR_EQ(masked, "****9876");
    ASSERT_STR_EQ(pokiAuthProviderAt(store, 0), "openai");
    ASSERT_EQ(pokiAuthSet(store, "anthropic", "sk-ant-123"), POKI_OK);
    ASSERT_EQ(pokiAuthCount(store), 2);
    ASSERT_EQ(pokiAuthRemove(store, "openai"), POKI_OK);
    ASSERT_EQ(pokiAuthCount(store), 1);
    ASSERT_STR_EQ(pokiAuthProviderAt(store, 0), "anthropic");
    ASSERT_EQ(pokiAuthGet(store, "openai", &secret), POKI_ENOTFOUND);
    ASSERT_EQ(pokiAuthRemove(store, "openai"), POKI_ENOTFOUND);

    /* Invalid names, secrets, and full table are rejected. */
    ASSERT_EQ(pokiAuthSet(store, "OpenAI", "sk-x"), POKI_EINVAL);
    ASSERT_EQ(pokiAuthSet(store, "bad name", "sk-x"), POKI_EINVAL);
    ASSERT_EQ(pokiAuthSet(store, "openai", "bad secret"), POKI_EINVAL);
    ASSERT_EQ(pokiAuthSet(store, "", "sk-x"), POKI_EINVAL);
    ASSERT_EQ(pokiAuthGetMasked(store, "openai", masked, 3), POKI_ENOTFOUND);
    for (i = 0; i < POKI_AUTH_MAX_PROVIDERS - 1u; i++) {
        snprintf(name, sizeof(name), "prov%zu", i);
        ASSERT_EQ(pokiAuthSet(store, name, "sk-value"), POKI_OK);
    }
    ASSERT_EQ(pokiAuthSet(store, "overflow", "sk-value"), POKI_EFULL);
    ASSERT_NULL(pokiAuthProviderAt(store, 99));
    pokiAuthFree(store);
    pokiAuthFree(NULL);
    return 0;
}

static int test_save_load_permissions(void) {
    char dir[256];
    char confdir[512];
    char path[1024];
    char default_buf[1024];
    char masked[64];
    const char *secret = NULL;
    pokiAuthStore *store = NULL;
    pokiAuthStore *loaded = NULL;
    struct stat st;
    char raw[1024];
    int fd = -1;
    ssize_t n = 0;

    ASSERT_EQ(makeTempDir(dir, sizeof(dir)), 0);
    snprintf(confdir, sizeof(confdir), "%s/newcfg", dir);
    snprintf(path, sizeof(path), "%s/poki/credentials", confdir);
    ASSERT_TRUE(setenv("XDG_CONFIG_HOME", confdir, 1) == 0);
    ASSERT_STR_EQ(pokiAuthDefaultPath(default_buf, sizeof(default_buf)), path);

    store = pokiAuthCreate();
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(pokiAuthSet(store, "openai", "sk-openai-secret-1234"), POKI_OK);
    ASSERT_EQ(pokiAuthSet(store, "anthropic", "sk-ant-secret-5678"), POKI_OK);
    ASSERT_EQ(pokiAuthSave(store, path), POKI_OK);
    ASSERT_EQ(stat(path, &st), 0);
    ASSERT_TRUE(S_ISREG(st.st_mode));
    ASSERT_EQ(st.st_mode & 0777, 0600);
    ASSERT_EQ(stat(confdir, &st), 0);
    ASSERT_EQ(st.st_mode & 0777, 0700);
    {
        char pdir[1024];
        snprintf(pdir, sizeof(pdir), "%s/poki", confdir);
        ASSERT_EQ(stat(pdir, &st), 0);
        ASSERT_EQ(st.st_mode & 0777, 0700);
    }

    loaded = pokiAuthCreate();
    ASSERT_NOT_NULL(loaded);
    ASSERT_EQ(pokiAuthLoad(loaded, path), POKI_OK);
    ASSERT_EQ(pokiAuthCount(loaded), 2);
    ASSERT_EQ(pokiAuthGet(loaded, "openai", &secret), POKI_OK);
    ASSERT_STR_EQ(secret, "sk-openai-secret-1234");
    ASSERT_EQ(pokiAuthGet(loaded, "anthropic", &secret), POKI_OK);
    ASSERT_STR_EQ(secret, "sk-ant-secret-5678");
    ASSERT_EQ(pokiAuthGetMasked(loaded, "anthropic", masked, sizeof(masked)), POKI_OK);
    ASSERT_STR_EQ(masked, "****5678");

    /* Atomic overwrite: remove one provider, add another, save, reload. */
    ASSERT_EQ(pokiAuthRemove(loaded, "openai"), POKI_OK);
    ASSERT_EQ(pokiAuthSet(loaded, "gemini", "gem-secret"), POKI_OK);
    ASSERT_EQ(pokiAuthSave(loaded, path), POKI_OK);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_OK);
    ASSERT_EQ(pokiAuthCount(store), 2);
    ASSERT_EQ(pokiAuthGet(store, "openai", &secret), POKI_ENOTFOUND);
    ASSERT_EQ(pokiAuthGet(store, "gemini", &secret), POKI_OK);
    ASSERT_STR_EQ(secret, "gem-secret");

    /* File content is plain documented key lines; temp files are gone. */
    fd = open(path, O_RDONLY | O_CLOEXEC);
    ASSERT_TRUE(fd >= 0);
    n = read(fd, raw, sizeof(raw) - 1u);
    close(fd);
    ASSERT_TRUE(n > 0);
    raw[n] = '\0';
    ASSERT_TRUE(strstr(raw, "provider gemini api_key gem-secret\n") != NULL);
    ASSERT_TRUE(strstr(raw, ".tmp.") == NULL);
    /* Empty store round-trips to an empty file. */
    pokiAuthFree(store);
    store = pokiAuthCreate();
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(pokiAuthSave(store, path), POKI_OK);
    ASSERT_EQ(pokiAuthLoad(loaded, path), POKI_OK);
    ASSERT_EQ(pokiAuthCount(loaded), 0);

    /* OOM during create returns NULL; save to invalid args fails. */
    pokiMemFailAfter(0);
    ASSERT_NULL(pokiAuthCreate());
    pokiMemFailReset();
    ASSERT_EQ(pokiAuthSave(NULL, path), POKI_EINVAL);
    ASSERT_EQ(pokiAuthSave(store, NULL), POKI_EINVAL);

    pokiAuthFree(store);
    pokiAuthFree(loaded);
    ASSERT_TRUE(unsetenv("XDG_CONFIG_HOME") == 0);
    removeTree(dir);
    return 0;
}

static int test_load_rejections(void) {
    char dir[256];
    char path[512];
    char linkpath[512];
    char big[70000];
    pokiAuthStore *store = NULL;
    const char *secret = NULL;
    struct stat st;

    ASSERT_EQ(makeTempDir(dir, sizeof(dir)), 0);
    snprintf(path, sizeof(path), "%s/credentials", dir);
    snprintf(linkpath, sizeof(linkpath), "%s/link", dir);
    store = pokiAuthCreate();
    ASSERT_NOT_NULL(store);

    ASSERT_EQ(pokiAuthLoad(store, path), POKI_ENOTFOUND);
    ASSERT_EQ(pokiAuthCount(store), 0);

    /* Loose permissions are rejected. */
    ASSERT_EQ(writeText(path, "provider openai api_key sk-ok\n", 0644), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_EPERM);
    ASSERT_EQ(pokiAuthCount(store), 0);
    ASSERT_EQ(writeText(path, "provider openai api_key sk-ok\n", 0600), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_OK);
    ASSERT_EQ(pokiAuthCount(store), 1);

    /* A failed load clears previously loaded entries. */
    ASSERT_EQ(writeText(path, "provider openai\n", 0600), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_EPARSE);
    ASSERT_EQ(pokiAuthCount(store), 0);

    /* Symlink is refused. */
    ASSERT_EQ(symlink(path, linkpath), 0);
    ASSERT_EQ(pokiAuthLoad(store, linkpath), POKI_EINVAL);
    unlink(linkpath);

    /* Various malformed lines. */
    ASSERT_EQ(writeText(path, "provider Openai api_key sk-ok\n", 0600), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_EPARSE);
    ASSERT_EQ(writeText(path, "provider openai api_key sk bad\n", 0600), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_EPARSE);
    ASSERT_EQ(writeText(path, "provider openai token sk-ok\n", 0600), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_EPARSE);
    ASSERT_EQ(writeText(path, "provider openai api_key sk-a\nprovider openai api_key sk-b\n", 0600),
              0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_EPARSE);
    ASSERT_EQ(writeRaw(path, "provider openai api_key sk-ok\0trailing\n", 39, 0600), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_EPARSE);
    ASSERT_EQ(writeText(path, "provider openai api_key sk-too-many tokens\n", 0600), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_EPARSE);

    /* Comments and blank lines are fine. */
    ASSERT_EQ(writeText(path, "\n# comment\nprovider xai api_key xai-secret\n\n", 0600), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_OK);
    ASSERT_EQ(pokiAuthCount(store), 1);
    ASSERT_EQ(pokiAuthGet(store, "xai", &secret), POKI_OK);
    ASSERT_STR_EQ(secret, "xai-secret");

    /* Oversized file fails closed. */
    memset(big, '#', sizeof(big));
    ASSERT_EQ(writeRaw(path, big, sizeof(big), 0600), 0);
    ASSERT_EQ(pokiAuthLoad(store, path), POKI_EFULL);
    ASSERT_EQ(pokiAuthCount(store), 0);

    /* Directory is not a regular file. */
    ASSERT_EQ(stat(dir, &st), 0);
    ASSERT_EQ(pokiAuthLoad(store, dir), POKI_EINVAL);

    /* Clear out the big file before cleanup. */
    ASSERT_EQ(writeRaw(path, "", 0, 0600), 0);
    pokiAuthFree(store);
    removeTree(dir);
    return 0;
}

int main(void) {
    TEST(test_validate_secret);
    TEST(test_default_path);
    TEST(test_set_get_remove);
    TEST(test_save_load_permissions);
    TEST(test_load_rejections);
    TEST_SUMMARY();
}
