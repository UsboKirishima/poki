/* poki_action.c - Safe execution of deterministic voice intents.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Every external helper is a named entry in a closed allowlist resolved to an
 * absolute path under fixed system directories. posix_spawn() receives an argv
 * array, a scrubbed environment, and stdio redirected to /dev/null; no shell is
 * ever involved. Audio helpers prefer wpctl (PipeWire) and fall back to pactl
 * (PulseAudio/PipeWire compatibility) when wpctl is absent.
 */

#include "poki_action.h"

#include "poki_log.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* =============================================================================
 * Constants and action metadata
 * ==========================================================================*/

#define POKI_ACTION_HELPER_TIMEOUT_MS 2000 /* Bound a helper's runtime. */
#define POKI_ACTION_ENV_MAX 10u            /* Environment entries we forward. */
#define POKI_ACTION_ENV_LEN 512u           /* Bytes per KEY=VALUE entry. */
#define POKI_ACTION_VOLUME_STEP 5          /* Percent per up/down command. */

/* Self-describing action table, terminated by a NONE row. */
typedef struct pokiActionSpec {
    int kind;            /* enum pokiIntentKind handled. */
    const char *name;    /* Stable identifier (for logs). */
    const char *summary; /* One-line description. */
    int risk;            /* 0 LOW, 1 MEDIUM, 2 HIGH. */
} pokiActionSpec;

static const pokiActionSpec action_specs[] = {
    {POKI_INTENT_VOLUME_UP, "volume.up", "Raise output volume by 5 percent", 0},
    {POKI_INTENT_VOLUME_DOWN, "volume.down", "Lower output volume by 5 percent", 0},
    {POKI_INTENT_VOLUME_SET, "volume.set", "Set output volume to a percentage", 0},
    {POKI_INTENT_MUTE, "volume.mute", "Mute output audio", 0},
    {POKI_INTENT_UNMUTE, "volume.unmute", "Unmute output audio", 0},
    {POKI_INTENT_MEDIA_PLAY, "media.play", "Resume media playback", 0},
    {POKI_INTENT_MEDIA_PAUSE, "media.pause", "Pause media playback", 0},
    {POKI_INTENT_MEDIA_NEXT, "media.next", "Skip to the next media track", 0},
    {POKI_INTENT_MEDIA_PREVIOUS, "media.previous", "Return to the previous track", 0},
    {POKI_INTENT_TIME, "system.time", "Report the current local time", 0},
    {POKI_INTENT_DATE, "system.date", "Report the current local date", 0},
    {POKI_INTENT_NONE, NULL, NULL, 0} /* Terminator. */
};

/* Fixed directories searched for allowlisted helpers. */
static const char *const tool_dirs[] = {
    "/usr/bin", "/bin", "/usr/local/bin", "/run/current-system/sw/bin", NULL /* Terminator. */
};

/* Environment variables forwarded to helpers. Session variables are needed so
 * wpctl/playerctl can reach the user's PipeWire/PulseAudio and D-Bus session. */
static const char *const env_allow[] = {
    "XDG_RUNTIME_DIR",
    "DBUS_SESSION_BUS_ADDRESS",
    "WAYLAND_DISPLAY",
    "DISPLAY",
    "HOME",
    "LANG",
    "LC_ALL",
    NULL /* Terminator. */
};

/* =============================================================================
 * Helpers
 * ==========================================================================*/

/* Look up the metadata row for `kind`, or NULL when unsupported. */
static const pokiActionSpec *specForKind(int kind) {
    size_t i = 0;

    for (i = 0; action_specs[i].kind != POKI_INTENT_NONE; i++) {
        if (action_specs[i].kind == kind) return &action_specs[i];
    }
    return NULL;
}

/* Copy `text` into the caller's reply buffer, truncating at a UTF-8-safe
 * boundary is unnecessary for our short ASCII/escape-built Italian messages,
 * but snprintf truncation is still checked. Returns POKI_OK or POKI_EFULL. */
static int setReply(char *reply, size_t reply_size, const char *text) {
    int n = 0;

    if (reply == NULL || reply_size == 0) return POKI_OK;
    if (text == NULL) text = "";
    n = snprintf(reply, reply_size, "%s", text);
    if (n < 0 || (size_t)n >= reply_size) {
        reply[reply_size - 1u] = '\0';
        return POKI_EFULL;
    }
    return POKI_OK;
}

