/* poki_daemon.c - pokid daemon entry point.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * pokid is the local daemon. Phase 1 implements startup hardening, config
 * loading, a small IPC server (Unix socket), and the initial state machine
 * with IDLE and MUTED states. Phase 2 adds push-to-talk audio capture: a
 * LISTEN_START request opens the configured backend, feeds the lock-free
 * capture pipeline (ring -> PCM -> VAD), and finishes on speech end, end of
 * stream, timeout, mute, or shutdown. No audio or transcript is written to
 * disk or logs; only state transitions and counters are logged.
 *
 * Startup order:
 *   1. refuse root unless explicitly allowed
 *   2. umask(077)
 *   3. prctl(PR_SET_NO_NEW_PRIVS, 1)
 *   4. prctl(PR_SET_DUMPABLE, 0)
 *   5. setrlimit(RLIMIT_CORE, 0)
 *   6. load config (audio/vad/listen keys are validated here)
 *   7. ensure secure runtime dir ($XDG_RUNTIME_DIR/poki, 0700)
 *   8. create/listen IPC socket (0600) and run event loop
 *
 * Capture is lazy: no microphone or fixture is opened until a client asks
 * for LISTEN_START, and the backend is closed again when the session ends so
 * the daemon is quiet and releases the device while idle.
 *
 * STT model loading/inference and opt-in LLM requests run on one worker thread
 * (pokiWorker) so the main epoll loop stays responsive to IPC, timers, capture
 * draining and the floating GUI. The worker owns its STT engine; all state
 * machine transitions and UI updates happen back on the main thread.
 */

#include "poki_action.h"
#include "poki_audio.h"
#include "poki_capture.h"
#include "poki_common.h"
#include "poki_config.h"
#include "poki_evloop.h"
#include "poki_intent.h"
#include "poki_ipc.h"
#include "poki_llm.h"
#include "poki_log.h"
#include "poki_mem.h"
#include "poki_provider.h"
#include "poki_state.h"
#include "poki_stt.h"
#include "poki_text.h"
#include "poki_uistate.h"
#include "poki_vad.h"
#include "poki_worker.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/* =============================================================================
 * Daemon state and listen configuration
 * ==========================================================================*/

/* Config bounds (see poki.conf.example for the documented meaning). */
#define POKI_CFG_BACKEND_MAX 64
#define POKI_CFG_DEVICE_MAX 512
#define POKI_CFG_RATE_MIN 8000
#define POKI_CFG_RATE_MAX 192000
#define POKI_CFG_RING_MIN_BYTES 1024u
#define POKI_CFG_RING_MAX_BYTES (16u * 1024u * 1024u)
#define POKI_CFG_RING_DEFAULT_BYTES (256u * 1024u)
#define POKI_CFG_TIMEOUT_MIN_MS 100
#define POKI_CFG_TIMEOUT_MAX_MS 60000
#define POKI_CFG_TIMEOUT_DEFAULT_MS 10000
#define POKI_CFG_MS_MAX 60000
#define POKI_CFG_STT_ENGINE_MAX 32
#define POKI_CFG_STT_MODEL_MAX 512
#define POKI_CFG_WAKE_WORD_MAX 64
#define POKI_CFG_PROVIDER_MAX 32
#define POKI_CFG_SYSTEM_MAX 512
#define POKI_CFG_UI_BINARY_MAX 512
#define POKI_CFG_LLM_TOKENS_DEFAULT 256
#define POKI_CFG_LLM_TIMEOUT_DEFAULT_MS 15000
#define POKI_CFG_WAKE_COMMAND_TIMEOUT_MS 10000
#define POKI_CFG_UI_HIDE_DEFAULT_MS 8000
#define POKI_DAEMON_WAKE_REARM_MS 250 /* Delay so PTT clients read listening=no. */
#define POKI_DAEMON_ENV_MAX 16u       /* Environment entries forwarded to poki-gui. */
#define POKI_DAEMON_ENV_LEN 512u      /* Bytes per KEY=VALUE entry. */

/* Capture session purpose. Distinguishes push-to-talk from the wake-word
 * pipeline; all sessions share the same ring/PCM/VAD/capture machinery. */
enum pokiListenMode {
    POKI_LISTEN_NONE = 0,    /* No active capture session. */
    POKI_LISTEN_WAKE = 1,    /* Continuous wait for the wake word. */
    POKI_LISTEN_COMMAND = 2, /* Bounded capture after a bare wake word. */
    POKI_LISTEN_PTT = 3      /* Manual `poki listen` push-to-talk session. */
};

/* Speech-to-text session state reported in LISTEN_STATUS. */
enum pokiSttSessionState {
    POKI_STT_SESSION_DISABLED = 0, /* stt.model is empty. */
    POKI_STT_SESSION_PENDING = 1,  /* Session active, not transcribed yet. */
    POKI_STT_SESSION_SKIPPED = 2,  /* Session ended without speech. */
    POKI_STT_SESSION_OK = 3,       /* Transcription succeeded. */
    POKI_STT_SESSION_ERROR = 4     /* Engine/model failed; see logs. */
};

struct pokiDaemon {
    pokiEvLoop *loop;      /* Event loop; owns IPC and capture fds. */
    pokiConfig cfg;        /* Parsed config, borrowed by loadListenConfig(). */
    int listen_fd;         /* IPC listening socket (close in main). */
    char socket_path[512]; /* Unix socket path for logging/unlink. */
    char config_path[512]; /* Config source path (diagnostics only). */
    int state;             /* enum pokiState (IDLE / MUTED). */
    int running;           /* Cleared by shutdown/signal to stop the loop. */
    uid_t uid;             /* Expected peer UID for SO_PEERCRED. */

    /* Effective capture/VAD configuration loaded once at startup. */
    char audio_backend[POKI_CFG_BACKEND_MAX]; /* "auto", "fake", "alsa". */
    char audio_device[POKI_CFG_DEVICE_MAX];   /* ALSA device or fake file. */
    int audio_format;                         /* enum pokiAudioSampleFormat. */
    uint32_t audio_rate_hz;                   /* Requested sample rate. */
    uint16_t audio_channels;                  /* Requested channel count. */
    size_t audio_ring_bytes;                  /* SPSC ring capacity. */
    pokiVadConfig vad;                        /* Effective VAD tunables. */
    int listen_timeout_ms;                    /* Session timeout. */

    /* Speech-to-text configuration (model loading is lazy). */
    char stt_engine[POKI_CFG_STT_ENGINE_MAX]; /* "auto", "native", or "whisper". */
    char stt_model[POKI_CFG_STT_MODEL_MAX];   /* Empty disables STT. */
    char stt_language[POKI_STT_LANGUAGE_MAX]; /* "auto" or two-letter code. */
    int stt_min_confidence;                   /* 0..100 inclusive. */
    pokiWorker *worker;                       /* Worker thread for STT/LLM jobs. */
    int worker_fd;                            /* Registered worker done fd, or -1. */

    /* Active listen session (at most one at a time). */
    pokiCapture *capture;   /* Non-NULL while a capture is active. */
    int capture_fd;         /* Registered capture eventfd, or -1. */
    int listen_timer;       /* One-shot timeout timer id, or -1. */
    int listening;          /* 1 until STT result is applied, then 0. */
    int listen_mode;        /* enum pokiListenMode. */
    char listen_result[32]; /* "idle", "listening", "speech", ... */
    int stt_pending;        /* 1 while an STT job is in flight for the session. */
    unsigned stt_job_id;    /* Id of that job; stale results are ignored. */

    /* Wake-word and command pipeline configuration. */
    int wake_enabled;                       /* 1: keep a wake capture armed. */
    char wake_word[POKI_CFG_WAKE_WORD_MAX]; /* Configured wake word. */
    int wake_command_timeout_ms;            /* Bound for a bare-wake command. */
    int wake_rearm_timer;                   /* One-shot post-PTT rearm timer id, or -1. */

    /* Optional network LLM configuration (opt-in via llm.enabled). */
    int llm_enabled;                             /* 1: send unmatched commands. */
    char llm_provider[POKI_CFG_PROVIDER_MAX];    /* Registry id/alias. */
    char llm_model[POKI_LLM_MODEL_MAX];          /* Provider model id. */
    char llm_system_prompt[POKI_CFG_SYSTEM_MAX]; /* Optional system prompt. */
    char llm_base_url[POKI_LLM_BASE_URL_MAX];    /* Optional endpoint override. */
    int llm_max_tokens;                          /* Output token bound. */
    int llm_timeout_ms;                          /* Total HTTP timeout. */

    /* GUI display state and optional poki-gui autostart. */
    pokiUiState ui;                         /* Sanitized daemon -> GUI state. */
    int ui_hide_timer;                      /* Auto-hide timer id, or -1. */
    int ui_hide_ms;                         /* 0 disables auto-hide. */
    int ui_autostart;                       /* 1: spawn poki-gui on demand. */
    char ui_binary[POKI_CFG_UI_BINARY_MAX]; /* Optional absolute GUI path. */
    pid_t gui_pid;                          /* Tracked GUI child, or 0. */
    int gui_resolve_warned;                 /* Avoid repeating missing warning. */

