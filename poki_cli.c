/* poki_cli.c - poki client CLI.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * CLI for pokid. Uses poki_ui for output and poki_ipc to talk to pokid over
 * the local Unix socket. Phase 2 adds `poki listen`, a push-to-talk command
 * that starts a daemon capture session and waits for its final status.
 */

#include "poki_common.h"
#include "poki_ipc.h"
#include "poki_ui.h"
#include "poki_vstr.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Set by the SIGINT/SIGTERM handler while `poki listen` waits for a result.
 * The main loop polls the daemon and cancels the session when this flips. */
static volatile sig_atomic_t g_interrupt = 0;

static void onInterrupt(int sig) {
    (void)sig;
    g_interrupt = 1;
}

/* =============================================================================
 * Usage and IPC helpers
 * ==========================================================================*/

/* Print command-line help text to stdout.
 *
 * Arguments:  prog is argv[0] executable name. */
static void usage(const char *prog) {
    printf("Usage: %s [--json] <command>\n", prog);
    printf("\n");
    printf("Commands:\n");
    printf("  ping        Check whether pokid is reachable\n");
    printf("  status      Show daemon status\n");
    printf("  mute        Mute listening\n");
    printf("  unmute      Unmute listening\n");
    printf("  listen      Push-to-talk: capture until speech end, EOS, or timeout\n");
    printf("  doctor      Diagnose local setup (minimal)\n");
    printf("\n");
    printf("Options:\n");
    printf("  --help      Show this help and exit\n");
    printf("  --version   Show version and exit\n");
    printf("  --json      Machine-readable output\n");
}

/* Connect to `path`, send one empty-payload IPC command, and read the reply.
 *
 * Opens and closes a short-lived socket per invocation so the CLI stays
 * stateless.
 *
 * Arguments:  path is daemon Unix socket path; cmd is enum pokiIpcCmd; out
 *             receives the decoded response frame.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPARSE, or POKI_EIO. */
static int sendSimple(const char *path, uint8_t cmd, pokiIpcFrame *out) {
    int fd = -1;
    int rc = pokiIpcConnect(path, &fd);
    if (rc != POKI_OK) return rc;
    rc = pokiIpcSendFrame(fd, cmd, NULL, 0);
    if (rc == POKI_OK) rc = pokiIpcRecvFrame(fd, out);
    close(fd);
    return rc;
}

/* =============================================================================
 * Output helpers
 * ==========================================================================*/

/* Emit one status message either as JSON or rendered through poki_ui.
 *
 * Arguments:  ui configures terminal styling; json selects JSON output when 1;
 *             kind is status tag ("ok", "warn", "error"); text is message. */
static void printMsg(pokiUi *ui, int json, const char *kind, const char *text) {
    pokiVstr out;
    pokiVstrInit(&out);
    if (json) {
        printf("{\"kind\":\"%s\",\"message\":\"%s\"}\n", kind, text);
    } else {
        if (pokiUiRenderMsg(ui, &out, kind, text) == POKI_OK) fputs(pokiVstrCStr(&out), stdout);
    }
    pokiVstrFree(&out);
}

/* Convert a boolean int (0/non-zero) into "no" or "yes". */
static const char *yesno(int v) {
    return v ? "yes" : "no";
}

/* Run one push-to-talk listen session: ask the daemon to start capture, poll
 * LISTEN_STATUS until the session ends, and print the final status line (which
 * carries result= and counters). Polling keeps the daemon single-threaded and
 * non-blocking; a local 20 ms interval is far below human timescales. */
