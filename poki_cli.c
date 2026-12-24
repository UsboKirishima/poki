/* poki_cli.c - poki client CLI.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * CLI for pokid. Uses poki_ui for output and poki_ipc to talk to pokid over
 * the local Unix socket. Phase 2 adds `poki listen`, a push-to-talk command
 * that starts a daemon capture session and waits for its final status.
 */

#include "poki_auth.h"
#include "poki_common.h"
#include "poki_ipc.h"
#include "poki_mem.h"
#include "poki_provider.h"
#include "poki_ui.h"
#include "poki_vstr.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <termios.h>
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
    printf("  ui          Show the daemon->GUI display state (seq/mode/text)\n");
    printf("  mute        Mute listening\n");
    printf("  unmute      Unmute listening\n");
    printf("  listen      Push-to-talk: capture until speech end, EOS, or timeout\n");
    printf("  auth        Manage provider API keys (list|set|remove|path)\n");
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

/* Forward declaration: JSON string escaping is defined with the auth helpers
 * below and reused by `poki listen --json`. */
static void printJsonString(FILE *out, const char *s);

/* Search only the fixed key=value prefix of a listen status reply, before the
 * free-form `text=` field. This prevents a transcript label containing, for
 * example, "listening=no" from being mistaken for protocol state. */