    /* Last finished session's snapshot, for status after capture is closed. */
    pokiCaptureStats last_stats;
    char last_backend[32];
    char last_text[POKI_STT_TEXT_MAX]; /* Transcript (only at DEBUG in logs). */
    int last_confidence;               /* 0..100 from the last transcription. */
    int last_stt_state;                /* enum pokiSttSessionState. */
};

/* Return the stable uppercase label for `state`.
 *
 * Arguments:  state is a POKI_STATE_* value.
 * Returns:    "IDLE", "MUTED", or "UNKNOWN" (static string). */
static const char *stateName(int state) {
    return pokiStateName(state);
}

/* Forward a state event to the central pokiStateTransition() choke point.
 *
 * Arguments:  d is non-NULL daemon context; event is a POKI_EVENT_* value.
 * Returns:    status code from pokiStateTransition(). */
static int daemonTransition(struct pokiDaemon *d, int event) {
    return pokiStateTransition(&d->state, &d->running, event);
}

/* =============================================================================
 * Startup helpers
 * ==========================================================================*/

/* Fetch a string config key, or copy `def` when the key is absent. Prints a
 * clear error for non-parseable config state (for example an overlong value)
 * so startup fails closed instead of silently using a truncated path. */
static int cfgGetStringDefault(const pokiConfig *cfg, const char *key, const char *def, char *out,
                               size_t out_sz) {
    const char *v = NULL;
    int rc = pokiConfigGetString(cfg, key, &v);

    if (rc == POKI_ENOTFOUND) {
        snprintf(out, out_sz, "%s", def);
        return POKI_OK;
    }
    if (rc != POKI_OK) return rc;
    if (strlen(v) >= out_sz) {
        fprintf(stderr, "pokid: invalid config %s (value is too long)\n", key);
        return POKI_EPARSE;
    }
    snprintf(out, out_sz, "%s", v);
    return POKI_OK;
}

/* Fetch an integer config key in [min, max], or use `def` when absent. */
static int cfgGetIntDefault(const pokiConfig *cfg, const char *key, int def, int min, int max,
                            int *out) {
    int v = 0;
    int rc = pokiConfigGetInt(cfg, key, min, max, &v);

    if (rc == POKI_ENOTFOUND) {
        *out = def;
        return POKI_OK;
    }
    if (rc != POKI_OK) {
        fprintf(stderr, "pokid: invalid config %s (expected integer in [%d, %d])\n", key, min, max);
        return rc;
    }
    *out = v;
    return POKI_OK;
}

/* Fetch a yes/no config key, or use `def` when absent. */
static int cfgGetBoolDefault(const pokiConfig *cfg, const char *key, int def, int *out) {
    int v = 0;
    int rc = pokiConfigGetBool(cfg, key, &v);

    if (rc == POKI_ENOTFOUND) {
        *out = def;
        return POKI_OK;
    }
    if (rc != POKI_OK) {
        fprintf(stderr, "pokid: invalid config %s (expected yes/no, true/false, on/off, or 1/0)\n",
                key);
        return rc;
    }
    *out = v;
    return POKI_OK;
}

/* Convert a millisecond duration to VAD frames (20 ms each), rounding up so a
 * non-zero duration never becomes zero frames. */
static int msToVadFrames(int ms) {
    int frame_ms = (int)POKI_VAD_FRAME_MS;

    if (ms <= 0) return 0;
    return (ms + frame_ms - 1) / frame_ms;
}

/* Validate and copy all audio/vad/listen keys into the daemon. Called after
 * optional config loading; missing keys take the documented defaults. Returns
 * POKI_OK or an error after printing which key was invalid. */
static int loadListenConfig(struct pokiDaemon *d) {
    char format_name[16];
    int rc = POKI_OK;
    int v = 0;
    int ms = 0;
    int ch = 0;
    char level_name[16];

    /* Apply the documented log_level key early, before any startup logs. */
    rc = cfgGetStringDefault(&d->cfg, "log_level", "info", level_name, sizeof(level_name));
    if (rc != POKI_OK) return rc;
    if (strcmp(level_name, "error") == 0) pokiLogSetLevel(POKI_LOG_ERROR);
    else if (strcmp(level_name, "warn") == 0) pokiLogSetLevel(POKI_LOG_WARN);
    else if (strcmp(level_name, "info") == 0) pokiLogSetLevel(POKI_LOG_INFO);
    else if (strcmp(level_name, "debug") == 0) pokiLogSetLevel(POKI_LOG_DEBUG);
    else {
        fprintf(stderr, "pokid: invalid config log_level (expected error, warn, info, debug)\n");
        return POKI_EINVAL;
    }

    rc = cfgGetStringDefault(&d->cfg, "audio.backend", "auto", d->audio_backend,
                             sizeof(d->audio_backend));
    if (rc != POKI_OK) return rc;
    if (!pokiAudioBackendAvailable(d->audio_backend)) {
        fprintf(stderr,
                "pokid: invalid config audio.backend (backend '%s' is not available in this "
                "build)\n",
                d->audio_backend);
        return POKI_EINVAL;
    }

    rc = cfgGetStringDefault(&d->cfg, "audio.device", "", d->audio_device, sizeof(d->audio_device));
    if (rc != POKI_OK) return rc;

    rc = cfgGetStringDefault(&d->cfg, "audio.format", "s16le", format_name, sizeof(format_name));
    if (rc != POKI_OK) return rc;
    if (pokiAudioFormatParse(format_name, &v) != POKI_OK) {
        fprintf(stderr,
                "pokid: invalid config audio.format (expected s16le, s32le, or f32le, got '%s')\n",
                format_name);
        return POKI_EINVAL;
    }
    d->audio_format = v;

    rc = cfgGetIntDefault(&d->cfg, "audio.sample_rate", (int)POKI_AUDIO_CANONICAL_RATE_HZ,
                          POKI_CFG_RATE_MIN, POKI_CFG_RATE_MAX, &v);
    if (rc != POKI_OK) return rc;
    d->audio_rate_hz = (uint32_t)v;

    rc = cfgGetIntDefault(&d->cfg, "audio.channels", (int)POKI_AUDIO_CANONICAL_CHANNELS, 1,
                          (int)POKI_AUDIO_MAX_CHANNELS, &ch);
    if (rc != POKI_OK) return rc;
    d->audio_channels = (uint16_t)ch;

    v = 0;
    rc = cfgGetIntDefault(&d->cfg, "audio.ring_bytes", (int)POKI_CFG_RING_DEFAULT_BYTES,
                          (int)POKI_CFG_RING_MIN_BYTES, (int)POKI_CFG_RING_MAX_BYTES, &v);
    if (rc != POKI_OK) return rc;
    d->audio_ring_bytes = (size_t)v;

    pokiVadConfigInit(&d->vad);
    rc = cfgGetIntDefault(&d->cfg, "vad.threshold_db", d->vad.threshold_db, 0, 60,
                          &d->vad.threshold_db);
    if (rc != POKI_OK) return rc;
    rc = cfgGetIntDefault(&d->cfg, "vad.min_db", d->vad.min_db, -120, 0, &d->vad.min_db);
    if (rc != POKI_OK) return rc;

    ms = 300;
    rc = cfgGetIntDefault(&d->cfg, "vad.hangover_ms", ms, 0, POKI_CFG_MS_MAX, &ms);
    if (rc != POKI_OK) return rc;
    d->vad.hangover_frames = msToVadFrames(ms);

    ms = 40;
    rc = cfgGetIntDefault(&d->cfg, "vad.min_speech_ms", ms, 20, POKI_CFG_MS_MAX, &ms);
    if (rc != POKI_OK) return rc;
    d->vad.min_speech_frames = msToVadFrames(ms);
    if (d->vad.min_speech_frames < 1) d->vad.min_speech_frames = 1;

    ms = 100;
    rc = cfgGetIntDefault(&d->cfg, "vad.calibration_ms", ms, 0, POKI_CFG_MS_MAX, &ms);
    if (rc != POKI_OK) return rc;
    d->vad.calibration_frames = msToVadFrames(ms);

    rc = cfgGetBoolDefault(&d->cfg, "vad.adapt_noise", d->vad.adapt_noise, &d->vad.adapt_noise);
    if (rc != POKI_OK) return rc;

    rc = cfgGetIntDefault(&d->cfg, "listen.timeout_ms", POKI_CFG_TIMEOUT_DEFAULT_MS,
                          POKI_CFG_TIMEOUT_MIN_MS, POKI_CFG_TIMEOUT_MAX_MS, &d->listen_timeout_ms);
    if (rc != POKI_OK) return rc;

    rc = cfgGetStringDefault(&d->cfg, "stt.engine", "auto", d->stt_engine, sizeof(d->stt_engine));
    if (rc != POKI_OK) return rc;
    if (!pokiSttEngineAvailable(d->stt_engine)) {
        fprintf(stderr,
                "pokid: invalid config stt.engine (engine '%s' is not available in this build)\n",
                d->stt_engine);
        return POKI_EINVAL;
    }
    rc = cfgGetStringDefault(&d->cfg, "stt.model", "", d->stt_model, sizeof(d->stt_model));
    if (rc != POKI_OK) return rc;
    rc = cfgGetStringDefault(&d->cfg, "stt.language", "auto", d->stt_language,
                             sizeof(d->stt_language));
    if (rc != POKI_OK) return rc;
    if (!pokiSttLanguageValid(d->stt_language)) {
        fprintf(stderr,
                "pokid: invalid config stt.language (expected auto or a two-letter lowercase "
                "ISO-639-1 code, got '%s')\n",
                d->stt_language);
        return POKI_EINVAL;
    }
    rc = cfgGetIntDefault(&d->cfg, "stt.min_confidence", POKI_STT_MIN_CONFIDENCE_DEFAULT, 0, 100,
                          &d->stt_min_confidence);
    if (rc != POKI_OK) return rc;

    /* Wake-word pipeline. It needs an STT model; without one the daemon
     * simply stays idle and only explicit `poki listen` captures run. */
    rc = cfgGetBoolDefault(&d->cfg, "wake.enabled", 1, &d->wake_enabled);
    if (rc != POKI_OK) return rc;
    rc = cfgGetStringDefault(&d->cfg, "wake.word", "poki", d->wake_word, sizeof(d->wake_word));
    if (rc != POKI_OK) return rc;
    {
        char norm[POKI_CFG_WAKE_WORD_MAX];
        if (pokiTextNormalize(d->wake_word, norm, sizeof(norm)) != POKI_OK || norm[0] == '\0') {
            fprintf(stderr, "pokid: invalid config wake.word (must contain letters or digits)\n");
            return POKI_EINVAL;
        }
    }
    rc = cfgGetIntDefault(&d->cfg, "wake.command_timeout_ms", POKI_CFG_WAKE_COMMAND_TIMEOUT_MS,
                          1000, POKI_CFG_TIMEOUT_MAX_MS, &d->wake_command_timeout_ms);
    if (rc != POKI_OK) return rc;

    /* Optional LLM answer path. Disabled by default; enabling it is the only
     * way unmatched spoken commands can leave the machine. */
    rc = cfgGetBoolDefault(&d->cfg, "llm.enabled", 0, &d->llm_enabled);
    if (rc != POKI_OK) return rc;
    rc = cfgGetStringDefault(&d->cfg, "llm.provider", "local", d->llm_provider,
                             sizeof(d->llm_provider));
    if (rc != POKI_OK) return rc;
    if (pokiProviderFind(d->llm_provider) == NULL) {
        fprintf(stderr, "pokid: invalid config llm.provider (unknown provider '%s')\n",
                d->llm_provider);
        return POKI_EINVAL;
    }
    rc = cfgGetStringDefault(&d->cfg, "llm.model", "llama3.2", d->llm_model, sizeof(d->llm_model));
    if (rc != POKI_OK) return rc;
    if (!pokiLlmModelValid(d->llm_model)) {
        fprintf(stderr,
                "pokid: invalid config llm.model (use letters, digits, '.', '_', '-', ':')\n");
        return POKI_EINVAL;
    }
    rc = cfgGetStringDefault(&d->cfg, "llm.system_prompt", "", d->llm_system_prompt,
                             sizeof(d->llm_system_prompt));
    if (rc != POKI_OK) return rc;
    rc = cfgGetStringDefault(&d->cfg, "llm.base_url", "", d->llm_base_url, sizeof(d->llm_base_url));
    if (rc != POKI_OK) return rc;
    if (d->llm_base_url[0] != '\0' && !pokiLlmUrlAllowed(d->llm_base_url)) {
        fprintf(stderr,
                "pokid: invalid config llm.base_url (must be https://, or http:// to loopback, "
                "without query/fragment/userinfo)\n");
        return POKI_EINVAL;
    }
    rc = cfgGetIntDefault(&d->cfg, "llm.max_tokens", POKI_CFG_LLM_TOKENS_DEFAULT,
                          POKI_LLM_MIN_MAX_TOKENS, POKI_LLM_MAX_MAX_TOKENS, &d->llm_max_tokens);
    if (rc != POKI_OK) return rc;
    rc = cfgGetIntDefault(&d->cfg, "llm.timeout_ms", POKI_CFG_LLM_TIMEOUT_DEFAULT_MS,
                          POKI_LLM_MIN_TIMEOUT_MS, POKI_LLM_MAX_TIMEOUT_MS, &d->llm_timeout_ms);
    if (rc != POKI_OK) return rc;
#if !defined(POKI_WITH_CURL) || !POKI_WITH_CURL
    if (d->llm_enabled) {
        fprintf(stderr,
                "pokid: invalid config llm.enabled (this build has no HTTP transport; rebuild "
                "with WITH_CURL=1)\n");
        return POKI_EINVAL;
    }
#endif

    /* GUI state snapshot lifecycle and optional poki-gui autostart. */
    rc = cfgGetIntDefault(&d->cfg, "ui.hide_ms", POKI_CFG_UI_HIDE_DEFAULT_MS, 0,
                          POKI_CFG_TIMEOUT_MAX_MS, &d->ui_hide_ms);
    if (rc != POKI_OK) return rc;
    rc = cfgGetBoolDefault(&d->cfg, "ui.autostart", 1, &d->ui_autostart);
    if (rc != POKI_OK) return rc;
    rc = cfgGetStringDefault(&d->cfg, "ui.binary", "", d->ui_binary, sizeof(d->ui_binary));
    if (rc != POKI_OK) return rc;
    if (d->ui_binary[0] != '\0' && d->ui_binary[0] != '/') {
        fprintf(stderr, "pokid: invalid config ui.binary (expected an absolute path)\n");
        return POKI_EINVAL;
    }
    return POKI_OK;
}

