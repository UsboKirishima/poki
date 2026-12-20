/* poki_daemon.c - pokid daemon entry point (Phase 0/1 minimal).
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Minimal daemon that only supports --help and --version for now.
 * Later phases add config loading, event loop, IPC, and the agent runtime.
 */

#include "poki_common.h"

#include <stdio.h>
#include <string.h>

static void usage(const char *prog) {
    printf("Usage: %s [--help] [--version]\n", prog);
    printf("\n");
    printf("pokid is the poki daemon (runtime core in progress).\n");
    printf("\n");
    printf("Options:\n");
    printf("  --help      Show this help and exit\n");
    printf("  --version   Show version and exit\n");
}

int main(int argc, char **argv) {
    int i = 1;
    const char *prog = (argc > 0 && argv[0] != NULL) ? argv[0] : "pokid";

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(prog);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0) {
            printf("pokid %s\n", pokiVersion());
            return 0;
        }
        fprintf(stderr, "%s: unknown option: %s\n", prog, argv[i]);
        fprintf(stderr, "Try '%s --help'.\n", prog);
        return 2;
    }

    usage(prog);
    return 0;
}
