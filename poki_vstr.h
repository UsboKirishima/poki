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
 *   +--------+--------+---------------------------+----+
 *   | len    | cap    | bytes ...                 | \0 |
 *   +--------+--------+---------------------------+----+
 *                      ^ data pointer returned/stored
 *
 * The struct owns its buffer. All mutation goes through this API.
 */
#ifndef POKI_VSTR_H
#define POKI_VSTR_H

#include "poki_common.h"

#include <stddef.h>
#include <stdarg.h>

typedef struct pokiVstr {
    char *data; /* Heap buffer, always NUL-terminated when not NULL. */
    size_t len; /* Bytes used, excluding NUL terminator. */
    size_t cap; /* Allocated bytes, including room for NUL. */
} pokiVstr;

/* Initialize an empty string (no allocation). */
POKI_API void pokiVstrInit(pokiVstr *s);

/* Free string storage and reset to empty. NULL is safe. */
POKI_API void pokiVstrFree(pokiVstr *s);

/* Return current length in bytes. */
POKI_API size_t pokiVstrLen(const pokiVstr *s);

/* Return C string pointer (never NULL; returns "" for empty). */
POKI_API const char *pokiVstrCStr(const pokiVstr *s);

/* Ensure capacity for at least `need` bytes plus NUL. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrReserve(pokiVstr *s, size_t need);

/* Append `len` bytes (may contain NULs). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrAppendLen(pokiVstr *s, const void *data, size_t len);

/* Append NUL-terminated string. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrAppend(pokiVstr *s, const char *cstr);

/* Append one byte. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrAppendChar(pokiVstr *s, char c);

/* Set contents to `len` bytes. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrSetLen(pokiVstr *s, const void *data, size_t len);

/* Set contents to C string. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiVstrSet(pokiVstr *s, const char *cstr);

/* Clear contents but keep allocation. */
POKI_API void pokiVstrClear(pokiVstr *s);

/* Append printf-formatted text. */
POKI_API POKI_WARN_UNUSED_RESULT POKI_PRINTF(2, 3) int pokiVstrAppendFmt(pokiVstr *s,
                                                                         const char *fmt, ...);

#endif /* POKI_VSTR_H */