/* Print command-line usage instructions to stdout.
 *
 * Arguments:  prog is argv[0] executable name. */
static void usage(const char *prog) {
    printf("Usage: %s [--help] [--version] [--config PATH] [--allow-root]\n", prog);
}

/* Load the first existing default config file, if any: the user XDG config
 * path, then /etc/poki/poki.conf. Returns POKI_OK when a file was loaded,
 * POKI_ENOTFOUND when none exists, or a loader error after reporting it. */
static int loadDefaultConfig(struct pokiDaemon *d) {
    char path[512];
    struct stat st;
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    int n = 0;

    if (xdg != NULL && xdg[0] != '\0') {
        n = snprintf(path, sizeof(path), "%s/poki/poki.conf", xdg);
        if (n > 0 && (size_t)n < sizeof(path) && stat(path, &st) == 0) {
            int rc = pokiConfigLoad(&d->cfg, path);
            if (rc != POKI_OK) return rc;
            snprintf(d->config_path, sizeof(d->config_path), "%s", path);
            return POKI_OK;
        }
    } else if (home != NULL && home[0] == '/') {
        n = snprintf(path, sizeof(path), "%s/.config/poki/poki.conf", home);
        if (n > 0 && (size_t)n < sizeof(path) && stat(path, &st) == 0) {
            int rc = pokiConfigLoad(&d->cfg, path);
            if (rc != POKI_OK) return rc;
            snprintf(d->config_path, sizeof(d->config_path), "%s", path);
            return POKI_OK;
        }
    }
    if (stat("/etc/poki/poki.conf", &st) == 0) {
        int rc = pokiConfigLoad(&d->cfg, "/etc/poki/poki.conf");
        if (rc != POKI_OK) return rc;
        snprintf(d->config_path, sizeof(d->config_path), "%s", "/etc/poki/poki.conf");
        return POKI_OK;
    }
    return POKI_ENOTFOUND;
}

/* Refuse running with effective UID 0 unless the caller opted in.
 *
 * Arguments:  allow_root is 1 when --allow-root was passed, 0 otherwise.
 * Returns:    POKI_OK if permitted, or POKI_EPERM if running as root. */
static int refuseRoot(int allow_root) {
    if (allow_root) return POKI_OK;
    if (geteuid() == 0) {
        fprintf(stderr, "pokid: refusing to run as root (use --allow-root only for debugging)\n");
        return POKI_EPERM;
    }
    return POKI_OK;
}

/* Apply baseline process hardening for the daemon.
 *
 * Sets umask(077), PR_SET_NO_NEW_PRIVS, PR_SET_DUMPABLE=0, and RLIMIT_CORE=0
 * so files stay private and secrets/audio are not leaked into core dumps.
 * Logs warnings if optional kernel primitives fail rather than aborting.
 *
 * Returns:    POKI_OK. */
static int hardenProcess(void) {
    struct rlimit rl;
    umask(077);
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        pokiLogWarn("daemon", "prctl(NO_NEW_PRIVS) failed: %s", strerror(errno));
    }
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
        pokiLogWarn("daemon", "prctl(DUMPABLE=0) failed: %s", strerror(errno));
    }
    rl.rlim_cur = 0;
    rl.rlim_max = 0;
    if (setrlimit(RLIMIT_CORE, &rl) != 0) {
        pokiLogWarn("daemon", "setrlimit(RLIMIT_CORE) failed: %s", strerror(errno));
    }
    return POKI_OK;
}

/* Send "READY=1\n" to systemd's NOTIFY_SOCKET if present (no-op otherwise).
 *
 * Works without linking libsystemd so init systems stay interchangeable. */
static void sdNotifyReady(void) {
    const char *sock = getenv("NOTIFY_SOCKET");
    int fd = -1;
    struct sockaddr_un addr;
    const char *msg = "READY=1\n";
    size_t len = 0;
    if (sock == NULL || sock[0] == '\0') return;
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    len = strlen(sock);
    if (len >= sizeof(addr.sun_path)) {
        close(fd);
        return;
    }
    memcpy(addr.sun_path, sock, len + 1);
    (void)sendto(fd, msg, strlen(msg), 0, (struct sockaddr *)&addr, sizeof(addr));
    close(fd);
}