static int payloadHeadContains(const char *payload, const char *needle) {
    const char *marker = strstr(payload, " text=");
    size_t head_len = marker != NULL ? (size_t)(marker - payload) : strlen(payload);
    size_t nlen = strlen(needle);
    size_t i = 0;

    if (nlen == 0 || nlen > head_len) return 0;
    for (i = 0; i + nlen <= head_len; i++) {
        if (memcmp(payload + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

/* Return the transcript portion of a listen status reply (may be ""). */
static const char *payloadText(const char *payload) {
    const char *marker = strstr(payload, " text=");
    return marker != NULL ? marker + 6 : "";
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
        char msg[512 + 64];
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
        if (payloadHeadContains(resp.payload, "listening=no")) {
            failed = payloadHeadContains(resp.payload, "result=error") ||
                     payloadHeadContains(resp.payload, "stt=error");
            if (json) {
                printf("{\"ok\":%s,\"cmd\":\"listen\",\"response\":", failed ? "false" : "true");
                printJsonString(stdout, resp.payload);
                printf(",\"text\":");
                printJsonString(stdout, payloadText(resp.payload));
                printf("}\n");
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

/* Fetch and print the daemon's current UI display state (`poki ui`).
 *
 * Plain output is the raw single-line protocol payload so scripts can read
 * seq/mode/text directly; JSON wraps the same payload in an escaped string.
 * Arguments:  socket_path is the daemon Unix socket; json selects JSON output.
 * Returns:    0 on success, 1 when the daemon is unreachable. */
static int cmdUi(const char *socket_path, int json) {
    pokiUi ui;
    pokiIpcFrame resp;
    int rc = POKI_OK;

    pokiUiInit(&ui);
    rc = sendSimple(socket_path, POKI_IPC_CMD_UI_STATE, &resp);
    if (rc != POKI_OK) {
        printMsg(&ui, json, "error", "daemon not reachable (start with: pokid)");
        return 1;
    }
    if (json) {
        printf("{\"ok\":true,\"cmd\":\"ui\",\"response\":");
        printJsonString(stdout, resp.payload);
        printf("}\n");
    } else {
        printf("%s\n", resp.payload);
    }
    return 0;
}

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
 * Credential management (poki auth ...)
 * ==========================================================================*/

/* Emit a JSON string literal for `s`, escaping quotes, backslashes, and
 * control bytes so arbitrary paths cannot break the output. */
static void printJsonString(FILE *out, const char *s) {
    const unsigned char *p = (const unsigned char *)(s ? s : "");

    fputc('"', out);
    for (; *p != '\0'; p++) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', out);
            fputc((int)*p, out);
        } else if (*p < 0x20 || *p == 0x7f) {
            fprintf(out, "\\u%04x", (unsigned int)*p);
        } else {
            fputc((int)*p, out);
        }
    }
    fputc('"', out);
}

/* Copy a display mask (**** + last four chars when long) into `out`. */
static void maskSecretText(const char *secret, char *out, size_t out_size) {
    size_t len = secret != NULL ? strlen(secret) : 0;

    if (out_size == 0) return;
    if (len >= 12 && out_size > 8) {
        snprintf(out, out_size, "****%s", secret + len - 4u);
    } else {
        snprintf(out, out_size, "****");
    }
}

/* Read a single secret line from stdin without echoing when stdin is a TTY.
 * Never takes the secret from argv. Returns POKI_OK, POKI_EINVAL (empty or
 * too long), or POKI_EIO. */
static int readSecretLine(const char *prompt, char *out, size_t out_size) {
    struct termios oldt;
    struct termios newt;
    int have_term = 0;
    size_t len = 0;
    int rc = POKI_OK;

    if (out == NULL || out_size < 2) return POKI_EINVAL;
    out[0] = '\0';
    if (isatty(STDIN_FILENO) && prompt != NULL) {
        fprintf(stderr, "%s", prompt);
        fflush(stderr);
        if (tcgetattr(STDIN_FILENO, &oldt) == 0) {
            newt = oldt;
            newt.c_lflag &= (tcflag_t)~ECHO;
            if (tcsetattr(STDIN_FILENO, TCSANOW, &newt) == 0) have_term = 1;
        }
    }
    for (;;) {
        char ch = 0;
        ssize_t n = read(STDIN_FILENO, &ch, 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            rc = POKI_EIO;
            break;
        }
        if (n == 0) break;
        if (ch == '\n') break;
        if (ch == '\r') continue;
        if (len + 1u >= out_size) {
            rc = POKI_EINVAL;
            break;
        }
        out[len++] = ch;
    }
    out[len] = '\0';
    if (have_term) {
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        fputc('\n', stderr);
    }
    if (rc != POKI_OK) {
        pokiZeroSecure(out, out_size);
        return rc;
    }
    if (!pokiAuthValidateSecret(out)) {
        pokiZeroSecure(out, out_size);
        return POKI_EINVAL;
    }
    return POKI_OK;
}

/* Return a short user-facing explanation for credential I/O errors. */
static const char *authErrorText(int rc) {
    switch (rc) {
        case POKI_EPERM:
            return "credentials file must be owned by you and mode 0600";
        case POKI_EINVAL:
        case POKI_EPARSE:
            return "credentials file is malformed or not a regular file";
        case POKI_EFULL:
            return "credentials file or table is too large";
        case POKI_ENOMEM:
            return "out of memory";
        default:
            return pokiStrError(rc);
    }
}

/* Load credentials, treating a missing file as an empty store. */
static int loadAuthOrEmpty(pokiAuthStore *store, const char *path) {
    int rc = pokiAuthLoad(store, path);
    if (rc == POKI_ENOTFOUND) return POKI_OK;
    return rc;
}

/* Print `poki auth` usage. */
static void authUsage(const char *prog) {
    printf("Usage: %s [--json] auth <command>\n", prog);
    printf("\n");
    printf("Commands:\n");
    printf("  list              Show credential status for all providers\n");
    printf("  set <provider>    Store or replace a key (read from stdin)\n");
    printf("  remove <provider> Delete a stored key\n");
    printf("  path              Print the credentials file path\n");
}

/* Handle `poki auth list`. */
static int cmdAuthList(int json) {
    pokiAuthStore *store = pokiAuthCreate();
    char path[512];
    char line[640];
    size_t i = 0;
    size_t n = 0;
    int rc = POKI_OK;
    int first = 1;
    pokiUi ui;

    pokiUiInit(&ui);
    if (store == NULL) {
        printMsg(&ui, json, "error", "out of memory");
        return 1;
    }
    pokiAuthDefaultPath(path, sizeof(path));
    rc = loadAuthOrEmpty(store, path);
    if (rc != POKI_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "cannot load credentials: %s", authErrorText(rc));
        printMsg(&ui, json, "error", msg);
        pokiAuthFree(store);
        return 1;
    }
    n = pokiProviderCount();
    if (json) printf("{\"ok\":true,\"cmd\":\"auth\",\"action\":\"list\",\"providers\":[");
    for (i = 0; i < n; i++) {
        const pokiProvider *p = pokiProviderAt(i);
        pokiProviderAuth auth;
        const char *source = "none";
        const char *state = NULL;
        const char *scheme = NULL;
        char secret[POKI_AUTH_SECRET_MAX];
        int configured = 0;

        rc = pokiProviderResolveAuth(store, p, &auth);
        if (rc != POKI_OK) {
            secret[0] = '\0';
            source = "error";
            scheme = "none";
            state = "error";
        } else {
            source = pokiProviderSourceName(auth.source);
            scheme = pokiProviderSchemeName(auth.scheme);
            if (auth.source == POKI_PROVIDER_SOURCE_NONE) {
                state = p->key_required ? "missing" : "not-required";
            } else {
                state = "configured";
                configured = 1;
            }
            maskSecretText(auth.secret, secret, sizeof(secret));
            pokiProviderAuthClear(&auth);
        }
        if (json) {
            if (!first) putchar(',');
            first = 0;
            printf("{\"id\":");
            printJsonString(stdout, p->id);
            printf(",\"display\":");
            printJsonString(stdout, p->display_name);
            printf(",\"state\":");
            printJsonString(stdout, state);
            printf(",\"source\":");
            printJsonString(stdout, source);
            printf(",\"scheme\":");
            printJsonString(stdout, scheme);
            printf(",\"mask\":");
            printJsonString(stdout, secret);
            printf("}");
        } else {
            if (!configured) {
                snprintf(line, sizeof(line), "%s (%s)", state, scheme);
            } else {
                snprintf(line, sizeof(line), "%s (%s, %s, %s)", state, source, scheme, secret);
            }
            printf("%-10s %-22s env=%s\n", p->id, line, p->env_var);
        }
        pokiZeroSecure(secret, sizeof(secret));
    }
    if (json) printf("]}\n");
    pokiAuthFree(store);
    return 0;
}

/* Handle `poki auth set <provider>`. */
static int cmdAuthSet(const char *prog, const char *name, int json) {
    const pokiProvider *p = pokiProviderFind(name);
    char path[512];
    char secret[POKI_AUTH_SECRET_MAX];
    char prompt[128];
    pokiAuthStore *store = NULL;
    pokiUi ui;
    int rc = POKI_OK;

    pokiUiInit(&ui);
    if (p == NULL) {
        char msg[256];
        snprintf(msg, sizeof(msg), "unknown provider '%s' (try: %s auth list)", name, prog);
        printMsg(&ui, json, "error", msg);
        return 2;
    }
    snprintf(prompt, sizeof(prompt), "API key for %s: ", p->id);
    rc = readSecretLine(prompt, secret, sizeof(secret));
    if (rc != POKI_OK) {
        printMsg(&ui, json, "error", "no valid key on stdin (expected one non-empty line)");
        return 1;
    }
    store = pokiAuthCreate();
    if (store == NULL) {
        pokiZeroSecure(secret, sizeof(secret));
        printMsg(&ui, json, "error", "out of memory");
        return 1;
    }
    pokiAuthDefaultPath(path, sizeof(path));
    rc = loadAuthOrEmpty(store, path);
    if (rc == POKI_OK) rc = pokiAuthSet(store, p->id, secret);
    if (rc == POKI_OK) rc = pokiAuthSave(store, path);
    pokiZeroSecure(secret, sizeof(secret));
    pokiAuthFree(store);
    if (rc != POKI_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "cannot store credentials: %s", authErrorText(rc));
        printMsg(&ui, json, "error", msg);
        return 1;
    }
    if (json) {
        printf("{\"ok\":true,\"cmd\":\"auth\",\"action\":\"set\",\"provider\":");
        printJsonString(stdout, p->id);
        printf(",\"source\":\"file\"}\n");
    } else {
        char msg[640];
        snprintf(msg, sizeof(msg), "stored credentials for %s in %s", p->id, path);
        printMsg(&ui, 0, "ok", msg);
    }
    return 0;
}

/* Handle `poki auth remove <provider>`. */
static int cmdAuthRemove(const char *prog, const char *name, int json) {
    const pokiProvider *p = pokiProviderFind(name);
    char path[512];
    char msg[640];
    pokiAuthStore *store = NULL;
    pokiUi ui;
    int rc = POKI_OK;
    int removed = 0;

    pokiUiInit(&ui);
    if (p == NULL) {
        snprintf(msg, sizeof(msg), "unknown provider '%s' (try: %s auth list)", name, prog);
        printMsg(&ui, json, "error", msg);
        return 2;
    }
    store = pokiAuthCreate();
    if (store == NULL) {
        printMsg(&ui, json, "error", "out of memory");
        return 1;
    }
    pokiAuthDefaultPath(path, sizeof(path));
    rc = loadAuthOrEmpty(store, path);
    if (rc == POKI_OK) {
        rc = pokiAuthRemove(store, p->id);
        if (rc == POKI_ENOTFOUND) {
            rc = POKI_OK;
        } else if (rc == POKI_OK) {
            removed = 1;
            rc = pokiAuthSave(store, path);
        }
    }
    pokiAuthFree(store);
    if (rc != POKI_OK) {
        snprintf(msg, sizeof(msg), "cannot remove credentials: %s", authErrorText(rc));
        printMsg(&ui, json, "error", msg);
        return 1;
    }
    if (json) {
        printf("{\"ok\":true,\"cmd\":\"auth\",\"action\":\"remove\",\"provider\":");
        printJsonString(stdout, p->id);
        printf(",\"removed\":%s}\n", removed ? "true" : "false");
    } else if (removed) {
        snprintf(msg, sizeof(msg), "removed credentials for %s", p->id);
        printMsg(&ui, 0, "ok", msg);
    } else {
        snprintf(msg, sizeof(msg), "no stored credentials for %s", p->id);
        printMsg(&ui, 0, "info", msg);
    }
    return 0;
}

/* Handle `poki auth path`. */
static int cmdAuthPath(int json) {
    char path[512];
    pokiUi ui;

    pokiUiInit(&ui);
    if (pokiAuthDefaultPath(path, sizeof(path)) == NULL) {
        printMsg(&ui, json, "error", "config path is too long");
        return 1;
    }
    if (json) {
        printf("{\"ok\":true,\"cmd\":\"auth\",\"action\":\"path\",\"path\":");
        printJsonString(stdout, path);
        printf("}\n");
    } else {
        printf("%s\n", path);
    }
    return 0;
}

/* Dispatch `poki auth <command> [provider]`. */
static int cmdAuth(const char *prog, int json, int pos_count, const char *const *pos) {
    const char *sub = pos_count >= 2 ? pos[1] : NULL;

    if (sub == NULL) {
        authUsage(prog);
        return 0;
    }
    if (strcmp(sub, "list") == 0) {
        if (pos_count != 2) {
            printMsg(NULL, json, "error", "usage: poki auth list");
            return 2;
        }
        return cmdAuthList(json);
    }
    if (strcmp(sub, "path") == 0) {
        if (pos_count != 2) {
            printMsg(NULL, json, "error", "usage: poki auth path");
            return 2;
        }
        return cmdAuthPath(json);
    }
    if (strcmp(sub, "set") == 0) {
        if (pos_count != 3) {
            printMsg(NULL, json, "error", "usage: poki auth set <provider>");
            return 2;
        }
        return cmdAuthSet(prog, pos[2], json);
    }
    if (strcmp(sub, "remove") == 0) {
        if (pos_count != 3) {
            printMsg(NULL, json, "error", "usage: poki auth remove <provider>");
            return 2;
        }
        return cmdAuthRemove(prog, pos[2], json);
    }
    {
        char msg[256];
        snprintf(msg, sizeof(msg), "unknown auth command '%s' (try: %s auth)", sub, prog);
        printMsg(NULL, json, "error", msg);
        return 2;
    }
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
    const char *pos[8];
    int pos_count = 0;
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
        if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "%s: unknown option: %s\n", prog, argv[i]);
            return 2;
        }
        if (pos_count >= (int)(sizeof(pos) / sizeof(pos[0]))) {
            fprintf(stderr, "%s: too many arguments\n", prog);
            return 2;
        }
        pos[pos_count++] = argv[i];
    }

    if (pos_count == 0) {
        usage(prog);
        return 0;
    }
    cmd = pos[0];

    if (strcmp(cmd, "auth") == 0) return cmdAuth(prog, json, pos_count, pos);
    if (pos_count != 1) {
        fprintf(stderr, "%s: unexpected argument: %s\n", prog, pos[1]);
        return 2;
    }

    if (strcmp(cmd, "ui") == 0) return cmdUi(socket_path, json);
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
            printf("{\"ok\":true,\"cmd\":\"%s\",\"response\":", cmd);
            printJsonString(stdout, resp.payload);
            printf("}\n");
        } else {
            printMsg(&ui, json, "ok", resp.payload[0] ? resp.payload : "ok");
        }
    }
    return 0;
}
