/* poki_vstr.c - Small dynamic string.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * A minimal growable string. It is not a drop-in sds; it is a small,
 * self-contained buffer that covers the needs of config parsing and IPC.
 * Growth uses checked arithmetic and pokiMalloc/pokiRealloc.
 */

#include "poki_vstr.h"

#include "poki_mem.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* =============================================================================
 * Helpers
 * ==========================================================================*/

/* Return a static empty string for uninitialized or NULL pokiVstr pointers.
 *
 * Returns:    pointer to static "" (never NULL). */
static const char *vstrEmpty(void) {
    return "";
}

/* Grow `s->data` so it can hold at least `need` bytes plus a NUL terminator.
 *
 * Uses geometric doubling starting from 32 bytes to achieve amortized O(1)
 * single-byte appends. All capacity math uses checked arithmetic so hostile
 * lengths cannot wrap and allocate a tiny buffer.
 *
 * Arguments:  s is non-NULL; need must be >= s->len.
 * Returns:    POKI_OK, POKI_EINVAL on invalid arg/overflow, or POKI_ENOMEM.
 * Errors:     on failure s->data, s->len, and s->cap remain unchanged. */
static int vstrGrow(pokiVstr *s, size_t need) {
    size_t cap = 0;
    size_t want = 0;
    char *next = NULL;

    if (s == NULL) return POKI_EINVAL;
    if (need < s->len) return POKI_EINVAL; /* would shrink unexpectedly */
    if (pokiAddSize(need, 1, &want) != POKI_OK) return POKI_EINVAL;

    cap = (s->cap == 0) ? 32 : s->cap;
    while (cap < want) {
        size_t grown = 0;
        if (pokiMulSize(cap, 2, &grown) != POKI_OK) {
            cap = want;
            break;
        }
        cap = grown;
    }
    if (cap < want) cap = want;

    next = (char *)pokiRealloc(s->data, cap);
    if (next == NULL) return POKI_ENOMEM;
    s->data = next;
    s->cap = cap;
    return POKI_OK;
}

/* =============================================================================
 * Lifecycle
 * ==========================================================================*/

/* Initialize `s` to an empty string with no heap allocation.
 *
 * Arguments:  s is caller-owned storage (NULL is ignored). */
void pokiVstrInit(pokiVstr *s) {
    if (s == NULL) return;
    s->data = NULL;
    s->len = 0;
    s->cap = 0;
}

/* Free `s->data` (if allocated) and reset `s` back to the empty state.
 *
 * Arguments:  s may be NULL (no-op). */
void pokiVstrFree(pokiVstr *s) {
    if (s == NULL) return;
    pokiFree(s->data);
    s->data = NULL;
    s->len = 0;
    s->cap = 0;
}

/* =============================================================================
 * Accessors
 * ==========================================================================*/

/* Return the byte length stored in `s`, excluding the NUL terminator.
 *
 * Arguments:  s may be NULL (returns 0). */
size_t pokiVstrLen(const pokiVstr *s) {
    if (s == NULL) return 0;
    return s->len;
}

/* Return a NUL-terminated C string view of `s` (never NULL).
 *
 * Arguments:  s may be NULL (returns "").
 * Ownership:  borrowed pointer valid until the next mutating call or free. */
const char *pokiVstrCStr(const pokiVstr *s) {
    if (s == NULL || s->data == NULL) return vstrEmpty();
    return s->data;
}

/* =============================================================================
 * Mutation
 * ==========================================================================*/

/* Preallocate storage for at least `need` data bytes plus a NUL terminator.
 *
 * Arguments:  s is non-NULL; need is target byte count.
 * Returns:    POKI_OK if capacity is already sufficient or growth succeeded;
 *             POKI_EINVAL or POKI_ENOMEM on failure. */
int pokiVstrReserve(pokiVstr *s, size_t need) {
    if (s == NULL) return POKI_EINVAL;
    if (need <= s->len) return POKI_OK;
    return vstrGrow(s, need);
}