/* Send "STOPPING=1\n" to systemd's NOTIFY_SOCKET if present (no-op otherwise). */
static void sdNotifyStopping(void) {
    const char *sock = getenv("NOTIFY_SOCKET");
    int fd = -1;
    struct sockaddr_un addr;
    const char *msg = "STOPPING=1\n";
    size_t len = 0;
    if (sock == NULL || sock[0] == '\0') return;
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    len = strlen(sock);
    if (len >= sizeof(addr.sun_path)) {
        close(fd);
        return;
    }
    memcpy(addr.sun_path, sock, len + 1);
    (void)sendto(fd, msg, strlen(msg), 0, (struct sockaddr *)&addr, sizeof(addr));
    close(fd);
}

/* =============================================================================
 * Push-to-talk listen sessions
 *
 * A session runs entirely on the main thread:
 *
 *   LISTEN_START --> open capture (lazy) --> register capture eventfd + timer
 *                         |
 *                         v
 *   capture eventfd --> Drain ring/PCM/VAD
 *                         | speech end / EOS
 *                         v
 *   finish: stop backend, unregister fd, close device, keep stats snapshot
 *
 * The capture thread only pushes into the SPSC ring and writes the eventfd.
 * Everything else (converter, VAD, IPC replies, logging) happens here.
 * ==========================================================================*/

/* Return the stable status token for an STT session state. */
static const char *sttSessionStateName(int state) {
    switch (state) {
        case POKI_STT_SESSION_PENDING:
            return "pending";
        case POKI_STT_SESSION_SKIPPED:
            return "skipped";
        case POKI_STT_SESSION_OK:
            return "ok";
        case POKI_STT_SESSION_ERROR:
            return "error";
        default:
            return "disabled";
    }
}

/* Return the stable lowercase label for a listen mode. */
static const char *listenModeName(int mode) {
    switch (mode) {
        case POKI_LISTEN_WAKE:
            return "wake";
        case POKI_LISTEN_COMMAND:
            return "command";
        case POKI_LISTEN_PTT:
            return "ptt";
        default:
            return "none";
    }
}

/* Forward declarations for the wake/command/UI pipeline. */
static void processCommand(struct pokiDaemon *d, const char *text, int rearm_wake);
static void maybeStartWake(struct pokiDaemon *d);
static void onListenFinished(struct pokiDaemon *d, int mode, const char *result);
static void completeListening(struct pokiDaemon *d, int mode, const char *result);
static int startCapture(struct pokiDaemon *d, int mode, int timeout_ms, pokiIpcFrame *resp);
static void daemonUiSet(struct pokiDaemon *d, int mode, const char *text);
static void onWorker(pokiEvLoop *loop, int fd, unsigned events, void *user);

/* Format an error reply payload. `code` is a stable machine-readable token. */
static void replyError(pokiIpcFrame *resp, const char *code) {
    snprintf(resp->payload, sizeof(resp->payload), "error=%s", code);
    resp->payload_len = (uint32_t)strlen(resp->payload);
}

/* Write a status/stat snapshot into `buf`. Active sessions read live capture
 * counters; after finish the last session's snapshot is reported. */
static void fillListenStatus(struct pokiDaemon *d, char *buf, size_t buf_size) {
    pokiCaptureStats st;
    const char *backend = NULL;

    if (d->capture != NULL) {
        pokiCaptureGetStats(d->capture, &st);
        backend = pokiCaptureBackendName(d->capture);
    } else {
        st = d->last_stats;
        backend = d->last_backend[0] != '\0' ? d->last_backend : "none";
    }
    snprintf(buf, buf_size,
             "state=%s listening=%s mode=%s result=%s backend=%s frames=%llu "
             "speech_frames=%llu speech_starts=%llu speech_ends=%llu dropped_bytes=%llu "
             "eos=%d utterance_samples=%llu utterance_truncated=%d stt=%s confidence=%d text=%s",
             stateName(d->state), d->listening ? "yes" : "no",
             listenModeName(d->listening ? d->listen_mode : POKI_LISTEN_NONE), d->listen_result,
             backend, (unsigned long long)st.frames, (unsigned long long)st.speech_frames,
             (unsigned long long)st.speech_starts, (unsigned long long)st.speech_ends,
             (unsigned long long)st.dropped_bytes, st.eos, (unsigned long long)st.utterance_samples,
             st.utterance_truncated, sttSessionStateName(d->last_stt_state), d->last_confidence,
             d->last_text);
}

static void onCapture(pokiEvLoop *loop, int fd, unsigned events, void *user);
static void onListenTimeout(pokiEvLoop *loop, int timer_id, void *user);

/* Complete a finished session on the main thread and hand the result to the
 * wake/command pipeline. Called either immediately from finishListening() or
 * later from onWorker() once the STT job has returned. */
static void completeListening(struct pokiDaemon *d, int mode, const char *result) {
    d->listening = 0;
    d->listen_mode = POKI_LISTEN_NONE;
    d->stt_pending = 0;
    snprintf(d->listen_result, sizeof(d->listen_result), "%s", result);
    pokiLogInfo("listen",
                "finished: mode=%s result=%s frames=%llu speech_frames=%llu speech_starts=%llu "
                "speech_ends=%llu dropped_bytes=%llu eos=%d",
                listenModeName(mode), result, (unsigned long long)d->last_stats.frames,
                (unsigned long long)d->last_stats.speech_frames,
                (unsigned long long)d->last_stats.speech_starts,
                (unsigned long long)d->last_stats.speech_ends,
                (unsigned long long)d->last_stats.dropped_bytes, d->last_stats.eos);
    onListenFinished(d, mode, result);
}

/* Stop and close the active capture (if any), keeping a stats snapshot so
 * LISTEN_STATUS can report how it ended. Speech utterances are copied and
 * queued to the STT worker; `listening` stays 1 until the transcript arrives
 * so CLI polling does not observe a half-finished session. Cancellation while
 * a job is in flight discards that job's result via `stt_job_id`. */
static void finishListening(struct pokiDaemon *d, const char *result) {
    pokiCaptureStats st;
    int rc = POKI_OK;
    int mode = POKI_LISTEN_NONE;

    if (!d->listening) return;
    mode = d->listen_mode;
    if (d->listen_timer >= 0) {
        rc = pokiEvLoopDelTimer(d->loop, d->listen_timer);
        (void)rc;
        d->listen_timer = -1;
    }
    if (d->capture_fd >= 0) {
        (void)pokiEvLoopDelFd(d->loop, d->capture_fd);
        d->capture_fd = -1;
    }
    if (d->capture != NULL) {
        rc = pokiCaptureStop(d->capture);
        if (rc != POKI_OK && rc != POKI_ESTATE)
            pokiLogWarn("listen", "capture stop failed: %s", pokiStrError(rc));

        /* Copy the utterance before freeing the capture object, then queue it
         * to the worker so model load/inference never blocks the event loop. */
        if (strcmp(result, "speech") == 0 && d->stt_model[0] != '\0' && d->worker != NULL) {
            size_t samples = 0;
            int truncated = 0;
            const int16_t *pcm = pokiCaptureUtterance(d->capture, &samples, &truncated);
            unsigned id = 0;

            if (pcm != NULL && samples > 0) {
                rc = pokiWorkerSubmitStt(d->worker, pcm, samples, mode, result, &id);
                if (rc == POKI_OK) {
                    d->stt_pending = 1;
                    d->stt_job_id = id;
                    d->last_stt_state = POKI_STT_SESSION_PENDING;
                    d->last_text[0] = '\0';
                    d->last_confidence = 0;
                    pokiCaptureGetStats(d->capture, &st);
                    d->last_stats = st;
                    pokiCaptureFree(d->capture);
                    d->capture = NULL;
                    snprintf(d->listen_result, sizeof(d->listen_result), "%s", result);
                    return;
                }
                pokiLogWarn("stt", "cannot queue transcription: %s", pokiStrError(rc));
                d->last_stt_state = POKI_STT_SESSION_ERROR;
            } else {
                d->last_stt_state = POKI_STT_SESSION_OK;
                d->last_confidence = 0;
                d->last_text[0] = '\0';
            }
        } else if (d->stt_model[0] != '\0') {
            d->last_stt_state = POKI_STT_SESSION_SKIPPED;
        }

        pokiCaptureGetStats(d->capture, &st);
        d->last_stats = st;
        pokiCaptureFree(d->capture);
        d->capture = NULL;
    }
    /* A cancelled session while STT was pending invalidates that job's result. */
    d->stt_pending = 0;
    completeListening(d, mode, result);
}

static void cancelWakeRearm(struct pokiDaemon *d) {
    if (d->wake_rearm_timer >= 0) {
        (void)pokiEvLoopDelTimer(d->loop, d->wake_rearm_timer);
        d->wake_rearm_timer = -1;
    }
}

/* Start one capture session. `mode` selects WAKE (no timeout, continuous),
 * COMMAND (bounded wait for a command after a bare wake word), or PTT. When
 * `resp` is non-NULL, errors are also written as stable IPC tokens. */
