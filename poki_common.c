/* poki_common.c - Common definitions: error strings, version, panic.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This file owns the small table that maps POKI_* status codes to strings and
 * the pokiPanic() handler used by pokiAssert(). It has no dependencies beyond
 * libc so it can be used by every other module, including the allocator and
 * logger during early startup.
 */

#include "poki_common.h"

#include <stdio.h>
#include <stdlib.h>

/* =============================================================================
 * Error string table
 * ==========================================================================*/

/* pokiErrEntry maps one status code to its stable message. The table is
 * terminated by an entry with msg == NULL, as required by section 6.1. */
struct pokiErrEntry {
    int code;        /* POKI_OK or a negative POKI_E* value. */
    const char *msg; /* Stable human-readable message; never NULL in entries. */
};

/* err_table is the single source of truth for pokiStrError(). Keep it in sync
 * with enum pokiErr in poki_common.h. */
static const struct pokiErrEntry err_table[] = {
    {POKI_OK, "success"},           {POKI_EINVAL, "invalid argument"},
    {POKI_ENOMEM, "out of memory"}, {POKI_EIO, "input/output error"},
    {POKI_ETIMEOUT, "timed out"},   {POKI_EPERM, "permission denied"},
    {POKI_EPARSE, "parse error"},   {POKI_ENOTFOUND, "not found"},
    {POKI_EFULL, "resource full"},  {POKI_EBUSY, "resource busy"},
    {POKI_ESTATE, "invalid state"}, {0, NULL} /* Terminator. */
};

/* Return a stable, human-readable string for a POKI_* status code.
 *
 * Scans err_table linearly until the NULL terminator is reached. Because the
 * table holds only a handful of entries, linear search is simpler and easier
 * to audit than indexing by negated error code.
 *
 * Arguments:  code is a POKI_OK (0) or negative POKI_E* value.
 * Returns:    pointer to a static NUL-terminated description; never NULL.
 *             Unrecognized codes return "unknown error".
 * Ownership:  static read-only storage; caller must not free it.
 * Threading:  safe to call from any thread (immutable table).
 * Cost:       O(n) over err_table (small constant). */
const char *pokiStrError(int code) {
    size_t i = 0;

    while (err_table[i].msg != NULL) {
        if (err_table[i].code == code) return err_table[i].msg;
        i++;
    }
    return "unknown error";
}

/* =============================================================================
 * Version
 * ==========================================================================*/

/* Return the compile-time poki version string (e.g. "0.1.0-dev").
 *
 * Returns:    pointer to static version string; never NULL.
 * Ownership:  static read-only storage; caller must not free it.
 * Threading:  safe to call from any thread.
 * Cost:       O(1). */
const char *pokiVersion(void) {
    return POKI_VERSION_STRING;
}

/* =============================================================================
 * Panic / assert support
 * ==========================================================================*/

/* Log an invariant violation to stderr and abort the process.
 *
 * This function is intentionally minimal: it writes directly to stderr
 * because the logging subsystem itself may be corrupted when an invariant
 * fails. It does not allocate memory and does not acquire locks.
 * pokiAssert() is reserved for programmer errors; runtime failures must be
 * returned as POKI_E* codes instead.
 *
 * Arguments:  msg describes the broken invariant (NULL becomes fallback text).
 *             file is the source filename (NULL becomes "unknown").
 *             line is the 1-based source line number.
 * Returns:    never returns (calls abort()).
 * Threading:  safe from any thread; writes directly to stderr. */
POKI_NORETURN void pokiPanic(const char *msg, const char *file, int line) {
    const char *safe_msg = (msg != NULL) ? msg : "unknown panic";
    const char *safe_file = (file != NULL) ? file : "unknown";

    /* stderr is used directly because the logging subsystem may be the thing
     * that is broken when an invariant fails. */
    (void)fprintf(stderr, "poki: panic: %s (%s:%d)\n", safe_msg, safe_file, line);
    abort();
}
