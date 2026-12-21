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
enum pokiLogLevel { POKI_LOG_ERROR = 0, POKI_LOG_WARN = 1, POKI_LOG_INFO = 2, POKI_LOG_DEBUG = 3 };

/* Redaction callback: may rewrite/scrub a message before emission.
 * Arguments: level, input message, output buffer and its size.
 * Returns: pointer to string to emit (may be out or msg). */
typedef const char *(*pokiLogRedactFn)(int level, const char *msg, char *out, size_t out_size);

/* Set minimum level to emit. Messages below this level are dropped. */
POKI_API void pokiLogSetLevel(int level);

/* Get current minimum level. */
POKI_API int pokiLogGetLevel(void);

/* Set output FILE* (default stderr). NULL resets to stderr. */
POKI_API void pokiLogSetFile(FILE *fp);

/* Install a redaction hook. NULL disables redaction. */
POKI_API void pokiLogSetRedact(pokiLogRedactFn fn);

/* Return stable name for a level ("error","warn","info","debug"). */
POKI_API const char *pokiLogLevelName(int level);

/* Log a formatted message.
 * Format is printf-style. The function adds level/prefix and newline. */
POKI_API POKI_PRINTF(3, 4) void pokiLogf(int level, const char *component, const char *fmt, ...);

/* va_list variant of pokiLogf. */
POKI_API POKI_PRINTF(3, 0) void pokiLogv(int level, const char *component, const char *fmt,
                                         va_list ap);

/* Convenience macros keep call sites short and allow compile-time format checks. */
#define pokiLogError(component, ...) pokiLogf(POKI_LOG_ERROR, (component), __VA_ARGS__)
#define pokiLogWarn(component, ...) pokiLogf(POKI_LOG_WARN, (component), __VA_ARGS__)
#define pokiLogInfo(component, ...) pokiLogf(POKI_LOG_INFO, (component), __VA_ARGS__)
#define pokiLogDebug(component, ...) pokiLogf(POKI_LOG_DEBUG, (component), __VA_ARGS__)

#endif /* POKI_LOG_H */