static int startCapture(struct pokiDaemon *d, int mode, int timeout_ms, pokiIpcFrame *resp) {
    pokiCaptureConfig cfg;
    pokiAudioFormat fmt;
    pokiCapture *cap = NULL;
    int cfd = -1;
    int tid = -1;
    int rc = POKI_OK;

    if (d->listening) {
        if (resp != NULL) replyError(resp, "busy");
        return POKI_EBUSY;
    }
    if (d->state == POKI_STATE_MUTED) {
        if (resp != NULL) replyError(resp, "muted");
        return POKI_ESTATE;
    }
    if (mode == POKI_LISTEN_WAKE && (d->stt_model[0] == '\0' || !d->wake_enabled))
        return POKI_ESTATE;
    cancelWakeRearm(d);

    pokiCaptureConfigInit(&cfg);
    cfg.backend = d->audio_backend;
    cfg.source = d->audio_device[0] != '\0' ? d->audio_device : NULL;
    fmt.sample_rate_hz = d->audio_rate_hz;
    fmt.channels = d->audio_channels;
    fmt.sample_format = (uint8_t)d->audio_format;
    fmt.reserved = 0;
    cfg.requested_format = &fmt;
    cfg.vad = &d->vad;
    cfg.ring_cap_bytes = d->audio_ring_bytes;
    cfg.utterance_max_samples = d->stt_model[0] != '\0' ? POKI_STT_MAX_SAMPLES : 0u;
    cfg.utterance_wait_for_speech = (mode == POKI_LISTEN_WAKE);

    rc = pokiCaptureCreate(&cfg, &cap);
    if (rc != POKI_OK) {
        pokiLogWarn("listen", "cannot open capture: %s", pokiStrError(rc));
        if (resp != NULL) replyError(resp, "audio_unavailable");
        return rc;
    }
    cfd = pokiCaptureFd(cap);
    if (cfd < 0 || pokiEvLoopAddFd(d->loop, cfd, POKI_EV_READ, onCapture, d) != POKI_OK) {
        pokiLogWarn("listen", "cannot register capture eventfd");
        pokiCaptureFree(cap);
        if (resp != NULL) replyError(resp, "capture_register");
        return POKI_EIO;
    }
    rc = pokiCaptureStart(cap);
    if (rc != POKI_OK) {
        pokiLogWarn("listen", "cannot start capture: %s", pokiStrError(rc));
        (void)pokiEvLoopDelFd(d->loop, cfd);
        pokiCaptureFree(cap);
        if (resp != NULL) replyError(resp, "capture_start");
        return rc;
    }
    if (timeout_ms > 0) {
        tid = pokiEvLoopAddTimer(d->loop, (uint64_t)timeout_ms, onListenTimeout, d);
        if (tid < 0) {
            pokiLogWarn("listen", "cannot arm listen timeout");
            rc = pokiCaptureStop(cap);
            if (rc != POKI_OK && rc != POKI_ESTATE)
                pokiLogWarn("listen", "capture stop failed: %s", pokiStrError(rc));
            (void)pokiEvLoopDelFd(d->loop, cfd);
            pokiCaptureFree(cap);
            if (resp != NULL) replyError(resp, "timeout_arm");
            return POKI_EIO;
        }
    }

    d->capture = cap;
    d->capture_fd = cfd;
    d->listen_timer = tid;
    d->listen_mode = mode;
    d->listening = 1;
    memset(&d->last_stats, 0, sizeof(d->last_stats));
    d->last_text[0] = '\0';
    d->last_confidence = 0;
    d->last_stt_state =
        d->stt_model[0] != '\0' ? POKI_STT_SESSION_PENDING : POKI_STT_SESSION_DISABLED;
    snprintf(d->last_backend, sizeof(d->last_backend), "%s", pokiCaptureBackendName(cap));
    snprintf(d->listen_result, sizeof(d->listen_result), "%s", "listening");
    pokiLogInfo("listen", "started (mode=%s backend=%s timeout_ms=%d)", listenModeName(mode),
                d->last_backend, timeout_ms);

    if (resp != NULL) {
        snprintf(resp->payload, sizeof(resp->payload), "listening");
        resp->payload_len = (uint32_t)strlen(resp->payload);
    }
    return POKI_OK;
}

/* Start push-to-talk for LISTEN_START. A preempting CLI session cancels an
 * idle wake capture first; an active command/PTT capture stays busy. */
static int startListening(struct pokiDaemon *d, pokiIpcFrame *resp) {
    if (d->listening && d->listen_mode == POKI_LISTEN_WAKE) finishListening(d, "cancelled");
    return startCapture(d, POKI_LISTEN_PTT, d->listen_timeout_ms, resp);
}

/* Rearm continuous wake capture when the feature is enabled and the daemon
 * is not muted or already capturing. Logs failures without crashing. */
static void maybeStartWake(struct pokiDaemon *d) {
    int rc = POKI_OK;

    if (!d->running || d->state == POKI_STATE_MUTED || !d->wake_enabled) return;
    if (d->stt_model[0] == '\0' || d->listening) return;
    rc = startCapture(d, POKI_LISTEN_WAKE, 0, NULL);
    if (rc != POKI_OK) pokiLogWarn("wake", "cannot arm wake capture: %s", pokiStrError(rc));
    else pokiLogInfo("wake", "listening for wake word '%s'", d->wake_word);
}

/* Append one allowlisted KEY=VALUE from the daemon environment into the
 * GUI spawn environment block. */
static void guiAppendEnv(char *storage, char **envp, size_t *count, const char *key) {
    const char *val = getenv(key);
    size_t need = 0;
    int n = 0;
    char *slot = storage + (*count * POKI_DAEMON_ENV_LEN);

    if (val == NULL || *count >= POKI_DAEMON_ENV_MAX) return;
    need = strlen(key) + 1u + strlen(val) + 1u;
    if (need > POKI_DAEMON_ENV_LEN) return;
    n = snprintf(slot, POKI_DAEMON_ENV_LEN, "%s=%s", key, val);
    if (n < 0 || (size_t)n >= POKI_DAEMON_ENV_LEN) return;
    envp[*count] = slot;
    (*count)++;
}

/* Return 1 if `path` is an absolute, executable regular file that is not
 * group/world writable. */
static int guiPathTrusted(const char *path) {
    struct stat st;

    if (path == NULL || path[0] != '/') return 0;
    if (stat(path, &st) != 0) return 0;
    if (!S_ISREG(st.st_mode)) return 0;
    if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) return 0;
    return access(path, X_OK) == 0;
}

/* Resolve the GUI binary: configured absolute path, or a fixed-directory
 * search for "poki-gui" (including the user's ~/.local/bin install). */
static int resolveGuiBinary(const struct pokiDaemon *d, char *out, size_t out_size) {
    static const char *const dirs[] = {"/usr/local/bin", "/usr/bin", "/bin",
                                       NULL /* Terminator. */};
    const char *home = getenv("HOME");
    size_t i = 0;
    int n = 0;

    if (out == NULL || out_size == 0) return POKI_EINVAL;
    out[0] = '\0';
    if (d->ui_binary[0] != '\0') {
        if (!guiPathTrusted(d->ui_binary)) return POKI_EINVAL;
        snprintf(out, out_size, "%s", d->ui_binary);
        return POKI_OK;
    }
    for (i = 0; dirs[i] != NULL; i++) {
        n = snprintf(out, out_size, "%s/poki-gui", dirs[i]);
        if (n < 0 || (size_t)n >= out_size) {
            out[0] = '\0';
            continue;
        }
        if (guiPathTrusted(out)) return POKI_OK;
    }
    if (home != NULL && home[0] == '/') {
        n = snprintf(out, out_size, "%s/.local/bin/poki-gui", home);
        if (n >= 0 && (size_t)n < out_size && guiPathTrusted(out)) return POKI_OK;
    }
    out[0] = '\0';
    return POKI_ENOTFOUND;
}

/* Lazily spawn poki-gui once per visible state when autostart is enabled.
 * The GUI is a same-user client that polls UI_STATE and keeps a floating
 * layer-shell card; if it is closed it is respawned on the next response. */
