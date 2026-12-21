/* poki_mem.h - Allocation wrappers and checked size arithmetic.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * All heap allocation in poki goes through this module. This gives us one
 * choke point for: OOM handling policy, allocator replacement (jemalloc/malloc),
 * test fault injection, and leak/sanitizer friendliness.
 *
 * Library code returns POKI_ENOMEM on allocation failure; it never aborts.
 * The daemon main() may decide to exit on OOM, but that is a policy choice
 * above this layer.
 */
#ifndef POKI_MEM_H
#define POKI_MEM_H

#include "poki_common.h"

#include <stddef.h>

/* =============================================================================
 * Allocation API
 * ==========================================================================*/

/* Allocate `size` bytes. Returns NULL on failure or when size == 0.
 * Ownership: caller frees with pokiFree(). */
POKI_API void *pokiMalloc(size_t size);

/* Allocate zeroed memory for `count` objects of `size` bytes. Checks for
 * multiplication overflow. Returns NULL on failure or when either is 0. */
POKI_API void *pokiCalloc(size_t count, size_t size);

/* Resize allocation `ptr` to `size` bytes. If ptr is NULL behaves like
 * pokiMalloc(). If size is 0 frees ptr and returns NULL. On failure returns
 * NULL and leaves the original pointer valid (standard realloc contract is
 * preserved by the wrapper). */
POKI_API void *pokiRealloc(void *ptr, size_t size);

/* Free memory allocated by pokiMalloc/Calloc/Realloc. NULL is safe. */
POKI_API void pokiFree(void *ptr);

/* Duplicate a NUL-terminated string. Returns NULL on OOM or if s is NULL.
 * Ownership: caller frees with pokiFree(). */
POKI_API char *pokiStrdup(const char *s);

/* =============================================================================
 * Checked arithmetic
 * ==========================================================================*/

/* Multiply a*b into *out with overflow checking.
 * Returns POKI_OK or POKI_EINVAL on overflow/NULL out. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiMulSize(size_t a, size_t b, size_t *out);

/* Add a+b into *out with overflow checking.
 * Returns POKI_OK or POKI_EINVAL on overflow/NULL out. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAddSize(size_t a, size_t b, size_t *out);

/* =============================================================================
 * Secure memory
 * ==========================================================================*/

/* Wipe `len` bytes at `ptr` in a way the compiler must not elide.
 * Use for secrets (keys/tokens) before freeing. NULL/len==0 is safe. */
POKI_API void pokiZeroSecure(void *ptr, size_t len);

/* =============================================================================
 * Test fault injection
 * ==========================================================================*/

/* Configure allocation failure injection for tests.
 *
 * When enabled, the next `fail_after` successful allocations succeed, then the
 * following allocation fails (returns NULL). `fail_after` counts down; a
 * negative value disables injection. This is global test-only state.
 *
 * Threading: not thread-safe; use only in single-threaded tests. */
POKI_API void pokiMemFailAfter(int fail_after);

/* Reset fault injection (disables it). */
POKI_API void pokiMemFailReset(void);

/* Return number of live allocations tracked by the wrapper (debug/tests). */
POKI_API size_t pokiMemLiveCount(void);

#endif /* POKI_MEM_H */