/* Append `len` raw bytes (binary-safe, may contain NULs) to `s`.
 *
 * Arguments:  s is non-NULL; data holds `len` bytes (may be NULL if len == 0).
 * Returns:    POKI_OK, POKI_EINVAL (NULL/overflow), or POKI_ENOMEM.
 * Errors:     leaves `s` unchanged if checked arithmetic or growth fails. */
int pokiVstrAppendLen(pokiVstr *s, const void *data, size_t len) {
    size_t need = 0;
    int rc = POKI_OK;

    if (s == NULL) return POKI_EINVAL;
    if (len == 0) return POKI_OK;
    if (data == NULL) return POKI_EINVAL;
    if (pokiAddSize(s->len, len, &need) != POKI_OK) return POKI_EINVAL;
    rc = vstrGrow(s, need);
    if (rc != POKI_OK) return rc;
    memcpy(s->data + s->len, data, len);
    s->len = need;
    s->data[s->len] = '\0';
    return POKI_OK;
}

/* Append a NUL-terminated C string to `s`.
 *
 * Arguments:  s and cstr are non-NULL.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOMEM. */
int pokiVstrAppend(pokiVstr *s, const char *cstr) {
    if (cstr == NULL) return POKI_EINVAL;
    return pokiVstrAppendLen(s, cstr, strlen(cstr));
}

/* Append a single byte `c` to `s`.
 *
 * Arguments:  s is non-NULL; c is the byte to append.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOMEM. */
int pokiVstrAppendChar(pokiVstr *s, char c) {
    return pokiVstrAppendLen(s, &c, 1);
}

/* Reset `s` to empty and copy `len` raw bytes into it, reusing capacity.
 *
 * Arguments:  s is non-NULL; data may be NULL only if len == 0.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOMEM.
 * Errors:     if append fails after clearing, `s` is left validly empty. */
int pokiVstrSetLen(pokiVstr *s, const void *data, size_t len) {
    if (s == NULL) return POKI_EINVAL;
    s->len = 0;
    if (s->data != NULL) s->data[0] = '\0';
    if (len == 0) return POKI_OK;
    return pokiVstrAppendLen(s, data, len);
}

/* Replace contents of `s` with a NUL-terminated C string.
 *
 * Arguments:  s and cstr are non-NULL.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOMEM. */
int pokiVstrSet(pokiVstr *s, const char *cstr) {
    if (cstr == NULL) return POKI_EINVAL;
    return pokiVstrSetLen(s, cstr, strlen(cstr));
}

/* Reset `s` to length 0 while keeping its heap buffer for future reuse.
 *
 * Arguments:  s may be NULL (no-op). */
void pokiVstrClear(pokiVstr *s) {
    if (s == NULL) return;
    s->len = 0;
    if (s->data != NULL) s->data[0] = '\0';
}

/* Append printf-formatted text to `s`.
 *
 * Pass 1 calls vsnprintf(NULL, 0, ...) to measure the exact byte count;
 * pass 2 writes directly into the grown buffer with no temporary heap copy.
 *
 * Arguments:  s and fmt are non-NULL, followed by printf arguments.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO (vsnprintf error), or POKI_ENOMEM.
 * Errors:     on failure `s` is left unchanged. */
int pokiVstrAppendFmt(pokiVstr *s, const char *fmt, ...) {
    va_list ap;
    va_list ap2;
    int n = 0;
    size_t need = 0;
    int rc = POKI_OK;

    if (s == NULL || fmt == NULL) return POKI_EINVAL;

    va_start(ap, fmt);
    va_copy(ap2, ap);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return POKI_EIO;
    }

    if (pokiAddSize(s->len, (size_t)n, &need) != POKI_OK) {
        va_end(ap2);
        return POKI_EINVAL;
    }
    rc = vstrGrow(s, need);
    if (rc != POKI_OK) {
        va_end(ap2);
        return rc;
    }
    (void)vsnprintf(s->data + s->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    s->len = need;
    return POKI_OK;
}