/* Resolve `name` to an absolute path in one of the fixed system directories. */
int pokiActionResolveTool(const char *name, char *out, size_t out_size) {
    size_t i = 0;

    if (name == NULL || out == NULL || out_size == 0 || name[0] == '\0') return POKI_EINVAL;
    out[0] = '\0';
    if (strchr(name, '/') != NULL) return POKI_EINVAL;
    for (i = 0; tool_dirs[i] != NULL; i++) {
        struct stat st;
        int n = snprintf(out, out_size, "%s/%s", tool_dirs[i], name);
        if (n < 0 || (size_t)n >= out_size) {
            out[0] = '\0';
            continue;
        }
        if (stat(out, &st) != 0) continue;
        if (!S_ISREG(st.st_mode)) continue;
        if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) continue;
        if (access(out, X_OK) != 0) continue;
        return POKI_OK;
    }
    out[0] = '\0';
    return POKI_ENOTFOUND;
}

/* Append KEY=VALUE from the current environment to `envp` if present and
 * within bounds. Never logs values. */
static void appendEnv(char *storage, char **envp, size_t *count, const char *key) {
    const char *val = getenv(key);
    size_t need = 0;
    int n = 0;
    char *slot = storage + (*count * POKI_ACTION_ENV_LEN);

    if (val == NULL) return;
    need = strlen(key) + 1u + strlen(val) + 1u;
    if (need > POKI_ACTION_ENV_LEN) return;
    if (*count >= POKI_ACTION_ENV_MAX - 1u) return;
    n = snprintf(slot, POKI_ACTION_ENV_LEN, "%s=%s", key, val);
    if (n < 0 || (size_t)n >= POKI_ACTION_ENV_LEN) return;
    envp[*count] = slot;
    (*count)++;
}

/* Spawn an absolute helper path with argv, run it for at most
 * POKI_ACTION_HELPER_TIMEOUT_MS, and return POKI_OK on exit status 0. */
static int spawnTool(const char *path, const char *const argv[]) {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    sigset_t empty_mask;
    char *cargv[10];
    char env_storage[POKI_ACTION_ENV_MAX * POKI_ACTION_ENV_LEN];
    char *envp[POKI_ACTION_ENV_MAX + 1u];
    size_t envc = 0;
    size_t i = 0;
    pid_t pid = -1;
    int rc = POKI_OK;
    int status = 0;
    int prc = 0;
    long waited_ms = 0;

    if (path == NULL || argv == NULL) return POKI_EINVAL;
    for (i = 0; i + 1u < sizeof(cargv) / sizeof(cargv[0]); i++) {
        if (argv[i] == NULL) break;
        /* posix_spawn's argv type is char *const[] but it does not modify
         * the strings; cast away const on borrowed allowlisted literals. */
        cargv[i] = (char *)argv[i];
    }
    if (i + 1u >= sizeof(cargv) / sizeof(cargv[0])) return POKI_EINVAL;
    cargv[i] = NULL;

    memset(env_storage, 0, sizeof(env_storage));
    for (i = 0; env_allow[i] != NULL; i++)
        appendEnv(env_storage, envp, &envc, env_allow[i]);
    {
        int n = snprintf(env_storage + envc * POKI_ACTION_ENV_LEN, POKI_ACTION_ENV_LEN,
                         "PATH=/usr/bin:/bin");
        if (n >= 0 && (size_t)n < POKI_ACTION_ENV_LEN) {
            envp[envc] = env_storage + envc * POKI_ACTION_ENV_LEN;
            envc++;
        }
    }
    envp[envc] = NULL;

    prc = posix_spawn_file_actions_init(&actions);
    if (prc != 0) return POKI_EIO;
    prc = posix_spawnattr_init(&attr);
    if (prc != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return POKI_EIO;
    }
    if (posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) != 0 ||
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) != 0 ||
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) != 0) {
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        return POKI_EIO;
    }

    sigemptyset(&empty_mask);
    if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK) != 0 ||
        posix_spawnattr_setsigmask(&attr, &empty_mask) != 0) {
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        return POKI_EIO;
    }
    prc = posix_spawn(&pid, path, &actions, &attr, cargv, envp);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (prc != 0) {
        pokiLogWarn("action", "cannot spawn helper '%s': %s", argv[0], strerror(prc));
        return POKI_EIO;
    }

    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0) {
            if (errno == EINTR) continue;
            rc = POKI_EIO;
            break;
        }
        if (waited_ms >= POKI_ACTION_HELPER_TIMEOUT_MS) {
            pokiLogWarn("action", "helper '%s' timed out; killing", argv[0]);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            return POKI_ETIMEOUT;
        }
        {
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 5L * 1000000L; /* 5 ms poll while helper exits. */
            (void)nanosleep(&ts, NULL);
            waited_ms += 5;
        }
    }
    if (rc != POKI_OK) return rc;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        pokiLogWarn("action", "helper '%s' failed (status=%d)", argv[0], status);
        return POKI_EIO;
    }
    return POKI_OK;
}

