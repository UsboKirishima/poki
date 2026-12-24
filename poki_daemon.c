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
 */

#include "poki_audio.h"
#include "poki_capture.h"
#include "poki_common.h"
#include "poki_config.h"
#include "poki_evloop.h"
#include "poki_ipc.h"
#include "poki_log.h"
#include "poki_mem.h"
#include "poki_state.h"
#include "poki_stt.h"
#include "poki_vad.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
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
    pokiStt *stt;                             /* Lazy engine, NULL until used. */

    /* Active listen session (at most one at a time). */
    pokiCapture *capture;   /* Non-NULL while a session is active. */
    int capture_fd;         /* Registered capture eventfd, or -1. */
    int listen_timer;       /* One-shot timeout timer id, or -1. */
    int listening;          /* 1 between LISTEN_START and finish. */
    char listen_result[32]; /* "idle", "listening", "speech", ... */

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
    return POKI_OK;
}

/* Print command-line usage instructions to stdout.
 *
 * Arguments:  prog is argv[0] executable name. */
static void usage(const char *prog) {
    printf("Usage: %s [--help] [--version] [--config PATH] [--allow-root]\n", prog);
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

/* Create the configured STT engine on first use. The model is never loaded
 * while pokid sits idle, matching the lazy-model startup rule. Model loading
 * and Whisper inference can take seconds and currently run on the main loop;
 * a dedicated worker thread is planned. */
static int daemonEnsureStt(struct pokiDaemon *d) {
    pokiSttConfig cfg;
    int rc = POKI_OK;

    if (d->stt != NULL) return POKI_OK;
    pokiSttConfigInit(&cfg);
    cfg.min_confidence = d->stt_min_confidence;
    snprintf(cfg.language, sizeof(cfg.language), "%s", d->stt_language);
    rc = pokiSttCreate(d->stt_engine, d->stt_model, &cfg, &d->stt);
    if (rc != POKI_OK) {
        pokiLogWarn("stt", "cannot load model '%s' with engine '%s': %s", d->stt_model,
                    d->stt_engine, pokiStrError(rc));
        d->stt = NULL;
    }
    return rc;
}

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
             "state=%s listening=%s result=%s backend=%s frames=%llu speech_frames=%llu "
             "speech_starts=%llu speech_ends=%llu dropped_bytes=%llu eos=%d "
             "utterance_samples=%llu utterance_truncated=%d stt=%s confidence=%d text=%s",
             stateName(d->state), d->listening ? "yes" : "no", d->listen_result, backend,
             (unsigned long long)st.frames, (unsigned long long)st.speech_frames,
             (unsigned long long)st.speech_starts, (unsigned long long)st.speech_ends,
             (unsigned long long)st.dropped_bytes, st.eos, (unsigned long long)st.utterance_samples,
             st.utterance_truncated, sttSessionStateName(d->last_stt_state), d->last_confidence,
             d->last_text);
}

static void onCapture(pokiEvLoop *loop, int fd, unsigned events, void *user);
static void onListenTimeout(pokiEvLoop *loop, int timer_id, void *user);

/* Stop and close the active session (if any), keeping a stats snapshot so
 * LISTEN_STATUS can report how it ended. Safe to call when not listening. */
