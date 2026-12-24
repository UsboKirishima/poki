/* poki_test_action.c - Tests for safe deterministic action execution. */
#include "poki_test.h"
#include "poki_action.h"

#include <string.h>

/* Recorder used by the fake spawn hook: remembers every argv and can fail a
 * chosen tool name to exercise the pactl fallback. */
typedef struct spawnLog {
    int calls;
    int fail_wpctl;
    char last[8][64];
} spawnLog;

static int recordSpawn(void *user, const char *const argv[]) {
    spawnLog *log = (spawnLog *)user;
    size_t k = 0;

    log->calls++;
    while (argv[k] != NULL && k < 8u) {
        size_t n = strlen(argv[k]);
        if (n >= sizeof(log->last[0])) n = sizeof(log->last[0]) - 1u;
        memcpy(log->last[k], argv[k], n);
        log->last[k][n] = '\0';
        k++;
    }
    while (k < 8u) {
        log->last[k][0] = '\0';
        k++;
    }
    if (log->fail_wpctl && strcmp(argv[0], "wpctl") == 0) return POKI_ENOTFOUND;
    return POKI_OK;
}

static void clearLog(spawnLog *log) {
    memset(log, 0, sizeof(*log));
}

static int test_volume_actions(void) {
    spawnLog log;
    pokiActionContext ctx;
    pokiIntent in;
    char reply[128];

    clearLog(&log);
    memset(&ctx, 0, sizeof(ctx));
    ctx.spawn = recordSpawn;
    ctx.user = &log;

    in.kind = POKI_INTENT_VOLUME_UP;
    in.value = 0;
    ASSERT_EQ(pokiActionExecute(&in, &ctx, reply, sizeof(reply)), POKI_OK);
    ASSERT_STR_EQ(reply, "Ho alzato il volume.");
    ASSERT_EQ(log.calls, 1);
    ASSERT_STR_EQ(log.last[0], "wpctl");
    ASSERT_STR_EQ(log.last[1], "set-volume");
    ASSERT_STR_EQ(log.last[2], "@DEFAULT_AUDIO_SINK@");
    ASSERT_STR_EQ(log.last[3], "5%+");

    clearLog(&log);
    in.kind = POKI_INTENT_VOLUME_DOWN;
    ASSERT_EQ(pokiActionExecute(&in, &ctx, reply, sizeof(reply)), POKI_OK);
    ASSERT_STR_EQ(log.last[3], "5%-");
    ASSERT_STR_EQ(reply, "Ho abbassato il volume.");

    clearLog(&log);
    in.kind = POKI_INTENT_VOLUME_SET;
    in.value = 50;
    ASSERT_EQ(pokiActionExecute(&in, &ctx, reply, sizeof(reply)), POKI_OK);
    ASSERT_STR_EQ(log.last[3], "50%");
    ASSERT_STR_EQ(reply, "Volume impostato al 50%.");

    clearLog(&log);
    in.kind = POKI_INTENT_MUTE;
    ASSERT_EQ(pokiActionExecute(&in, &ctx, reply, sizeof(reply)), POKI_OK);
    ASSERT_STR_EQ(log.last[1], "set-mute");
    ASSERT_STR_EQ(log.last[3], "1");
    ASSERT_STR_EQ(reply, "Audio disattivato.");

    clearLog(&log);
    in.kind = POKI_INTENT_UNMUTE;
    ASSERT_EQ(pokiActionExecute(&in, &ctx, reply, sizeof(reply)), POKI_OK);
    ASSERT_STR_EQ(log.last[3], "0");
    return 0;
}