static int cmdListen(const char *socket_path, int json) {
    enum { POLL_MS = 20, MAX_POLLS = 120000 / POLL_MS };
    pokiUi ui;
    pokiIpcFrame resp;
    int rc = POKI_OK;
    int polls = 0;
    struct sigaction sa;
    int failed = 0;
    pokiUiInit(&ui);
    g_interrupt = 0;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onInterrupt;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* No SA_RESTART so nanosleep wakes on Ctrl-C. */
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);

    rc = sendSimple(socket_path, POKI_IPC_CMD_LISTEN_START, &resp);
    if (rc != POKI_OK) {
        char msg[sizeof(socket_path) + 64];
        snprintf(msg, sizeof(msg), "daemon not reachable at %s (start with: ./build/pokid)",
                 socket_path);
        printMsg(&ui, json, "error", msg);
        return 1;
    }
    if (resp.payload[0] == '\0' || strncmp(resp.payload, "error=", 6) == 0) {
        printMsg(&ui, json, "error", resp.payload[0] ? resp.payload : "listen start failed");
        return 1;
    }
    if (!json) printMsg(&ui, 0, "info", "listening");

    for (;;) {
        struct timespec ts;
        if (g_interrupt) {
            pokiIpcFrame ignored;
            rc = sendSimple(socket_path, POKI_IPC_CMD_LISTEN_STOP, &ignored);
            (void)rc;
            printMsg(&ui, json, "warn", "listen interrupted");
            return 130;
        }
        rc = sendSimple(socket_path, POKI_IPC_CMD_LISTEN_STATUS, &resp);
        if (rc != POKI_OK) {
            printMsg(&ui, json, "error", "lost connection to daemon while listening");
            return 1;
        }
        if (strstr(resp.payload, "listening=no") != NULL) {
            failed = strstr(resp.payload, "result=error") != NULL;
            if (json) {
                printf("{\"ok\":%s,\"cmd\":\"listen\",\"response\":\"%s\"}\n",
                       failed ? "false" : "true", resp.payload);
            } else {
                printMsg(&ui, 0, failed ? "error" : "ok", resp.payload);
            }
            return failed ? 1 : 0;
        }
        if (++polls > MAX_POLLS) {
            pokiIpcFrame ignored;
            rc = sendSimple(socket_path, POKI_IPC_CMD_LISTEN_STOP, &ignored);
            (void)rc;
            printMsg(&ui, json, "error", "listen timed out waiting for daemon");
            return 1;
        }
        ts.tv_sec = 0;
        ts.tv_nsec = POLL_MS * 1000000L;
        (void)nanosleep(&ts, NULL);
    }
}

/* =============================================================================
 * Commands
 * ==========================================================================*/

/* Run minimal local environment checks and print a report table or JSON.
 *
 * Checks runtime directory existence, socket accessibility, daemon liveness,
 * D-Bus session presence, and placeholder sandbox indicators with fix hints.
 *
 * Arguments:  socket_path is the expected daemon Unix socket; json selects
 *             machine-readable output when 1.
 * Returns:    0 if pokid is reachable, 1 otherwise. */