static void finishListening(struct pokiDaemon *d, const char *result) {
    pokiCaptureStats st;
    int rc = POKI_OK;

    if (!d->listening) return;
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

        /* Transcribe before freeing the capture object because the utterance
         * buffer is owned by it. The transcript is only logged at DEBUG. */
        if (strcmp(result, "speech") == 0 && d->stt_model[0] != '\0') {
            size_t samples = 0;
            int truncated = 0;
            const int16_t *pcm = pokiCaptureUtterance(d->capture, &samples, &truncated);
            if (daemonEnsureStt(d) != POKI_OK) {
                d->last_stt_state = POKI_STT_SESSION_ERROR;
            } else if (pcm != NULL && samples > 0) {
                char text[POKI_STT_TEXT_MAX];
                int confidence = 0;
                int trc = pokiSttTranscribe(d->stt, pcm, samples, text, sizeof(text), &confidence);
                if (trc != POKI_OK) {
                    pokiLogWarn("stt", "transcription failed: %s", pokiStrError(trc));
                    d->last_stt_state = POKI_STT_SESSION_ERROR;
                } else {
                    snprintf(d->last_text, sizeof(d->last_text), "%s", text);
                    d->last_confidence = confidence;
                    d->last_stt_state = POKI_STT_SESSION_OK;
                    pokiLogInfo("stt", "transcribed %zu samples (confidence=%d, truncated=%d)",
                                samples, confidence, truncated);
                    pokiLogDebug("stt", "transcript: %s", d->last_text);
                }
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
    d->listening = 0;
    snprintf(d->listen_result, sizeof(d->listen_result), "%s", result);
    pokiLogInfo("listen",
                "finished: result=%s frames=%llu speech_frames=%llu speech_starts=%llu "
                "speech_ends=%llu dropped_bytes=%llu eos=%d",
                result, (unsigned long long)d->last_stats.frames,
                (unsigned long long)d->last_stats.speech_frames,
                (unsigned long long)d->last_stats.speech_starts,
                (unsigned long long)d->last_stats.speech_ends,
                (unsigned long long)d->last_stats.dropped_bytes, d->last_stats.eos);
}

/* Start a capture session for LISTEN_START. Rejects muted/busy states and
 * backend errors with stable error tokens in the reply. */
static int startListening(struct pokiDaemon *d, pokiIpcFrame *resp) {
    pokiCaptureConfig cfg;
    pokiAudioFormat fmt;
    pokiCapture *cap = NULL;
    int cfd = -1;
    int tid = -1;
    int rc = POKI_OK;

    if (d->listening) {
        replyError(resp, "busy");
        return POKI_EBUSY;
    }
    if (d->state == POKI_STATE_MUTED) {
        replyError(resp, "muted");
        return POKI_ESTATE;
    }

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

    rc = pokiCaptureCreate(&cfg, &cap);
    if (rc != POKI_OK) {
        pokiLogWarn("listen", "cannot open capture: %s", pokiStrError(rc));
        replyError(resp, "audio_unavailable");
        return rc;
    }
    cfd = pokiCaptureFd(cap);
    if (cfd < 0 || pokiEvLoopAddFd(d->loop, cfd, POKI_EV_READ, onCapture, d) != POKI_OK) {
        pokiLogWarn("listen", "cannot register capture eventfd");
        pokiCaptureFree(cap);
        replyError(resp, "capture_register");
        return POKI_EIO;
    }
    rc = pokiCaptureStart(cap);
    if (rc != POKI_OK) {
        pokiLogWarn("listen", "cannot start capture: %s", pokiStrError(rc));
        (void)pokiEvLoopDelFd(d->loop, cfd);
        pokiCaptureFree(cap);
        replyError(resp, "capture_start");
        return rc;
    }
    tid = pokiEvLoopAddTimer(d->loop, (uint64_t)d->listen_timeout_ms, onListenTimeout, d);
    if (tid < 0) {
        pokiLogWarn("listen", "cannot arm listen timeout");
        rc = pokiCaptureStop(cap);
        if (rc != POKI_OK && rc != POKI_ESTATE)
            pokiLogWarn("listen", "capture stop failed: %s", pokiStrError(rc));
        (void)pokiEvLoopDelFd(d->loop, cfd);
        pokiCaptureFree(cap);
        replyError(resp, "timeout_arm");
        return POKI_EIO;
    }

    d->capture = cap;
    d->capture_fd = cfd;
    d->listen_timer = tid;
    d->listening = 1;
    memset(&d->last_stats, 0, sizeof(d->last_stats));
    d->last_text[0] = '\0';
    d->last_confidence = 0;
    d->last_stt_state =
        d->stt_model[0] != '\0' ? POKI_STT_SESSION_PENDING : POKI_STT_SESSION_DISABLED;
    snprintf(d->last_backend, sizeof(d->last_backend), "%s", pokiCaptureBackendName(cap));
    snprintf(d->listen_result, sizeof(d->listen_result), "%s", "listening");
    pokiLogInfo("listen", "started (backend=%s timeout_ms=%d)", d->last_backend,
                d->listen_timeout_ms);

    snprintf(resp->payload, sizeof(resp->payload), "listening");
    resp->payload_len = (uint32_t)strlen(resp->payload);
    return POKI_OK;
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
            if (d->listening) finishListening(d, "cancelled");
            (void)daemonTransition(d, POKI_EVENT_MUTE);
            snprintf(resp->payload, sizeof(resp->payload), "state=%s", stateName(d->state));
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        case POKI_IPC_CMD_UNMUTE:
            (void)daemonTransition(d, POKI_EVENT_UNMUTE);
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
        case POKI_IPC_CMD_SHUTDOWN:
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
        /* reap children in future; for now just acknowledge */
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
    d.listen_timer = -1;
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
    }
    if (loadListenConfig(&d) != POKI_OK) return 1;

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

    pokiSttFree(d.stt);
    if (sfd >= 0) close(sfd);
    if (d.listen_fd >= 0) close(d.listen_fd);
    unlink(d.socket_path);
    pokiEvLoopFree(d.loop);
    return 0;
}