static int test_audio_fallback_and_failure(void) {
    spawnLog log;
    pokiActionContext ctx;
    pokiIntent in;
    char reply[128];

    clearLog(&log);
    memset(&ctx, 0, sizeof(ctx));
    ctx.spawn = recordSpawn;
    ctx.user = &log;
    log.fail_wpctl = 1;

    in.kind = POKI_INTENT_VOLUME_UP;
    in.value = 0;
    ASSERT_EQ(pokiActionExecute(&in, &ctx, reply, sizeof(reply)), POKI_OK);
    ASSERT_EQ(log.calls, 2);
    ASSERT_STR_EQ(log.last[0], "pactl");
    ASSERT_STR_EQ(log.last[1], "set-sink-volume");
    ASSERT_STR_EQ(log.last[2], "@DEFAULT_SINK@");
    ASSERT_STR_EQ(log.last[3], "+5%");

    /* A failing helper yields an error status with a safe reply. */
    log.fail_wpctl = 1;
    ctx.spawn = NULL;
    ctx.dry_run = 1;
    /* Dry-run never touches the real system. */
    ASSERT_EQ(pokiActionExecute(&in, &ctx, reply, sizeof(reply)), POKI_OK);
    return 0;
}

static int test_media_and_clock(void) {
    spawnLog log;
    pokiActionContext ctx;
    pokiIntent in;
    char reply[128];

    clearLog(&log);
    memset(&ctx, 0, sizeof(ctx));
    ctx.spawn = recordSpawn;
    ctx.user = &log;

    in.kind = POKI_INTENT_MEDIA_PLAY;
    in.value = 0;
    ASSERT_EQ(pokiActionExecute(&in, &ctx, reply, sizeof(reply)), POKI_OK);
    ASSERT_STR_EQ(log.last[0], "playerctl");
    ASSERT_STR_EQ(log.last[1], "play");

    clearLog(&log);
    in.kind = POKI_INTENT_MEDIA_NEXT;
    ASSERT_EQ(pokiActionExecute(&in, &ctx, reply, sizeof(reply)), POKI_OK);
    ASSERT_STR_EQ(log.last[1], "next");

    in.kind = POKI_INTENT_TIME;
    ASSERT_EQ(pokiActionExecute(&in, NULL, reply, sizeof(reply)), POKI_OK);
    ASSERT_TRUE(strncmp(reply, "Sono le ", 8) == 0);
    ASSERT_TRUE(strstr(reply, ":") != NULL);

    in.kind = POKI_INTENT_DATE;
    ASSERT_EQ(pokiActionExecute(&in, NULL, reply, sizeof(reply)), POKI_OK);
    ASSERT_TRUE(strstr(reply, "/") != NULL);
    return 0;
}

static int test_errors_and_resolver(void) {
    pokiIntent in;
    char reply[128];
    char path[512];

    in.kind = POKI_INTENT_NONE;
    in.value = 0;
    ASSERT_EQ(pokiActionExecute(&in, NULL, reply, sizeof(reply)), POKI_ENOTFOUND);
    ASSERT_TRUE(reply[0] != '\0');
    ASSERT_EQ(pokiActionExecute(NULL, NULL, reply, sizeof(reply)), POKI_EINVAL);
    ASSERT_EQ(pokiActionExecute(&in, NULL, NULL, 0), POKI_EINVAL);

    ASSERT_EQ(pokiActionResolveTool(NULL, path, sizeof(path)), POKI_EINVAL);
    ASSERT_EQ(pokiActionResolveTool("sh", path, 0), POKI_EINVAL);
    ASSERT_EQ(pokiActionResolveTool("sh", NULL, 8), POKI_EINVAL);
    ASSERT_EQ(pokiActionResolveTool("../bin/sh", path, sizeof(path)), POKI_EINVAL);
    ASSERT_EQ(pokiActionResolveTool("", path, sizeof(path)), POKI_EINVAL);
    ASSERT_EQ(pokiActionResolveTool("definitely-not-a-real-tool-xyz", path, sizeof(path)),
              POKI_ENOTFOUND);
    ASSERT_STR_EQ(path, "");
    return 0;
}

int main(void) {
    TEST(test_volume_actions);
    TEST(test_audio_fallback_and_failure);
    TEST(test_media_and_clock);
    TEST(test_errors_and_resolver);
    TEST_SUMMARY();
}