/* Run one allowlisted tool argv. `ctx->spawn` takes precedence for tests;
 * `ctx->dry_run` skips the real system; otherwise resolve and spawn. */
static int runTool(const pokiActionContext *ctx, const char *const argv[]) {
    char path[512];
    int rc = POKI_OK;

    if (ctx != NULL && ctx->spawn != NULL) return ctx->spawn(ctx->user, argv);
    if (ctx != NULL && ctx->dry_run) return POKI_OK;
    rc = pokiActionResolveTool(argv[0], path, sizeof(path));
    if (rc != POKI_OK) return rc;
    return spawnTool(path, argv);
}

/* Try wpctl first, falling back to pactl when wpctl is not installed. */
static int runAudioTool(const pokiActionContext *ctx, const char *const wpctl_argv[],
                        const char *const pactl_argv[]) {
    int rc = runTool(ctx, wpctl_argv);

    if (rc != POKI_ENOTFOUND) return rc;
    return runTool(ctx, pactl_argv);
}

/* =============================================================================
 * Action handlers
 * ==========================================================================*/

/* Report local time or date using CLOCK_REALTIME via time()/localtime_r(). */
static int handleClock(int kind, char *reply, size_t reply_size) {
    time_t now = time(NULL);
    struct tm tm;
    char formatted[64];

    if (now == (time_t)-1 || localtime_r(&now, &tm) == NULL) {
        (void)setReply(reply, reply_size, "Non riesco a leggere l'orologio.");
        return POKI_EIO;
    }
    formatted[0] = '\0';
    if (kind == POKI_INTENT_TIME) {
        int n = 0;
        if (strftime(formatted, sizeof(formatted), "%H:%M", &tm) == 0) return POKI_EIO;
        n = snprintf(reply, reply_size, "Sono le %s.", formatted);
        if (n < 0 || (size_t)n >= reply_size) {
            reply[reply_size - 1u] = '\0';
            return POKI_EFULL;
        }
        return POKI_OK;
    }
    if (strftime(formatted, sizeof(formatted), "%d/%m/%Y", &tm) == 0) return POKI_EIO;
    {
        int n = 0;
        /* UTF-8 for "Oggi e' il %s." with an accented e kept as escapes. */
        n = snprintf(reply, reply_size, "Oggi \xc3\xa8 il %s.", formatted);
        if (n < 0 || (size_t)n >= reply_size) {
            reply[reply_size - 1u] = '\0';
            return POKI_EFULL;
        }
    }
    return POKI_OK;
}

/* Execute a volume/media intent through wpctl/playerctl (or pactl fallback). */
static int handleVolume(const pokiIntent *in, const pokiActionContext *ctx, char *reply,
                        size_t reply_size) {
    const char *const sink = "@DEFAULT_AUDIO_SINK@";
    const char *const pulse_sink = "@DEFAULT_SINK@";
    char value[16];
    int rc = POKI_OK;

    if (in->kind == POKI_INTENT_VOLUME_UP || in->kind == POKI_INTENT_VOLUME_DOWN) {
        char wp_val[16];
        char pa_val[16];
        const char *const wpctl_argv[] = {"wpctl", "set-volume", sink, wp_val, NULL};
        const char *const pactl_argv[] = {"pactl", "set-sink-volume", pulse_sink, pa_val, NULL};
        int up = in->kind == POKI_INTENT_VOLUME_UP;
        snprintf(wp_val, sizeof(wp_val), "%d%%%s", POKI_ACTION_VOLUME_STEP, up ? "+" : "-");
        snprintf(pa_val, sizeof(pa_val), "%s%d%%", up ? "+" : "-", POKI_ACTION_VOLUME_STEP);
        rc = runAudioTool(ctx, wpctl_argv, pactl_argv);
        if (rc != POKI_OK) {
            (void)setReply(reply, reply_size, "Non riesco a regolare il volume.");
            return rc;
        }
        return setReply(reply, reply_size, up ? "Ho alzato il volume." : "Ho abbassato il volume.");
    }
    if (in->kind == POKI_INTENT_VOLUME_SET) {
        const char *const wpctl_argv[] = {"wpctl", "set-volume", sink, value, NULL};
        const char *const pactl_argv[] = {"pactl", "set-sink-volume", pulse_sink, value, NULL};
        snprintf(value, sizeof(value), "%d%%", in->value);
        rc = runAudioTool(ctx, wpctl_argv, pactl_argv);
        if (rc != POKI_OK) {
            (void)setReply(reply, reply_size, "Non riesco a regolare il volume.");
            return rc;
        }
        {
            char msg[64];
            snprintf(msg, sizeof(msg), "Volume impostato al %d%%.", in->value);
            return setReply(reply, reply_size, msg);
        }
    }
    {
        int mute = in->kind == POKI_INTENT_MUTE;
        const char *const wpctl_argv[] = {"wpctl", "set-mute", sink, mute ? "1" : "0", NULL};
        const char *const pactl_argv[] = {"pactl", "set-sink-mute", pulse_sink, mute ? "1" : "0",
                                          NULL};
        rc = runAudioTool(ctx, wpctl_argv, pactl_argv);
        if (rc != POKI_OK) {
            (void)setReply(reply, reply_size, "Non riesco a cambiare il mute.");
            return rc;
        }
        return setReply(reply, reply_size, mute ? "Audio disattivato." : "Audio riattivato.");
    }
}