static void maybeStartGui(struct pokiDaemon *d) {
    char path[512];
    char env_storage[POKI_DAEMON_ENV_MAX * POKI_DAEMON_ENV_LEN];
    char *envp[POKI_DAEMON_ENV_MAX + 1u];
    char *argv[6];
    size_t envc = 0;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    sigset_t empty_mask;
    pid_t pid = -1;
    int prc = POKI_OK;

    if (!d->ui_autostart || d->gui_pid > 0) return;
    if (resolveGuiBinary(d, path, sizeof(path)) != POKI_OK) {
        if (!d->gui_resolve_warned) {
            pokiLogInfo("gui", "poki-gui not found; responses stay available via `poki ui`");
            d->gui_resolve_warned = 1;
        }
        return;
    }

    memset(env_storage, 0, sizeof(env_storage));
    guiAppendEnv(env_storage, envp, &envc, "WAYLAND_DISPLAY");
    guiAppendEnv(env_storage, envp, &envc, "DISPLAY");
    guiAppendEnv(env_storage, envp, &envc, "XDG_RUNTIME_DIR");
    guiAppendEnv(env_storage, envp, &envc, "XDG_SESSION_TYPE");
    guiAppendEnv(env_storage, envp, &envc, "XDG_CURRENT_DESKTOP");
    guiAppendEnv(env_storage, envp, &envc, "DBUS_SESSION_BUS_ADDRESS");
    guiAppendEnv(env_storage, envp, &envc, "HOME");
    guiAppendEnv(env_storage, envp, &envc, "LANG");
    guiAppendEnv(env_storage, envp, &envc, "LC_ALL");
    guiAppendEnv(env_storage, envp, &envc, "XDG_CONFIG_HOME");
    guiAppendEnv(env_storage, envp, &envc, "XDG_DATA_HOME");
    guiAppendEnv(env_storage, envp, &envc, "GDK_BACKEND");
    guiAppendEnv(env_storage, envp, &envc, "PATH");
    envp[envc] = NULL;

    /* posix_spawn's argv type is char *const[]; the literal flags are never
     * modified, so cast away const on these borrowed strings. */
    argv[0] = path;
    argv[1] = (char *)"--socket";
    argv[2] = d->socket_path;
    argv[3] = (char *)"--exit-on-disconnect";
    argv[4] = NULL;
    argv[5] = NULL;

    prc = posix_spawn_file_actions_init(&actions);
    if (prc != 0) return;
    prc = posix_spawnattr_init(&attr);
    if (prc != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return;
    }
    if (posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) != 0 ||
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) != 0 ||
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) != 0) {
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        return;
    }
    sigemptyset(&empty_mask);
    if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK) != 0 ||
        posix_spawnattr_setsigmask(&attr, &empty_mask) != 0) {
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        return;
    }
    prc = posix_spawn(&pid, path, &actions, &attr, argv, envp);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (prc != 0) {
        pokiLogWarn("gui", "cannot start poki-gui: %s", strerror(prc));
        return;
    }
    d->gui_pid = pid;
    pokiLogDebug("gui", "started poki-gui pid=%ld", (long)pid);
}

/* Cancel a pending UI auto-hide timer (if armed). */
static void cancelUiHide(struct pokiDaemon *d) {
    if (d->ui_hide_timer >= 0) {
        (void)pokiEvLoopDelTimer(d->loop, d->ui_hide_timer);
        d->ui_hide_timer = -1;
    }
}

/* One-shot timer callback: clear the card after a reply/error has been shown. */
static void onUiHide(pokiEvLoop *loop, int timer_id, void *user) {
    struct pokiDaemon *d = (struct pokiDaemon *)user;
    (void)loop;
    (void)timer_id;

    d->ui_hide_timer = -1;
    daemonUiSet(d, POKI_UI_MODE_HIDDEN, NULL);
}

/* Publish one sanitized UI snapshot, cancel any pending hide, and arm a hide
 * timer after replies/errors. Starts the GUI on the first visible state. */
static void daemonUiSet(struct pokiDaemon *d, int mode, const char *text) {
    int rc = POKI_OK;

    cancelUiHide(d);
    rc = pokiUiStateSet(&d->ui, mode, text);
    if (rc != POKI_OK) pokiLogWarn("ui", "cannot update UI state: %s", pokiStrError(rc));
    if ((mode == POKI_UI_MODE_REPLY || mode == POKI_UI_MODE_ERROR) && d->ui_hide_ms > 0) {
        d->ui_hide_timer = pokiEvLoopAddTimer(d->loop, (uint64_t)d->ui_hide_ms, onUiHide, d);
        if (d->ui_hide_timer < 0) pokiLogWarn("ui", "cannot arm UI hide timer");
    }
    if (mode != POKI_UI_MODE_HIDDEN) maybeStartGui(d);
}

/* One-shot timer callback: resume wake listening after a PTT session gives
 * the CLI enough time to read listening=no and the final transcript. */
static void onWakeRearm(pokiEvLoop *loop, int timer_id, void *user) {
    struct pokiDaemon *d = (struct pokiDaemon *)user;
    (void)loop;
    (void)timer_id;

    d->wake_rearm_timer = -1;
    maybeStartWake(d);
}

/* Schedule a deferred wake capture rearm after a manual PTT session. */
static void scheduleWakeRearm(struct pokiDaemon *d) {
    if (!d->running || d->state == POKI_STATE_MUTED || !d->wake_enabled) return;
    if (d->stt_model[0] == '\0' || d->listening) return;
    cancelWakeRearm(d);
    d->wake_rearm_timer = pokiEvLoopAddTimer(d->loop, POKI_DAEMON_WAKE_REARM_MS, onWakeRearm, d);
    if (d->wake_rearm_timer < 0) pokiLogWarn("wake", "cannot arm wake rearm timer");
}

/* Execute one spoken command (already wake-stripped). Deterministic intents
 * go to pokiActionExecute(); anything else goes to the opt-in LLM path and
 * its sanitized reply is published to the GUI state. When `rearm_wake` is 1,
 * wake capture is restarted right away; PTT passes 0 so the CLI can read
 * listening=no and the final snapshot before wake resumes. */
static void processCommand(struct pokiDaemon *d, const char *text, int rearm_wake) {
    char clean[POKI_STT_TEXT_MAX];
    char norm[POKI_STT_TEXT_MAX];
    char reply[POKI_LLM_REPLY_MAX];
    pokiIntent intent;
    int rc = POKI_OK;

    if (text == NULL) return;
    rc = pokiTextSanitize(text, strlen(text), clean, sizeof(clean), 0);
    if (rc != POKI_OK && rc != POKI_EFULL) {
        daemonUiSet(d, POKI_UI_MODE_ERROR, "Testo non valido.");
        if (rearm_wake) maybeStartWake(d);
        return;
    }
    clean[sizeof(clean) - 1u] = '\0';
    rc = pokiTextNormalize(clean, norm, sizeof(norm));
    if (rc != POKI_OK || norm[0] == '\0') {
        daemonUiSet(d, POKI_UI_MODE_ERROR, "Non ho capito il comando.");
        if (rearm_wake) maybeStartWake(d);
        return;
    }
    pokiLogDebug("intent", "command text: %s", clean);

    rc = pokiIntentParse(norm, &intent);
    if (rc == POKI_OK && intent.kind != POKI_INTENT_NONE) {
        pokiLogInfo("action", "executing %s", pokiIntentName(intent.kind));
        reply[0] = '\0';
        rc = pokiActionExecute(&intent, NULL, reply, sizeof(reply));
        if (rc == POKI_OK) daemonUiSet(d, POKI_UI_MODE_REPLY, reply[0] != '\0' ? reply : "Fatto.");
        else
            daemonUiSet(d, POKI_UI_MODE_ERROR,
                        reply[0] != '\0' ? reply : "Non riesco a eseguire il comando.");
        if (rearm_wake) maybeStartWake(d);
        return;
    }

    if (!d->llm_enabled) {
        daemonUiSet(d, POKI_UI_MODE_ERROR,
                    "Comando non riconosciuto. Abilita llm.enabled per le domande libere.");
        if (rearm_wake) maybeStartWake(d);
        return;
    }

    {
        pokiLlmRequest req;
        unsigned id = 0;

        daemonUiSet(d, POKI_UI_MODE_THINKING, "Sto pensando...");
        memset(&req, 0, sizeof(req));
        req.provider = d->llm_provider;
        req.model = d->llm_model;
        req.base_url = d->llm_base_url[0] != '\0' ? d->llm_base_url : NULL;
        req.system_prompt = d->llm_system_prompt[0] != '\0' ? d->llm_system_prompt : NULL;
        req.prompt = clean;
        req.max_tokens = d->llm_max_tokens;
        req.timeout_ms = d->llm_timeout_ms;
        req.cancel = NULL;
        rc = pokiWorkerSubmitLlm(d->worker, &req, rearm_wake, "llm", &id);
        if (rc != POKI_OK) {
            pokiLogWarn("llm", "cannot queue LLM request: %s", pokiStrError(rc));
            daemonUiSet(d, POKI_UI_MODE_ERROR, "Errore del servizio LLM.");
            if (rearm_wake) maybeStartWake(d);
        }
    }
}

/* Publish an LLM worker result to the UI and rearm wake capture when the
 * originating command asked for it. Runs on the main thread only. */
static void onLlmResult(struct pokiDaemon *d, const pokiWorkerResult *res) {
    int rc = res->status;

    if (rc == POKI_OK) {
        daemonUiSet(d, POKI_UI_MODE_REPLY, res->text);
    } else if (rc == POKI_EPERM) {
        pokiLogWarn("llm", "provider '%s' is not configured", d->llm_provider);
        daemonUiSet(d, POKI_UI_MODE_ERROR,
                    "Credenziali LLM mancanti: usa `poki auth set` oppure avvia un servizio "
                    "locale.");
    } else if (rc == POKI_ETIMEOUT) {
        pokiLogWarn("llm", "provider '%s' timed out", d->llm_provider);
        daemonUiSet(d, POKI_UI_MODE_ERROR, "Il servizio LLM non risponde in tempo.");
    } else if (rc == POKI_EPARSE) {
        pokiLogWarn("llm", "provider '%s' returned an invalid reply", d->llm_provider);
        daemonUiSet(d, POKI_UI_MODE_ERROR, "Risposta LLM non valida.");
    } else {
        pokiLogWarn("llm", "provider '%s' request failed: %s", d->llm_provider, pokiStrError(rc));
        daemonUiSet(d, POKI_UI_MODE_ERROR, "Errore del servizio LLM.");
    }
    if (res->mode) maybeStartWake(d);
}

