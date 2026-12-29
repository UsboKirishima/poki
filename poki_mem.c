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

#include <stdatomic.h>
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
 * It is atomic because the daemon's worker thread also allocates through this
 * wrapper while tests or the main thread may read the counter. */
static _Atomic size_t g_live_count = 0;

/* Check whether fault injection should fail the current allocation attempt.
 *
 * When g_fail_after is negative, injection is disabled. When it reaches zero,
 * every subsequent allocation fails until pokiMemFailReset() is called. When
 * positive, it counts down once per permitted allocation.
 *
 * Returns:    1 if the caller must simulate OOM (return NULL), 0 otherwise.
 * Threading:  test-only, not thread-safe. */
static int memShouldFail(void) {
    if (g_fail_after < 0) return 0;
    if (g_fail_after == 0) return 1;
    g_fail_after--;
    return 0;
}

/* =============================================================================
 * Allocation API
 * ==========================================================================*/

/* Allocate `size` uninitialized bytes through the central allocator choke point.
 *
 * Arguments:  size is the number of bytes requested. Zero is rejected to avoid
 *             implementation-defined malloc(0) behavior.
 * Returns:    pointer to at least `size` bytes, or NULL on size == 0, injected
 *             fault, or OOM.
 * Ownership:  caller owns the block and must release it with pokiFree().
 * Threading:  safe when fault injection and live-count checks are unused. */
void *pokiMalloc(size_t size) {
    void *ptr = NULL;

    if (size == 0) return NULL;
    if (memShouldFail()) return NULL;
    ptr = malloc(size);
    if (ptr != NULL) atomic_fetch_add_explicit(&g_live_count, 1, memory_order_relaxed);
    return ptr;
}

/* Allocate zero-initialized storage for `count` elements of `size` bytes.
 *
 * Performs an explicit overflow check via pokiMulSize() before calling calloc
 * so callers never rely on libc-specific overflow handling.
 *
 * Arguments:  count is the number of elements; size is each element's width.
 * Returns:    pointer to zeroed storage, or NULL if count/size is 0, count*size
 *             overflows size_t, fault injection triggers, or OOM.
 * Ownership:  caller owns the block and must release it with pokiFree(). */
void *pokiCalloc(size_t count, size_t size) {
    void *ptr = NULL;
    size_t total = 0;

    if (count == 0 || size == 0) return NULL;
    if (pokiMulSize(count, size, &total) != POKI_OK) return NULL;
    if (memShouldFail()) return NULL;
    ptr = calloc(count, size);
    if (ptr != NULL) atomic_fetch_add_explicit(&g_live_count, 1, memory_order_relaxed);
    return ptr;
}

/* Resize an existing allocation (or allocate when `ptr` is NULL).
 *
 * Preserves the standard realloc failure contract: when resizing fails, the
 * original pointer remains valid and g_live_count is unchanged.
 *
 * Arguments:  ptr is an allocation from pokiMalloc/Calloc/Realloc, or NULL.
 *             size is the new byte size; 0 frees ptr and returns NULL.
 * Returns:    pointer to resized storage, or NULL on failure / size == 0.
 * Ownership:  on success the caller owns the returned pointer (and must not
 *             use the old ptr). On failure the caller still owns old ptr. */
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
        if (ptr == NULL) atomic_fetch_add_explicit(&g_live_count, 1, memory_order_relaxed);
    }
    return next;
}

/* Release memory previously obtained from pokiMalloc/Calloc/Realloc.
 *
 * Arguments:  ptr may be NULL (no-op).
 * Ownership:  transfers ownership back to the allocator. Callers should set
 *             long-lived pointers to NULL after freeing. */
void pokiFree(void *ptr) {
    if (ptr == NULL) return;
    if (atomic_load_explicit(&g_live_count, memory_order_relaxed) > 0)
        atomic_fetch_sub_explicit(&g_live_count, 1, memory_order_relaxed);
    free(ptr);
}

/* Duplicate a NUL-terminated string into a new heap allocation.
 *
 * Arguments:  s is the source string; may be NULL.
 * Returns:    heap copy including NUL terminator, or NULL if s is NULL or OOM.
 * Ownership:  caller frees the returned string with pokiFree().
 * Cost:       O(strlen(s)), one allocation. */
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

/* Multiply `a * b` and store the result in `*out`, detecting size_t overflow.
 *
 * Uses compiler overflow builtins on GCC/Clang and a division-based portable
 * fallback elsewhere so allocation-size math can never wrap silently.
 *
 * Arguments:  a, b are unsigned operands; out receives the product (non-NULL).
 * Returns:    POKI_OK on success, or POKI_EINVAL on NULL out or overflow.
 * Errors:     on failure *out is left unchanged. */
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

/* Add `a + b` and store the result in `*out`, detecting size_t overflow.
 *
 * Uses compiler overflow builtins on GCC/Clang and a subtraction-based
 * portable fallback elsewhere.
 *
 * Arguments:  a, b are unsigned operands; out receives the sum (non-NULL).
 * Returns:    POKI_OK on success, or POKI_EINVAL on NULL out or overflow.
 * Errors:     on failure *out is left unchanged. */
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

/* Overwrite `len` bytes at `ptr` with zeros without dead-store elimination.
 *
 * Uses memset_s when C11 Annex K is available, explicit_bzero on glibc >= 2.25,
 * and a volatile byte loop as a portable fallback. Call before freeing buffers
 * that may hold secrets (API keys, tokens, credentials).
 *
 * Arguments:  ptr is the buffer to wipe (NULL is a no-op); len is byte count.
 * Threading:  safe for caller-owned memory. */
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

/* Arm allocation fault injection for single-threaded unit tests.
 *
 * Arguments:  fail_after is the number of allocations allowed to succeed
 *             before failing all subsequent ones. Negative disables injection.
 * Threading:  not thread-safe; test code only. */
void pokiMemFailAfter(int fail_after) {
    g_fail_after = fail_after;
}

/* Disable allocation fault injection (restores normal allocation behavior).
 *
 * Threading:  not thread-safe; test code only. */
void pokiMemFailReset(void) {
    g_fail_after = -1;
}

/* Return the number of currently live allocations tracked by this wrapper.
 *
 * Tests snapshot this before and after an operation to detect leaks without
 * requiring an external tool.
 *
 * Returns:    current g_live_count.
 * Threading:  not thread-safe; test code only. */
size_t pokiMemLiveCount(void) {
    return atomic_load_explicit(&g_live_count, memory_order_relaxed);
}