/* Execute a media transport intent with playerctl. */
static int handleMedia(const pokiIntent *in, const pokiActionContext *ctx, char *reply,
                       size_t reply_size) {
    const char *verb = NULL;
    const char *msg = NULL;
    const char *argv[3] = {"playerctl", NULL, NULL};
    int rc = POKI_OK;

    switch (in->kind) {
        case POKI_INTENT_MEDIA_PLAY:
            verb = "play";
            msg = "Riproduzione avviata.";
            break;
        case POKI_INTENT_MEDIA_PAUSE:
            verb = "pause";
            msg = "Riproduzione in pausa.";
            break;
        case POKI_INTENT_MEDIA_NEXT:
            verb = "next";
            msg = "Traccia successiva.";
            break;
        case POKI_INTENT_MEDIA_PREVIOUS:
            verb = "previous";
            msg = "Traccia precedente.";
            break;
        default:
            return POKI_EINVAL;
    }
    argv[1] = verb;
    rc = runTool(ctx, argv);
    if (rc != POKI_OK) {
        (void)setReply(reply, reply_size, "Non riesco a controllare la riproduzione.");
        return rc;
    }
    return setReply(reply, reply_size, msg);
}

/* =============================================================================
 * Public entry point
 * ==========================================================================*/

int pokiActionExecute(const pokiIntent *intent, const pokiActionContext *ctx, char *reply,
                      size_t reply_size) {
    const pokiActionSpec *spec = NULL;
    int rc = POKI_OK;

    if (reply != NULL && reply_size > 0) reply[0] = '\0';
    if (intent == NULL || reply == NULL || reply_size == 0) return POKI_EINVAL;
    spec = specForKind(intent->kind);
    if (spec == NULL) {
        (void)setReply(reply, reply_size, "Comando non supportato.");
        return POKI_ENOTFOUND;
    }
    if (spec->risk >= 2) {
        (void)setReply(reply, reply_size, "Comando ad alto rischio non abilitato.");
        return POKI_EPERM;
    }
    switch (intent->kind) {
        case POKI_INTENT_VOLUME_UP:
        case POKI_INTENT_VOLUME_DOWN:
        case POKI_INTENT_VOLUME_SET:
        case POKI_INTENT_MUTE:
        case POKI_INTENT_UNMUTE:
            rc = handleVolume(intent, ctx, reply, reply_size);
            break;
        case POKI_INTENT_MEDIA_PLAY:
        case POKI_INTENT_MEDIA_PAUSE:
        case POKI_INTENT_MEDIA_NEXT:
        case POKI_INTENT_MEDIA_PREVIOUS:
            rc = handleMedia(intent, ctx, reply, reply_size);
            break;
        case POKI_INTENT_TIME:
        case POKI_INTENT_DATE:
            rc = handleClock(intent->kind, reply, reply_size);
            break;
        default:
            rc = POKI_EINVAL;
            break;
    }
    if (rc == POKI_OK) {
        pokiLogDebug("action", "executed %s%s", spec->name,
                     (ctx != NULL && ctx->dry_run) ? " (dry-run)" : "");
    } else {
        pokiLogWarn("action", "action %s failed: %s", spec->name, pokiStrError(rc));
    }
    if (reply[0] == '\0') (void)setReply(reply, reply_size, "Operazione non riuscita.");
    return rc;
}
