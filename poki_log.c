/* poki_log.c - Leveled logging with redaction hook.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Minimal logger used by daemon and library. The logger never allocates.
 * It formats into a fixed stack buffer and writes with a single fprintf call.
 *
 * Security: default level is INFO. Callers must not log secrets or transcripts
 * at default level. A redaction hook can scrub messages before emission.
 */

#include "poki_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* =============================================================================
 * Logger state
 * ==========================================================================*/

/* g_log_level is the minimum level emitted. */
static int g_log_level = POKI_LOG_INFO;

/* g_log_fp is the destination stream. Never NULL after init/reset. */
static FILE *g_log_fp = NULL;

/* g_log_redact is an optional redaction callback. */
static pokiLogRedactFn g_log_redact = NULL;

/* Maximum formatted message size. Messages are truncated safely. */
#define POKI_LOG_MAX 1024

/* Return the current output stream, defaulting to stderr. */
static FILE *logFile(void) {
    if (g_log_fp == NULL) return stderr;
    return g_log_fp;
}

/* =============================================================================
 * Configuration
 * ==========================================================================*/

void pokiLogSetLevel(int level) {
    if (level < POKI_LOG_ERROR) level = POKI_LOG_ERROR;
    if (level > POKI_LOG_DEBUG) level = POKI_LOG_DEBUG;
    g_log_level = level;
}

int pokiLogGetLevel(void) {
    return g_log_level;
}

void pokiLogSetFile(FILE *fp) {
    g_log_fp = fp;
}

void pokiLogSetRedact(pokiLogRedactFn fn) {
    g_log_redact = fn;
}

const char *pokiLogLevelName(int level) {
    switch (level) {
        case POKI_LOG_ERROR:
            return "error";
        case POKI_LOG_WARN:
            return "warn";
        case POKI_LOG_INFO:
            return "info";
        case POKI_LOG_DEBUG:
            return "debug";
        default:
            return "unknown";
    }
}

/* =============================================================================
 * Formatting / emission
 * ==========================================================================*/

/* Emit one formatted log line. */
void pokiLogv(int level, const char *component, const char *fmt, va_list ap) {
    char msg[POKI_LOG_MAX];
    char redacted[POKI_LOG_MAX];
    const char *out = NULL;
    const char *comp = (component != NULL) ? component : "poki";
    const char *lname = pokiLogLevelName(level);
    int n = 0;

    if (level > g_log_level) return;
    if (fmt == NULL) fmt = "(null)";

    n = vsnprintf(msg, sizeof(msg), fmt, ap);
    if (n < 0) {
        /* Formatting failure: emit a stable fallback, never the raw format. */
        (void)fprintf(logFile(), "[%s] %s: (log formatting error)\n", lname, comp);
        return;
    }

    out = msg;
    if (g_log_redact != NULL) {
        out = g_log_redact(level, msg, redacted, sizeof(redacted));
        if (out == NULL) out = "(redacted)";
    }

    (void)fprintf(logFile(), "[%s] %s: %s\n", lname, comp, out);
}

void pokiLogf(int level, const char *component, const char *fmt, ...) {
    va_list ap;

    va_start(ap, fmt);
    pokiLogv(level, component, fmt, ap);
    va_end(ap);
}
