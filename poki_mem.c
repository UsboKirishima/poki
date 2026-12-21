/* poki_mem.c - Allocation wrappers and checked size arithmetic.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This module is the only place in poki that calls raw malloc/calloc/realloc/
 * free. Centralizing allocation lets tests inject OOM, lets us swap allocators
 * later (jemalloc), and gives a single place to add accounting.
 *
 * Fault injection:
 *
 *   pokiMemFailAfter(n)  -> next n allocations succeed, then fail
 *
 * This is intentionally simple and global; it is used only by unit tests.
 */

#include "poki_mem.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GLIBC__) || defined(__linux__)
#include <strings.h> /* explicit_bzero may be declared here on some libcs */
#endif

/* =============================================================================
 * Fault injection / accounting state
 * ==========================================================================*/

/* fail_after counts how many allocations may still succeed. A negative value
 * means injection is disabled. Only used by tests (single-threaded). */
static int g_fail_after = -1;

/* live_count tracks currently live allocations for leak assertions in tests.
 * It is updated only by this module. */
static size_t g_live_count = 0;

/* Check whether an allocation should be forced to fail.
 * Returns 1 if the allocation must fail, 0 if it may proceed. */
static int memShouldFail(void) {
    if (g_fail_after < 0) return 0;
    if (g_fail_after == 0) return 1;
    g_fail_after--;
    return 0;
}

/* =============================================================================
 * Allocation API
 * ==========================================================================*/

/* Allocate `size` bytes. */
void *pokiMalloc(size_t size) {
    void *ptr = NULL;

    if (size == 0) return NULL;
    if (memShouldFail()) return NULL;
    ptr = malloc(size);
    if (ptr != NULL) g_live_count++;
    return ptr;
}

/* Allocate zeroed memory for count*size bytes with overflow checking. */
void *pokiCalloc(size_t count, size_t size) {
    void *ptr = NULL;
    size_t total = 0;

    if (count == 0 || size == 0) return NULL;
    if (pokiMulSize(count, size, &total) != POKI_OK) return NULL;
    if (memShouldFail()) return NULL;
    ptr = calloc(count, size);
    if (ptr != NULL) g_live_count++;
    return ptr;
}

/* Resize allocation. Preserves original pointer on failure. */
void *pokiRealloc(void *ptr, size_t size) {
    void *next = NULL;

    if (size == 0) {
        pokiFree(ptr);
        return NULL;
    }
    if (memShouldFail()) return NULL;
    next = realloc(ptr, size);
    if (next != NULL) {
        /* Only count as a new live allocation when realloc created one. */
        if (ptr == NULL) g_live_count++;
    }
    return next;
}

/* Free memory. NULL is safe. */
void pokiFree(void *ptr) {
    if (ptr == NULL) return;
    if (g_live_count > 0) g_live_count--;
    free(ptr);
}

/* Duplicate a NUL-terminated string. */
char *pokiStrdup(const char *s) {
    size_t len = 0;
    char *copy = NULL;

    if (s == NULL) return NULL;
    len = strlen(s);
    copy = (char *)pokiMalloc(len + 1);
    if (copy == NULL) return NULL;
    memcpy(copy, s, len + 1);
    return copy;
}

/* =============================================================================
 * Checked arithmetic
 * ==========================================================================*/

/* Multiply a*b into *out with overflow checking. */
int pokiMulSize(size_t a, size_t b, size_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    if (out == NULL) return POKI_EINVAL;
    if (__builtin_mul_overflow(a, b, out)) return POKI_EINVAL;
    return POKI_OK;
#else
    if (out == NULL) return POKI_EINVAL;
    if (a != 0 && b > (SIZE_MAX / a)) return POKI_EINVAL;
    *out = a * b;
    return POKI_OK;
#endif
}

/* Add a+b into *out with overflow checking. */
int pokiAddSize(size_t a, size_t b, size_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    if (out == NULL) return POKI_EINVAL;
    if (__builtin_add_overflow(a, b, out)) return POKI_EINVAL;
    return POKI_OK;
#else
    if (out == NULL) return POKI_EINVAL;
    if (b > (SIZE_MAX - a)) return POKI_EINVAL;
    *out = a + b;
    return POKI_OK;
#endif
}

/* =============================================================================
 * Secure memory
 * ==========================================================================*/

/* Wipe memory so the compiler cannot elide the store. */
void pokiZeroSecure(void *ptr, size_t len) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;

    if (p == NULL || len == 0) return;
#if defined(__STDC_LIB_EXT1__)
    /* bounds-checking interface when available. */
    memset_s(ptr, len, 0, len);
#elif defined(__GLIBC__) && defined(__GLIBC_MINOR__) &&                                            \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 25))
    explicit_bzero(ptr, len);
    return;
#endif
    /* Portable fallback: volatile stores defeat dead-store elimination. */
    while (len--) {
        *p++ = 0;
    }
}

/* =============================================================================
 * Test fault injection
 * ==========================================================================*/

/* Configure allocation failure injection for tests. */
void pokiMemFailAfter(int fail_after) {
    g_fail_after = fail_after;
}

/* Reset fault injection. */
void pokiMemFailReset(void) {
    g_fail_after = -1;
}

/* Return number of live allocations tracked by the wrapper. */
size_t pokiMemLiveCount(void) {
    return g_live_count;
}