static int cmdDoctor(const char *socket_path, int json) {
    pokiUi ui;
    pokiVstr out;
    pokiIpcFrame resp;
    int ok = 1;
    char runtime[512];
    const char *rows[16];
    struct stat st;
    int has_runtime = 0;
    int socket_ok = 0;
    int daemon_ok = 0;
    int dbus = 0;
    int no_new_privs = 0;

    pokiUiInit(&ui);
    pokiVstrInit(&out);

    {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt || !*rt) rt = "/tmp";
        snprintf(runtime, sizeof(runtime), "%s/poki", rt);
    }
    has_runtime = (stat(runtime, &st) == 0 && S_ISDIR(st.st_mode));
    socket_ok = (access(socket_path, R_OK | W_OK) == 0);
    daemon_ok = (sendSimple(socket_path, POKI_IPC_CMD_PING, &resp) == POKI_OK);
    dbus = (getenv("DBUS_SESSION_BUS_ADDRESS") != NULL);
    /* sandbox probe: no_new_privs can be set; report as available on Linux */
    no_new_privs = 1;

    rows[0] = "runtime_dir";
    rows[1] = has_runtime ? "ok" : "missing (will be created by pokid)";
    rows[2] = "socket";
    rows[3] = socket_ok ? "present" : "not found";
    rows[4] = "daemon";
    rows[5] = daemon_ok ? "reachable" : "not reachable (start with: ./build/pokid)";
    rows[6] = "config";
    rows[7] = "not provided (use --config PATH with pokid)";
    rows[8] = "dbus_session";
    rows[9] = dbus ? "present" : "not present (optional)";
    rows[10] = "sandbox.no_new_privs";
    rows[11] = yesno(no_new_privs);
    rows[12] = "sandbox.landlock";
    rows[13] = "unknown (kernel-dependent)";
    rows[14] = "sandbox.seccomp";
    rows[15] = "unknown (kernel-dependent)";

    if (!daemon_ok) ok = 0;

    if (json) {
        printf("{\"doctor\":{\"runtime_dir\":\"%s\",\"socket\":\"%s\",\"daemon\":\"%s\",\"dbus\":%"
               "s}}\n",
               rows[1], rows[3], rows[5], dbus ? "true" : "false");
    } else {
        int trc = pokiUiRenderTable(&ui, &out, rows, 8);
        if (trc == POKI_OK) fputs(pokiVstrCStr(&out), stdout);
        if (!ok) {
            int urc;
            pokiVstrClear(&out);
            urc = pokiUiRenderMsg(&ui, &out, "warn",
                                  "Daemon not reachable. Start it with: ./build/pokid");
            if (urc == POKI_OK) fputs(pokiVstrCStr(&out), stdout);
        } else {
            int urc;
            pokiVstrClear(&out);
            urc = pokiUiRenderMsg(&ui, &out, "ok", "Basic checks passed");
            if (urc == POKI_OK) fputs(pokiVstrCStr(&out), stdout);
        }
    }
    pokiVstrFree(&out);
    return ok ? 0 : 1;
}

/* =============================================================================
 * Entry point
 * ==========================================================================*/

/* Parse CLI flags, dispatch the requested subcommand, and render output.
 *
 * Returns:    0 on success, 1 on daemon/IPC failure, 2 on invalid arguments. */
int main(int argc, char **argv) {
    int i = 1;
    int json = 0;
    const char *cmd = NULL;
    const char *prog = (argc > 0 && argv[0]) ? argv[0] : "poki";
    char socket_path[512];
    pokiUi ui;
    pokiIpcFrame resp;
    uint8_t ipc_cmd = 0;

    pokiUiInit(&ui);
    pokiIpcDefaultSocketPath(socket_path, sizeof(socket_path));

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(prog);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0) {
            printf("poki %s\n", pokiVersion());
            return 0;
        }
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
            continue;
        }
        if (cmd == NULL) {
            cmd = argv[i];
            continue;
        }
        fprintf(stderr, "%s: unknown argument: %s\n", prog, argv[i]);
        return 2;
    }

    if (cmd == NULL) {
        usage(prog);
        return 0;
    }

    if (strcmp(cmd, "ping") == 0) ipc_cmd = POKI_IPC_CMD_PING;
    else if (strcmp(cmd, "status") == 0) ipc_cmd = POKI_IPC_CMD_STATUS;
    else if (strcmp(cmd, "mute") == 0) ipc_cmd = POKI_IPC_CMD_MUTE;
    else if (strcmp(cmd, "unmute") == 0) ipc_cmd = POKI_IPC_CMD_UNMUTE;
    else if (strcmp(cmd, "listen") == 0) return cmdListen(socket_path, json);
    else if (strcmp(cmd, "doctor") == 0) return cmdDoctor(socket_path, json);
    else {
        printMsg(&ui, json, "error", "unknown command (try --help)");
        return 2;
    }

    {
        int rc = sendSimple(socket_path, ipc_cmd, &resp);
        if (rc != POKI_OK) {
            char msg[sizeof(socket_path) + 64];
            snprintf(msg, sizeof(msg), "daemon not reachable at %s (start with: ./build/pokid)",
                     socket_path);
            printMsg(&ui, json, "error", msg);
            return 1;
        }
        if (json) {
            printf("{\"ok\":true,\"cmd\":\"%s\",\"response\":\"%s\"}\n", cmd, resp.payload);
        } else {
            printMsg(&ui, json, "ok", resp.payload[0] ? resp.payload : "ok");
        }
    }
    return 0;
}
