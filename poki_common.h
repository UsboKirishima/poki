/* poki_common.h - Common definitions shared by all poki modules.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This header is the small root dependency for the whole codebase. It defines
 * the status codes every fallible function returns, the attribute macros that
 * keep gcc and clang warning behavior consistent, the version, and the assert
 * macros used to guard invariants. Nothing here performs I/O or allocates.
 *
 * Error convention (Redis-style, section 7.2):
 *
 *   - Functions return int: POKI_OK (0) on success, or a negative POKI_E* code.
 *   - Data is returned through out-parameters, never as a magic pointer.
 *   - pokiStrError(code) turns a code into a stable, human-readable string.
 */
#ifndef POKI_COMMON_H
#define POKI_COMMON_H

#include <stddef.h>

/* =============================================================================
 * Version
 * ==========================================================================*/

/* Semantic version of the library/daemon pair. Keep in sync with tags. */
#define POKI_VERSION_MAJOR 0
#define POKI_VERSION_MINOR 1
#define POKI_VERSION_PATCH 0
#define POKI_VERSION_STRING "0.1.0-dev"

/* =============================================================================
 * Status codes
 * ==========================================================================*/

/* pokiErr enumerates every status code a public function may return.
 * POKI_OK is zero; all errors are negative so callers can write:
 *
 *     int rc = pokiSomething(...);
 *     if (rc != POKI_OK) return rc;
 *
 * The table in poki_common.c must stay in the same order as this enum. */
enum pokiErr {
    POKI_OK = 0,         /* Success. */
    POKI_EINVAL = -1,    /* Invalid argument or invalid input. */
    POKI_ENOMEM = -2,    /* Allocation failed (out of memory). */
    POKI_EIO = -3,       /* I/O or system call failed. */
    POKI_ETIMEOUT = -4,  /* Operation timed out. */
    POKI_EPERM = -5,     /* Permission denied / policy violation. */
    POKI_EPARSE = -6,    /* Parse error (config/protocol/text). */
    POKI_ENOTFOUND = -7, /* Requested item does not exist. */
    POKI_EFULL = -8,     /* Buffer/queue is full. */
    POKI_EBUSY = -9,     /* Resource is busy / would block. */
    POKI_ESTATE = -10    /* Invalid state for this operation. */
};

/* =============================================================================
 * Attribute / portability macros
 * ==========================================================================*/

/* POKI_API marks public library symbols. The build uses -fvisibility=hidden so
 * only symbols annotated with this macro are exported from libpoki. */
#if defined(__GNUC__) || defined(__clang__)
#define POKI_API __attribute__((visibility("default")))
#else
#define POKI_API
#endif

/* POKI_WARN_UNUSED_RESULT makes ignoring a fallible return a warning (CI turns
 * warnings into errors). Use on every function returning an int status. */
#if defined(__GNUC__) || defined(__clang__)
#define POKI_WARN_UNUSED_RESULT __attribute__((warn_unused_result))
#else
#define POKI_WARN_UNUSED_RESULT
#endif

/* POKI_PRINTF enables format-string checking for log/format helpers. */
#if defined(__GNUC__) || defined(__clang__)
#define POKI_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define POKI_PRINTF(fmt, args)
#endif

/* POKI_NONNULL documents pointer arguments that must not be NULL. */
#if defined(__GNUC__) || defined(__clang__)
#define POKI_NONNULL(...) __attribute__((nonnull(__VA_ARGS__)))
#else
#define POKI_NONNULL(...)
#endif

/* POKI_NORETURN marks functions that never return (e.g. assert abort). */
#if defined(__GNUC__) || defined(__clang__)
#define POKI_NORETURN __attribute__((noreturn))
#else
#define POKI_NORETURN
#endif

/* POKI_UNUSED silences warnings for intentionally unused values. */
#define POKI_UNUSED(x) ((void)(x))

/* POKI_LIKELY / POKI_UNLIKELY hint the hot path. Use only with evidence. */
#if defined(__GNUC__) || defined(__clang__)
#define POKI_LIKELY(x) (__builtin_expect(!!(x), 1))
#define POKI_UNLIKELY(x) (__builtin_expect(!!(x), 0))
#else
#define POKI_LIKELY(x) (x)
#define POKI_UNLIKELY(x) (x)
#endif

/* =============================================================================
 * Assertions
 * ==========================================================================*/

/* pokiPanic logs an invariant violation and aborts. It is always compiled in
 * (even in release) because a broken invariant means the program cannot be
 * trusted to continue. Use it only for programmer errors, never for bad input.
 *
 * Arguments:  msg is a static description, file/line identify the location.
 * Returns:    never.
 * Threading:  safe to call from any thread; writes to stderr. */
POKI_API POKI_NORETURN void pokiPanic(const char *msg, const char *file, int line);

/* pokiAssert checks an invariant that must always hold. On failure it calls
 * pokiPanic(). The condition is always evaluated (no side-effect surprises).
 * Use for programmer errors/broken invariants; return POKI_E* for runtime
 * errors such as invalid input or I/O failures. */
#define pokiAssert(cond)                                                                           \
    do {                                                                                           \
        if (POKI_UNLIKELY(!(cond))) {                                                              \
            pokiPanic("assertion failed: " #cond, __FILE__, __LINE__);                             \
        }                                                                                          \
    } while (0)

/* pokiDebugAssert is for expensive checks. It compiles out when NDEBUG is
 * defined (release builds) so hot paths are not burdened in production. */
#ifndef NDEBUG
#define pokiDebugAssert(cond) pokiAssert(cond)
#else
#define pokiDebugAssert(cond) ((void)0)
#endif

/* =============================================================================
 * Error strings
 * ==========================================================================*/

/* Return a stable, human-readable string for a POKI_* status code.
 *
 * Arguments:  code is a POKI_OK / POKI_E* value.
 * Returns:    a constant string; never NULL. Unknown codes return "unknown error".
 * Ownership:  returned pointer is static storage, must not be freed.
 * Threading:  read-only, safe from any thread.
 * Cost:       O(1). */
POKI_API const char *pokiStrError(int code);

/* Return the poki version string (e.g. "0.1.0-dev").
 *
 * Returns:    a constant static string; never NULL.
 * Ownership:  static storage, must not be freed. */
POKI_API const char *pokiVersion(void);

#endif /* POKI_COMMON_H */
