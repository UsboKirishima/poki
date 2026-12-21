/* poki_daemon.c - pokid daemon entry point.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * pokid is the local daemon. Phase 1 implements startup hardening, config
 * loading, a small IPC server (Unix socket), and the initial state machine
 * with only IDLE and MUTED states.
 *
 * Startup order (Phase 1, per AGENTS/phase request):
 *   1. refuse root unless explicitly allowed
 *   2. umask(077)
 *   3. prctl(PR_SET_NO_NEW_PRIVS, 1)
 *   4. prctl(PR_SET_DUMPABLE, 0)
 *   5. setrlimit(RLIMIT_CORE, 0)
 *   6. ensure secure runtime dir ($XDG_RUNTIME_DIR/poki, 0700)
 *   7. load config
 *   8. create/listen IPC socket (0600) and run event loop
 */

#include "poki_common.h"
#include "poki_config.h"
#include "poki_evloop.h"
#include "poki_ipc.h"
#include "poki_log.h"
#include "poki_mem.h"
#include "poki_state.h"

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
 * State machine (IDLE/MUTED only in Phase 1)
 * ==========================================================================*/

struct pokiDaemon {
    pokiEvLoop *loop;
    pokiConfig cfg;
    int listen_fd;
    char socket_path[512];
    char config_path[512];
    int state;
    int running;
    uid_t uid;
};

static const char *stateName(int state) {
    return pokiStateName(state);
}

static int daemonTransition(struct pokiDaemon *d, int event) {
    return pokiStateTransition(&d->state, &d->running, event);
}

/* =============================================================================
 * Startup helpers
 * ==========================================================================*/

static void usage(const char *prog) {
    printf("Usage: %s [--help] [--version] [--config PATH] [--allow-root]\n", prog);
}

static int refuseRoot(int allow_root) {
    if (allow_root) return POKI_OK;
    if (geteuid() == 0) {
        fprintf(stderr, "pokid: refusing to run as root (use --allow-root only for debugging)\n");
        return POKI_EPERM;
    }
    return POKI_OK;
}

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
 * IPC handling
 * ==========================================================================*/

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
            snprintf(resp->payload, sizeof(resp->payload), "state=%s", stateName(d->state));
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        case POKI_IPC_CMD_MUTE:
            (void)daemonTransition(d, POKI_EVENT_MUTE);
            snprintf(resp->payload, sizeof(resp->payload), "state=%s", stateName(d->state));
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        case POKI_IPC_CMD_UNMUTE:
            (void)daemonTransition(d, POKI_EVENT_UNMUTE);
            snprintf(resp->payload, sizeof(resp->payload), "state=%s", stateName(d->state));
            resp->payload_len = (uint32_t)strlen(resp->payload);
            return POKI_OK;
        case POKI_IPC_CMD_SHUTDOWN:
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

int main(int argc, char **argv) {
    struct pokiDaemon d;
    int i = 1;
    int allow_root = 0;
    const char *config_path = NULL;
    int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGCHLD};
    int sfd = -1;

    memset(&d, 0, sizeof(d));
    d.listen_fd = -1;
    d.state = POKI_STATE_IDLE;
    d.running = 1;
    d.uid = getuid();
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

    if (sfd >= 0) close(sfd);
    if (d.listen_fd >= 0) close(d.listen_fd);
    unlink(d.socket_path);
    pokiEvLoopFree(d.loop);
    return 0;
}
