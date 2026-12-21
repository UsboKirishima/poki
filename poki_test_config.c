/* poki_test_config.c - Tests for poki_config. */
#include "poki_test.h"
#include "poki_config.h"

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_parse_basic(void) {
    pokiConfig cfg;
    const char *v = NULL;
    int rc = pokiConfigParseString(&cfg,
                                   "# comment\n"
                                   "log_level info\n"
                                   "provider openai model gpt-test\n",
                                   "test.conf");
    ASSERT_EQ(rc, POKI_OK);
    ASSERT_EQ((long long)pokiConfigCount(&cfg), 2);
    rc = pokiConfigGetString(&cfg, "log_level", &v);
    ASSERT_EQ(rc, POKI_OK);
    ASSERT_STR_EQ(v, "info");
    rc = pokiConfigGetString(&cfg, "provider.openai.model", &v);
    ASSERT_EQ(rc, POKI_OK);
    ASSERT_STR_EQ(v, "gpt-test");
    return 0;
}

static int test_parse_int_bool(void) {
    pokiConfig cfg;
    int n = 0;
    int b = 0;
    int rc = pokiConfigParseString(&cfg, "port 8080\nenabled yes\n", "t");
    ASSERT_EQ(rc, POKI_OK);
    rc = pokiConfigGetInt(&cfg, "port", 1, 65535, &n);
    ASSERT_EQ(rc, POKI_OK);
    ASSERT_EQ(n, 8080);
    rc = pokiConfigGetBool(&cfg, "enabled", &b);
    ASSERT_EQ(rc, POKI_OK);
    ASSERT_EQ(b, 1);
    return 0;
}

static int test_parse_errors(void) {
    pokiConfig cfg;
    int rc = pokiConfigParseString(&cfg, "broken\n", "bad.conf");
    ASSERT_EQ(rc, POKI_EPARSE);
    rc = pokiConfigParseString(&cfg, "provider openai model\n", "bad2.conf");
    ASSERT_EQ(rc, POKI_EPARSE);
    return 0;
}

static int test_secret_mode_refused(void) {
    char path[] = "/tmp/opencode/poki_cfg_XXXXXX";
    int fd = mkstemp(path);
    FILE *fp = NULL;
    pokiConfig cfg;
    int rc = POKI_OK;
    ASSERT_TRUE(fd >= 0);
    fp = fdopen(fd, "w");
    ASSERT_NOT_NULL(fp);
    fputs("provider openai api_key secret123\n", fp);
    fclose(fp);
    ASSERT_EQ(chmod(path, 0644), 0);
    /* pokiConfigLoad prints a fix hint to stderr; silence during test. */
    FILE *old = freopen("/dev/null", "w", stderr);
    rc = pokiConfigLoad(&cfg, path);
    if (old) { /* freopen replaced stderr; reopen tty not needed in tests */
    }
    /* restore stderr to /dev/stderr if available */
    (void)freopen("/dev/stderr", "w", stderr);
    ASSERT_EQ(rc, POKI_EPERM);
    ASSERT_EQ(chmod(path, 0600), 0);
    rc = pokiConfigLoad(&cfg, path);
    ASSERT_EQ(rc, POKI_OK);
    unlink(path);
    return 0;
}

int main(void) {
    TEST(test_parse_basic);
    TEST(test_parse_int_bool);
    TEST(test_parse_errors);
    TEST(test_secret_mode_refused);
    TEST_SUMMARY();
}
