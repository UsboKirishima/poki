/* poki_cli.c - poki client CLI (Phase 0/1 minimal).
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Minimal CLI that only supports --help and --version for now.
 * Later phases add IPC commands (ping/status/mute/unmute/doctor).
 */

#include "poki_common.h"

#include <stdio.h>
#include <string.h>

static void usage(const char *prog) {
    printf("Usage: %s [command] [options]\n", prog);
    printf("\n");
    printf("poki is the CLI client for pokid.\n");
    printf("\n");
    printf("Commands (planned):\n");
    printf("  ping        Check whether pokid is reachable\n");
    printf("  status      Show daemon status\n");
    printf("  mute        Mute listening\n");
    printf("  unmute      Unmute listening\n");
    printf("  doctor      Diagnose local setup\n");
    printf("\n");
    printf("Options:\n");
    printf("  --help      Show this help and exit\n");
    printf("  --version   Show version and exit\n");
    printf("  --json      Machine-readable output (planned)\n");
}

int main(int argc, char **argv) {
    int i = 1;
    const char *prog = (argc > 0 && argv[0] != NULL) ? argv[0] : "poki";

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
            /* Accepted for forward compat; no commands implemented yet. */
            continue;
        }
        fprintf(stderr, "%s: unknown command/option: %s\n", prog, argv[i]);
        fprintf(stderr, "Try '%s --help'.\n", prog);
        return 2;
    }

    usage(prog);
    return 0;
}
