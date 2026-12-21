/* poki_cli.c - poki client CLI.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Minimal CLI for Phase 1. Uses poki_ui for output and poki_ipc to talk to
 * pokid over the local Unix socket.
 */

#include "poki_common.h"
#include "poki_ipc.h"
#include "poki_ui.h"
#include "poki_vstr.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>

static void usage(const char *prog) {
    printf("Usage: %s [--json] <command>\n", prog);
    printf("\n");
    printf("Commands:\n");
    printf("  ping        Check whether pokid is reachable\n");
    printf("  status      Show daemon status\n");
    printf("  mute        Mute listening\n");
    printf("  unmute      Unmute listening\n");
    printf("  doctor      Diagnose local setup (minimal)\n");
    printf("\n");
    printf("Options:\n");
    printf("  --help      Show this help and exit\n");
    printf("  --version   Show version and exit\n");
    printf("  --json      Machine-readable output\n");
}

static int sendSimple(const char *path, uint8_t cmd, pokiIpcFrame *out) {
    int fd = -1;
    int rc = pokiIpcConnect(path, &fd);
    if (rc != POKI_OK) return rc;
    rc = pokiIpcSendFrame(fd, cmd, NULL, 0);
    if (rc == POKI_OK) rc = pokiIpcRecvFrame(fd, out);
    close(fd);
    return rc;
}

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

static int cmdDoctor(const char *socket_path, int json) {
    pokiUi ui;
    pokiVstr out;
    pokiIpcFrame resp;
    int ok = 1;
    char runtime[512];
    const char *rows[8];
    pokiUiInit(&ui);
    pokiVstrInit(&out);

    /* runtime dir */
    {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt || !*rt) rt = "/tmp";
        snprintf(runtime, sizeof(runtime), "%s/poki", rt);
    }
    rows[0] = "runtime_dir";
    rows[1] = (access(runtime, R_OK | W_OK | X_OK) == 0) ? "ok" : "missing/unwritable";
    rows[2] = "socket";
    rows[3] = (access(socket_path, R_OK | W_OK) == 0) ? "present" : "not found";
    rows[4] = "daemon";
    if (sendSimple(socket_path, POKI_IPC_CMD_PING, &resp) == POKI_OK) {
        rows[5] = "reachable";
    } else {
        rows[5] = "not reachable (start: ./build/pokid)";
        ok = 0;
    }
    rows[6] = "config";
    rows[7] = "not checked (pass --config in future)";

    if (json) {
        printf("{\"doctor\":{\"runtime_dir\":\"%s\",\"socket\":\"%s\",\"daemon\":\"%s\"}}\n",
               rows[1], rows[3], rows[5]);
    } else {
        int trc = pokiUiRenderTable(&ui, &out, rows, 4);
        if (trc == POKI_OK) fputs(pokiVstrCStr(&out), stdout);
        if (!ok) {
            int urc;
            pokiVstrClear(&out);
            urc = pokiUiRenderMsg(&ui, &out, "warn", "Daemon not reachable. Start it with: ./build/pokid");
            if (urc == POKI_OK) fputs(pokiVstrCStr(&out), stdout);
        }
    }
    pokiVstrFree(&out);
    return ok ? 0 : 1;
}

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
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) { usage(prog); return 0; }
        if (strcmp(argv[i], "--version") == 0) { printf("poki %s\n", pokiVersion()); return 0; }
        if (strcmp(argv[i], "--json") == 0) { json = 1; continue; }
        if (cmd == NULL) { cmd = argv[i]; continue; }
        fprintf(stderr, "%s: unknown argument: %s\n", prog, argv[i]);
        return 2;
    }

    if (cmd == NULL) { usage(prog); return 0; }

    if (strcmp(cmd, "ping") == 0) ipc_cmd = POKI_IPC_CMD_PING;
    else if (strcmp(cmd, "status") == 0) ipc_cmd = POKI_IPC_CMD_STATUS;
    else if (strcmp(cmd, "mute") == 0) ipc_cmd = POKI_IPC_CMD_MUTE;
    else if (strcmp(cmd, "unmute") == 0) ipc_cmd = POKI_IPC_CMD_UNMUTE;
    else if (strcmp(cmd, "doctor") == 0) return cmdDoctor(socket_path, json);
    else {
        printMsg(&ui, json, "error", "unknown command (try --help)");
        return 2;
    }

    {
        int rc = sendSimple(socket_path, ipc_cmd, &resp);
        if (rc != POKI_OK) {
            char msg[256];
            snprintf(msg, sizeof(msg), "daemon not reachable at %s (start with: ./build/pokid)", socket_path);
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