/* Continue the wake pipeline after a capture session ends:
 *   WAKE + wake word + rest  -> process command directly
 *   WAKE + bare wake word    -> arm bounded COMMAND capture + UI listening
 *   WAKE + anything else     -> rearm WAKE
 *   COMMAND + transcript     -> process command, then rearm WAKE
 *   COMMAND + silent/timeout -> hide UI, rearm WAKE
 *   PTT + transcript         -> strip optional wake word, process command,
 *                               defer wake rearm so `poki listen` reads status
 * Cancelled sessions (mute, shutdown, PTT preemption) never rearm. */
static void onListenFinished(struct pokiDaemon *d, int mode, const char *result) {
    int cancelled = strcmp(result, "cancelled") == 0;

    if (mode == POKI_LISTEN_NONE) return;

    if (mode == POKI_LISTEN_PTT) {
        if (strcmp(result, "speech") == 0 && d->last_stt_state == POKI_STT_SESSION_OK) {
            if (d->last_text[0] != '\0') {
                char norm[POKI_STT_TEXT_MAX];
                char rest[POKI_STT_TEXT_MAX];
                const char *cmd = d->last_text;

                if (pokiTextNormalize(d->last_text, norm, sizeof(norm)) == POKI_OK &&
                    pokiIntentMatchWake(norm, d->wake_word, rest, sizeof(rest)) == 1 &&
                    rest[0] != '\0') {
                    cmd = rest;
                }
                processCommand(d, cmd, 0);
            } else {
                pokiLogInfo("stt", "empty transcript (confidence=%d min=%d)", d->last_confidence,
                            d->stt_min_confidence);
                daemonUiSet(d, POKI_UI_MODE_ERROR, "Non ho sentito bene, riprova.");
            }
        }
        if (!cancelled) scheduleWakeRearm(d);
        return;
    }

    if (mode == POKI_LISTEN_WAKE) {
        char norm[POKI_STT_TEXT_MAX];
        char rest[POKI_STT_TEXT_MAX];
        int matched = 0;

        if (strcmp(result, "speech") == 0 && d->last_stt_state == POKI_STT_SESSION_OK) {
            if (d->last_text[0] == '\0') {
                pokiLogInfo("stt", "empty transcript (confidence=%d min=%d)", d->last_confidence,
                            d->stt_min_confidence);
            } else if (pokiTextNormalize(d->last_text, norm, sizeof(norm)) == POKI_OK) {
                matched = pokiIntentMatchWake(norm, d->wake_word, rest, sizeof(rest));
            }
        }
        if (matched == 1) {
            pokiLogInfo("wake", "wake word detected");
            if (rest[0] != '\0') {
                processCommand(d, rest, 1);
                return;
            }
            daemonUiSet(d, POKI_UI_MODE_LISTENING, "Dimmi pure.");
            if (!d->running || d->state == POKI_STATE_MUTED) return;
            if (startCapture(d, POKI_LISTEN_COMMAND, d->wake_command_timeout_ms, NULL) != POKI_OK) {
                daemonUiSet(d, POKI_UI_MODE_ERROR, "Non riesco ad aprire il microfono.");
                return;
            }
            return;
        }
        if (!cancelled) maybeStartWake(d);
        return;
    }

    if (mode == POKI_LISTEN_COMMAND) {
        if (strcmp(result, "speech") == 0 && d->last_stt_state == POKI_STT_SESSION_OK &&
            d->last_text[0] != '\0') {
            processCommand(d, d->last_text, 1);
            return;
        }
        daemonUiSet(d, POKI_UI_MODE_HIDDEN, NULL);
        if (!cancelled) maybeStartWake(d);
    }
}

/* Apply the transcript returned by the worker to the paused session and
 * resume the wake/command pipeline. Stale results from cancelled sessions are
 * ignored by matching `stt_job_id`. */
static void onSttResult(struct pokiDaemon *d, const pokiWorkerResult *res) {
    if (!d->stt_pending || res->id != d->stt_job_id) return;
    d->stt_pending = 0;
    d->last_text[0] = '\0';
    d->last_confidence = 0;
    if (res->status == POKI_OK) {
        snprintf(d->last_text, sizeof(d->last_text), "%s", res->text);
        d->last_confidence = res->confidence;
        d->last_stt_state = POKI_STT_SESSION_OK;
        pokiLogDebug("stt", "transcript: %s", d->last_text);
    } else {
        d->last_stt_state = POKI_STT_SESSION_ERROR;
    }
    completeListening(d, res->mode, res->tag);
}

/* Event-loop callback for worker completions. Drain the eventfd first so the
 * level-triggered epoll registration clears, then pop every ready job. */
static void onWorker(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    struct pokiDaemon *d = (struct pokiDaemon *)user;
    pokiWorkerResult res;
    uint64_t val = 0;
    ssize_t n = 0;
    int pr = 0;
    (void)loop;
    (void)events;

    for (;;) {
        n = read(fd, &val, sizeof(val));
        if (n == (ssize_t)sizeof(val) || (n < 0 && errno == EAGAIN)) break;
        if (n < 0 && errno == EINTR) continue;
        pokiLogWarn("worker", "result eventfd read failed");
        return;
    }
    while ((pr = pokiWorkerPoll(d->worker, &res)) == 1) {
        if (res.kind == POKI_WORKER_STT) onSttResult(d, &res);
        else if (res.kind == POKI_WORKER_LLM) onLlmResult(d, &res);
    }
    if (pr < 0) pokiLogWarn("worker", "poll failed: %s", pokiStrError(pr));
}

/* Handle capture eventfd wakeups: drain all ready audio, update VAD, and
 * finish the session on speech end or end of stream. */
static void onCapture(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    struct pokiDaemon *d = (struct pokiDaemon *)user;
    unsigned cap_events = 0;
    pokiCaptureStats st;
    int rc = POKI_OK;
    (void)loop;
    (void)fd;
    (void)events;

    if (!d->listening || d->capture == NULL) return;
    rc = pokiCaptureDrain(d->capture, &cap_events);
    if (rc != POKI_OK) {
        pokiLogWarn("listen", "capture drain failed: %s", pokiStrError(rc));
        finishListening(d, "error");
        return;
    }
    if (cap_events & POKI_CAPTURE_EVENT_SPEECH_START) pokiLogInfo("listen", "speech started");
    if (cap_events & POKI_CAPTURE_EVENT_SPEECH_END) {
        pokiLogInfo("listen", "speech ended");
        finishListening(d, "speech");
        return;
    }
    if (cap_events & POKI_CAPTURE_EVENT_EOS) {
        pokiCaptureGetStats(d->capture, &st);
        finishListening(d, st.speech_detected ? "speech" : "no_speech");
    }
}

/* One-shot timer callback: the session ran out of time. The event loop
 * removes the timer after this callback, so clear our id first. */
static void onListenTimeout(pokiEvLoop *loop, int timer_id, void *user) {
    struct pokiDaemon *d = (struct pokiDaemon *)user;
    (void)loop;
    (void)timer_id;

    if (!d->listening) return;
    d->listen_timer = -1;
    finishListening(d, "timeout");
}

/* =============================================================================
 * IPC handling
 * ==========================================================================*/

/* Dispatch one decoded IPC request frame and populate `*resp`.
 *
 * Arguments:  d is daemon context; req is received frame; resp receives reply.
 * Returns:    POKI_OK for known commands, or POKI_EINVAL for unknown opcodes. */
static int handleCommand(struct pokiDaemon *d, const pokiIpcFrame *req, pokiIpcFrame *resp) {
    memset(resp, 0, sizeof(*resp));
    resp->ver = POKI_IPC_VERSION;
    resp->cmd = req->cmd;
    switch (req->cmd) {
        case POKI_IPC_CMD_PING:
            snprintf(resp->payload, sizeof(resp->payload), "pong");
            resp->payload_len = 4;
            return POKI_OK;
        case POKI_IPC_CMD_STATUS:
        case POKI_IPC_CMD_LISTEN_STATUS:
            fillListenStatus(d, resp->payload, sizeof(resp->payload));
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        case POKI_IPC_CMD_MUTE:
            cancelWakeRearm(d);
            if (d->listening) finishListening(d, "cancelled");
            (void)daemonTransition(d, POKI_EVENT_MUTE);
            daemonUiSet(d, POKI_UI_MODE_HIDDEN, NULL);
            snprintf(resp->payload, sizeof(resp->payload), "state=%s", stateName(d->state));
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        case POKI_IPC_CMD_UNMUTE:
            (void)daemonTransition(d, POKI_EVENT_UNMUTE);
            maybeStartWake(d);
            snprintf(resp->payload, sizeof(resp->payload), "state=%s", stateName(d->state));
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        case POKI_IPC_CMD_LISTEN_START:
            return startListening(d, resp);
        case POKI_IPC_CMD_LISTEN_STOP:
            if (d->listening) {
                finishListening(d, "cancelled");
                snprintf(resp->payload, sizeof(resp->payload), "result=cancelled");
            } else {
                snprintf(resp->payload, sizeof(resp->payload), "result=%s", d->listen_result);
            }
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        case POKI_IPC_CMD_UI_STATE:
            if (pokiUiStateFormat(&d->ui, resp->payload, sizeof(resp->payload)) != POKI_OK) {
                replyError(resp, "ui_state_unavailable");
                return POKI_EIO;
            }
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        case POKI_IPC_CMD_SHUTDOWN:
            cancelWakeRearm(d);
            if (d->listening) finishListening(d, "cancelled");
            (void)daemonTransition(d, POKI_EVENT_SHUTDOWN);
            snprintf(resp->payload, sizeof(resp->payload), "stopping");
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        default:
            snprintf(resp->payload, sizeof(resp->payload), "error=unknown_command");
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_EINVAL;
    }
}

