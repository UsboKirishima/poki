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
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* =============================================================================
 * Logger state
 * ==========================================================================*/

/* g_log_level is the minimum level emitted. Written by the main thread during
 * startup/config reloads; read by the main and worker threads. Atomic for TSan
 * cleanliness; values stay within [POKI_LOG_ERROR, POKI_LOG_DEBUG]. */
static _Atomic int g_log_level = POKI_LOG_INFO;

/* g_log_fp is the destination stream. NULL means default to stderr via logFile().
 * Caller retains ownership of any FILE* installed via pokiLogSetFile(). */
static FILE *g_log_fp = NULL;

/* g_log_redact is an optional hook that scrubs sensitive tokens before write.
 * NULL disables redaction. */
static pokiLogRedactFn g_log_redact = NULL;

/* Maximum formatted message size (bytes, including NUL terminator). Larger
 * messages are truncated by vsnprintf so the logger never allocates. */
#define POKI_LOG_MAX 1024

/* Return the active log stream, falling back to stderr when unset.
 *
 * Returns:    non-NULL FILE* to write log lines to.
 * Ownership:  borrowed pointer; caller must not close it. */
static FILE *logFile(void) {
    if (g_log_fp == NULL) return stderr;
    return g_log_fp;
}

/* =============================================================================
 * Configuration
 * ==========================================================================*/

/* Set the minimum severity emitted by pokiLogv()/pokiLogf().
 *
 * Clamps out-of-range values so invalid configuration cannot silence errors or
 * leave g_log_level outside the documented enum range.
 *
 * Arguments:  level is the desired threshold (POKI_LOG_*). */
void pokiLogSetLevel(int level) {
    if (level < POKI_LOG_ERROR) level = POKI_LOG_ERROR;
    if (level > POKI_LOG_DEBUG) level = POKI_LOG_DEBUG;
    atomic_store_explicit(&g_log_level, level, memory_order_relaxed);
}

/* Return the current minimum log level threshold (POKI_LOG_*). */
int pokiLogGetLevel(void) {
    return atomic_load_explicit(&g_log_level, memory_order_relaxed);
}

/* Redirect log output to `fp`, or reset to stderr when `fp` is NULL.
 *
 * Arguments:  fp is a caller-owned open FILE*, or NULL.
 * Ownership:  the logger borrows `fp` and never closes it. */
void pokiLogSetFile(FILE *fp) {
    g_log_fp = fp;
}

/* Install or clear the optional message redaction callback.
 *
 * Arguments:  fn is the redaction callback, or NULL to disable redaction. */
void pokiLogSetRedact(pokiLogRedactFn fn) {
    g_log_redact = fn;
}

/* Map a numeric POKI_LOG_* severity to its stable lowercase name.
 *
 * Arguments:  level is a POKI_LOG_* value.
 * Returns:    "error", "warn", "info", "debug", or "unknown".
 * Ownership:  static read-only string; must not be freed. */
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

/* Format and emit a single log line using a pre-initialized va_list.
 *
 * Drops the message immediately when `level > g_log_level` to avoid formatting
 * work for filtered messages. Formatting happens in fixed stack buffers so
 * logging never allocates.
 *
 * Arguments:  level is the severity (POKI_LOG_*).
 *             component names the emitting module (NULL becomes "poki").
 *             fmt is a printf format string (NULL becomes "(null)").
 *             ap is the argument list matching `fmt`.
 * Threading:  not real-time safe (uses fprintf); never call in audio callback. */
void pokiLogv(int level, const char *component, const char *fmt, va_list ap) {
    char msg[POKI_LOG_MAX];
    char redacted[POKI_LOG_MAX];
    const char *out = NULL;
    const char *comp = (component != NULL) ? component : "poki";
    const char *lname = pokiLogLevelName(level);
    int n = 0;

    if (level > atomic_load_explicit(&g_log_level, memory_order_relaxed)) return;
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

/* Variadic wrapper around pokiLogv().
 *
 * Arguments:  level, component, fmt as in pokiLogv(), followed by format args.
 * Threading:  same constraints as pokiLogv(). */
void pokiLogf(int level, const char *component, const char *fmt, ...) {
    va_list ap;

    va_start(ap, fmt);
    pokiLogv(level, component, fmt, ap);
    va_end(ap);
}
