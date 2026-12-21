/* poki_log.h - Leveled logging with redaction hook.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * poki_log provides small, dependency-free logging for the daemon and library.
 * It is intentionally boring: levels, timestamps optional at caller, printf-
 * style formatting, and one redaction hook so secrets/transcripts are not
 * emitted at unsafe levels.
 *
 * Default level is INFO. DEBUG may contain sensitive operational detail (and in
 * future phases, transcripts only when explicitly enabled); callers must never
 * log secrets at INFO/WARN/ERROR.
 */
#ifndef POKI_LOG_H
#define POKI_LOG_H

#include "poki_common.h"

#include <stdarg.h>
#include <stdio.h>

/* =============================================================================
 * Log levels
 * ==========================================================================*/

/* Log levels ordered by verbosity. Higher numeric value means more verbose. */
enum pokiLogLevel {
    POKI_LOG_ERROR = 0, /* Unrecoverable or user-visible failure. */
    POKI_LOG_WARN = 1,  /* Recoverable anomaly or degraded feature. */
    POKI_LOG_INFO = 2,  /* Normal lifecycle and status events (default). */
    POKI_LOG_DEBUG = 3  /* Verbose diagnostics (may include sensitive data). */
};

/* =============================================================================
 * Redaction hook and configuration
 * ==========================================================================*/

/* Redaction callback invoked before a formatted log line is written.
 *
 * Arguments:  level is the message severity (POKI_LOG_*).
 *             msg is the formatted, NUL-terminated message text.
 *             out is a caller-owned scratch buffer of `out_size` bytes.
 *             out_size is the capacity of `out` (including NUL).
 * Returns:    pointer to the string to emit (typically `out` or `msg`).
 *             Returning NULL substitutes "(redacted)".
 * Threading:  must not call back into pokiLogf/pokiLogv recursively. */
typedef const char *(*pokiLogRedactFn)(int level, const char *msg, char *out, size_t out_size);

/* Set the minimum log severity that will be emitted.
 *
 * Out-of-range values are clamped to [POKI_LOG_ERROR, POKI_LOG_DEBUG].
 *
 * Arguments:  level is the new threshold (POKI_LOG_*). */
POKI_API void pokiLogSetLevel(int level);

/* Return the current minimum log severity threshold (POKI_LOG_*). */
POKI_API int pokiLogGetLevel(void);

/* Redirect log output to `fp` (caller keeps ownership of the stream).
 *
 * Arguments:  fp is an open FILE*, or NULL to reset output back to stderr. */
POKI_API void pokiLogSetFile(FILE *fp);

/* Install or clear the optional message redaction hook.
 *
 * Arguments:  fn is the redaction callback, or NULL to disable redaction. */
POKI_API void pokiLogSetRedact(pokiLogRedactFn fn);

/* Return a stable lowercase label for a log level.
 *
 * Arguments:  level is a POKI_LOG_* value.
 * Returns:    "error", "warn", "info", "debug", or "unknown".
 * Ownership:  static read-only string; must not be freed. */
POKI_API const char *pokiLogLevelName(int level);

/* =============================================================================
 * Logging entry points
 * ==========================================================================*/

/* Format and emit one log line if `level <= current threshold`.
 *
 * Format is printf-style and checked at compile time via POKI_PRINTF. Output
 * format is "[<level>] <component>: <message>\n". Does not allocate.
 *
 * Arguments:  level is the severity (POKI_LOG_*).
 *             component identifies the subsystem (NULL defaults to "poki").
 *             fmt is a printf format string (NULL logs "(null)").
 * Threading:  main thread / non-RT only; never call from audio callback. */
POKI_API POKI_PRINTF(3, 4) void pokiLogf(int level, const char *component, const char *fmt, ...);

/* Format and emit one log line using an existing va_list.
 *
 * Same behavior and constraints as pokiLogf().
 *
 * Arguments:  level, component, fmt as in pokiLogf(); ap is initialized va_list. */
POKI_API POKI_PRINTF(3, 0) void pokiLogv(int level, const char *component, const char *fmt,
                                         va_list ap);

/* Convenience macros keep call sites short and allow compile-time format checks. */
#define pokiLogError(component, ...) pokiLogf(POKI_LOG_ERROR, (component), __VA_ARGS__)
#define pokiLogWarn(component, ...) pokiLogf(POKI_LOG_WARN, (component), __VA_ARGS__)
#define pokiLogInfo(component, ...) pokiLogf(POKI_LOG_INFO, (component), __VA_ARGS__)
#define pokiLogDebug(component, ...) pokiLogf(POKI_LOG_DEBUG, (component), __VA_ARGS__)

#endif /* POKI_LOG_H */