/* Event-loop callback: read one IPC frame, execute it, reply, and close fd.
 *
 * Each CLI invocation opens a short-lived connection for one request/response
 * exchange. If the command requested shutdown, stops the event loop.
 *
 * Arguments:  loop, events unused; fd is client socket; user is pokiDaemon*. */
static void onClient(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    struct pokiDaemon *d = (struct pokiDaemon *)user;
    pokiIpcFrame req;
    pokiIpcFrame resp;
    int rc = POKI_OK;
    (void)loop;
    (void)events;
    rc = pokiIpcRecvFrame(fd, &req);
    if (rc != POKI_OK) {
        pokiEvLoopDelFd(d->loop, fd);
        close(fd);
        return;
    }
    (void)handleCommand(d, &req, &resp);
    {
        int src = pokiIpcSendFrame(fd, resp.cmd, resp.payload, resp.payload_len);
        (void)src;
    }
    pokiEvLoopDelFd(d->loop, fd);
    close(fd);
    if (!d->running) pokiEvLoopStop(d->loop);
}

/* Event-loop callback: accept one same-UID client and register onClient().
 *
 * Arguments:  loop, events unused; fd is listening socket; user is pokiDaemon*. */
static void onAccept(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    struct pokiDaemon *d = (struct pokiDaemon *)user;
    int cfd = -1;
    int rc = POKI_OK;
    (void)loop;
    (void)events;
    rc = pokiIpcAccept(fd, d->uid, &cfd);
    if (rc != POKI_OK) return;
    if (pokiEvLoopAddFd(d->loop, cfd, POKI_EV_READ, onClient, d) != POKI_OK) {
        close(cfd);
        return;
    }
}

/* Event-loop callback: consume signalfd records for SIGINT/TERM/HUP/CHLD.
 *
 * Arguments:  loop is event loop to stop on SIGINT/SIGTERM; fd is signalfd;
 *             events unused; user is pokiDaemon*. */
static void onSignal(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    struct pokiDaemon *d = (struct pokiDaemon *)user;
    struct signalfd_siginfo si;
    ssize_t n = 0;
    (void)events;
    n = read(fd, &si, sizeof(si));
    if (n != (ssize_t)sizeof(si)) return;
    if (si.ssi_signo == SIGINT || si.ssi_signo == SIGTERM) {
        pokiLogInfo("daemon", "signal %d received, shutting down", (int)si.ssi_signo);
        d->running = 0;
        pokiEvLoopStop(loop);
    } else if (si.ssi_signo == SIGHUP) {
        pokiLogInfo("daemon", "SIGHUP received (reload not implemented yet)");
    } else if (si.ssi_signo == SIGCHLD) {
        for (;;) {
            int status = 0;
            pid_t w = waitpid(-1, &status, WNOHANG);
            if (w <= 0) break;
            if (w == d->gui_pid) {
                if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
                    pokiLogDebug("gui", "poki-gui exited cleanly");
                else pokiLogWarn("gui", "poki-gui exited unexpectedly (status=%d)", status);
                d->gui_pid = 0;
            }
        }
    }
}

/* =============================================================================
 * Entry point
 * ==========================================================================*/

/* Parse CLI flags, harden the process, bind IPC, and run the main event loop.
 *
 * Returns:    0 on clean shutdown, 1 on runtime error, 2 on bad CLI usage. */
int main(int argc, char **argv) {
    struct pokiDaemon d;
    int i = 1;
    int allow_root = 0;
    const char *config_path = NULL;
    int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGCHLD};
    int sfd = -1;

    memset(&d, 0, sizeof(d));
    d.listen_fd = -1;
    d.capture_fd = -1;
    d.worker_fd = -1;
    d.listen_timer = -1;
    d.wake_rearm_timer = -1;
    d.ui_hide_timer = -1;
    pokiUiStateInit(&d.ui);
    d.state = POKI_STATE_IDLE;
    d.running = 1;
    d.uid = getuid();
    d.last_stt_state = POKI_STT_SESSION_DISABLED;
    snprintf(d.listen_result, sizeof(d.listen_result), "%s", "idle");
    pokiConfigInit(&d.cfg);

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0) {
            printf("pokid %s\n", pokiVersion());
            return 0;
        }
        if (strcmp(argv[i], "--allow-root") == 0) {
            allow_root = 1;
            continue;
        }
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_path = argv[++i];
            continue;
        }
        fprintf(stderr, "pokid: unknown option: %s\n", argv[i]);
        return 2;
    }

    if (refuseRoot(allow_root) != POKI_OK) return 1;
    hardenProcess();

    if (config_path != NULL) {
        int rc = pokiConfigLoad(&d.cfg, config_path);
        if (rc != POKI_OK) return 1;
        snprintf(d.config_path, sizeof(d.config_path), "%s", config_path);
    } else {
        int rc = loadDefaultConfig(&d);
        if (rc != POKI_OK && rc != POKI_ENOTFOUND) return 1;
    }
    if (loadListenConfig(&d) != POKI_OK) return 1;
    if (d.ui_binary[0] != '\0') {
        char resolved[512];
        if (resolveGuiBinary(&d, resolved, sizeof(resolved)) != POKI_OK) {
            fprintf(stderr,
                    "pokid: invalid config ui.binary (must be an absolute executable file not "
                    "writable by group/others)\n");
            return 1;
        }
    }

    {
        const char *runtime = getenv("XDG_RUNTIME_DIR");
        if (runtime == NULL || runtime[0] == '\0') runtime = "/tmp";
        snprintf(d.socket_path, sizeof(d.socket_path), "%s/poki/pokid.sock", runtime);
    }
    if (pokiIpcListen(d.socket_path, d.uid, &d.listen_fd) != POKI_OK) {
        fprintf(stderr, "pokid: failed to listen on %s: %s\n", d.socket_path, strerror(errno));
        return 1;
    }

    d.loop = pokiEvLoopCreate();
    if (d.loop == NULL) {
        fprintf(stderr, "pokid: failed to create event loop\n");
        return 1;
    }
    if (pokiEvLoopAddFd(d.loop, d.listen_fd, POKI_EV_READ, onAccept, &d) != POKI_OK) {
        fprintf(stderr, "pokid: failed to add listen fd\n");
        return 1;
    }
    sfd = pokiEvLoopCreateSignalFd(signals, 4);
    if (sfd >= 0) {
        if (pokiEvLoopAddFd(d.loop, sfd, POKI_EV_READ, onSignal, &d) != POKI_OK) {
            close(sfd);
            sfd = -1;
        }
    } else {
        pokiLogWarn("daemon", "signalfd setup failed; signals may not be handled cleanly");
    }

    {
        pokiWorkerConfig wcfg;
        pokiSttConfig scfg;
        memset(&wcfg, 0, sizeof(wcfg));
        pokiSttConfigInit(&scfg);
        scfg.min_confidence = d.stt_min_confidence;
        snprintf(scfg.language, sizeof(scfg.language), "%s", d.stt_language);
        wcfg.stt_engine = d.stt_engine;
        wcfg.stt_model = d.stt_model;
        wcfg.stt_cfg = &scfg;
        d.worker = pokiWorkerCreate(&wcfg);
        if (d.worker == NULL) {
            fprintf(stderr, "pokid: failed to start STT/LLM worker thread\n");
            return 1;
        }
        d.worker_fd = pokiWorkerFd(d.worker);
        if (pokiEvLoopAddFd(d.loop, d.worker_fd, POKI_EV_READ, onWorker, &d) != POKI_OK) {
            fprintf(stderr, "pokid: failed to register worker fd\n");
            return 1;
        }
    }

    maybeStartWake(&d);
    pokiLogInfo("daemon", "pokid %s ready (state=%s socket=%s)", pokiVersion(), stateName(d.state),
                d.socket_path);
    sdNotifyReady();
    {
        int lrc = pokiEvLoopRun(d.loop);
        (void)lrc;
    }
    sdNotifyStopping();
    pokiLogInfo("daemon", "shutting down");
    if (d.listening) finishListening(&d, "cancelled");
    cancelWakeRearm(&d);
    cancelUiHide(&d);
    if (d.gui_pid > 0) (void)kill(d.gui_pid, SIGTERM);

    pokiWorkerFree(d.worker);
    d.worker = NULL;
    if (sfd >= 0) close(sfd);
    if (d.listen_fd >= 0) close(d.listen_fd);
    unlink(d.socket_path);
    pokiEvLoopFree(d.loop);
    return 0;
}
