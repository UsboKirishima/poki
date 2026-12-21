/* poki_vstr.h - Small dynamic string (sds-inspired, self-contained).
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * poki_vstr is a tiny growable byte string used for config parsing, IPC
 * framing buffers, and formatting. It keeps a NUL terminator so the data can be
 * passed to C APIs, but it also stores an explicit length so binary-safe
 * growth is possible when needed.
 *
 * Layout:
 *
 *   pokiVstr (caller-owned)             heap buffer (owned by pokiVstr)
 *   +------+-----+-----+                +-----------------------+----+
 *   | data | len | cap | -------------> | bytes ... (len)       | \0 |
 *   +------+-----+-----+                +-----------------------+----+
 *                                       |<----------- cap ---------->|
 *
 * When empty and unallocated, `data` is NULL, `len` is 0, and `cap` is 0.
 * The struct owns its buffer; all mutation goes through this API.
 */
#ifndef POKI_VSTR_H
#define POKI_VSTR_H

#include "poki_common.h"

#include <stdarg.h>
#include <stddef.h>

/* =============================================================================
 * Data structure
 * ==========================================================================*/

/* pokiVstr holds a growable, binary-safe, NUL-terminated byte string.
 * Callers must call pokiVstrInit() before use and pokiVstrFree() when done. */
typedef struct pokiVstr {
    char *data; /* Heap buffer; always NUL-terminated when non-NULL. Owned. */
    size_t len; /* Bytes currently stored, excluding trailing NUL terminator. */
    size_t cap; /* Total allocated bytes in `data`, including room for NUL. */
} pokiVstr;

/* =============================================================================
 * Lifecycle
 * ==========================================================================*/

/* Initialize `s` to the empty state without allocating memory.
 *
 * Arguments:  s is caller-owned storage (NULL is a safe no-op). */
POKI_API void pokiVstrInit(pokiVstr *s);

/* Release the heap buffer owned by `s` and reset all fields to empty.
 *
 * Arguments:  s may be NULL (no-op).
 * Ownership:  frees s->data via pokiFree(). */
POKI_API void pokiVstrFree(pokiVstr *s);

/* =============================================================================
 * Accessors
 * ==========================================================================*/

/* Return the number of bytes stored (excluding the trailing NUL).
 *
 * Arguments:  s may be NULL (returns 0). */
POKI_API size_t pokiVstrLen(const pokiVstr *s);

/* Return a NUL-terminated C string view of `s`.
 *
 * Arguments:  s may be NULL.
 * Returns:    s->data when allocated, otherwise static "". Never NULL.
 * Ownership:  borrowed pointer; invalidated by mutation or pokiVstrFree(). */
POKI_API const char *pokiVstrCStr(const pokiVstr *s);

/* =============================================================================
 * Mutation
 * ==========================================================================*/

/* Ensure `s` has room for at least `need` data bytes plus a NUL terminator.
 *
 * Arguments:  s is non-NULL; need is target byte count (excluding NUL).
 * Returns:    POKI_OK, POKI_EINVAL on invalid arg/overflow, or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrReserve(pokiVstr *s, size_t need);

/* Append `len` raw bytes (may include embedded NUL bytes) to `s`.
 *
 * Arguments:  s is non-NULL; data is source buffer (may be NULL if len == 0).
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOMEM (leaving `s` unchanged). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrAppendLen(pokiVstr *s, const void *data, size_t len);

/* Append a NUL-terminated C string to `s`.
 *
 * Arguments:  s and cstr are non-NULL.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrAppend(pokiVstr *s, const char *cstr);

/* Append a single byte `c` to `s`.
 *
 * Arguments:  s is non-NULL; c is the byte to append.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrAppendChar(pokiVstr *s, char c);

/* Replace contents of `s` with `len` raw bytes while reusing capacity.
 *
 * Arguments:  s is non-NULL; data may be NULL only when len == 0.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrSetLen(pokiVstr *s, const void *data, size_t len);

/* Replace contents of `s` with a NUL-terminated C string.
 *
 * Arguments:  s and cstr are non-NULL.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrSet(pokiVstr *s, const char *cstr);

/* Clear contents of `s` (len = 0) without freeing its heap buffer.
 *
 * Arguments:  s may be NULL (no-op). */
POKI_API void pokiVstrClear(pokiVstr *s);

/* Append printf-formatted text to `s` using two-pass vsnprintf sizing.
 *
 * Arguments:  s and fmt are non-NULL; format args checked via POKI_PRINTF.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO (format error), or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT POKI_PRINTF(2, 3) int pokiVstrAppendFmt(pokiVstr *s,
                                                                         const char *fmt, ...);

#endif /* POKI_VSTR_H */
