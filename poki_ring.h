/* poki_ring.h - Lock-free single-producer single-consumer byte ring.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This ring moves bytes from one producer thread to one consumer thread without
 * locks, allocation, or syscalls. It is designed for the RT audio capture path:
 * the callback pushes frames and the main/worker side pops them.
 *
 * Exactly one producer may call pokiRingPush(). Exactly one consumer may call
 * pokiRingPop(). Other functions are for setup/teardown/diagnostics.
 */
#ifndef POKI_RING_H
#define POKI_RING_H

#include "poki_common.h"

#include <stdatomic.h>
#include <stddef.h>

/* =============================================================================
 * Data structure
 * ==========================================================================*/

/* pokiRing holds the state for a lock-free SPSC byte ring.
 *
 * Explicit 64-byte padding separates read-mostly fields, producer-owned `head`,
 * and consumer-owned `tail` onto distinct cache lines without over-aligning
 * the struct beyond max_align_t (so pokiMalloc/pokiFree remain valid).
 *
 *   +----------+-----+------+----------+------+----------+------+----------+
 *   | buf/cap  | ... | pad0 |   head   | pad1 |   tail   | ovr  |  (heap)  |
 *   +----------+-----+------+----------+------+----------+------+----------+
 *        read-mostly         producer           consumer   prod/obs
 */
typedef struct pokiRing {
    unsigned char *buf;         /* Backing storage, `cap` bytes. Owned. */
    size_t cap;                 /* Capacity in bytes. Always a power of two. */
    size_t mask;                /* cap - 1; used to wrap indexes cheaply. */
    unsigned char pad_head[64]; /* Cache-line separation before head. */
    atomic_size_t head;         /* Total bytes written. Producer updates. */
    unsigned char pad_tail[64]; /* Cache-line separation before tail. */
    atomic_size_t tail;         /* Total bytes read. Consumer updates. */
    atomic_size_t overruns;     /* Bytes dropped because ring was full. */
} pokiRing;

/* =============================================================================
 * Lifecycle
 * ==========================================================================*/

/* Allocate a ring able to hold at least `min_cap` bytes (rounded to pow2).
 *
 * Arguments:  min_cap must be > 0.
 * Returns:    heap-allocated pokiRing, or NULL on invalid arg, overflow, or OOM.
 * Ownership:  caller frees with pokiRingFree(). */
POKI_API pokiRing *pokiRingCreate(size_t min_cap);

/* Free a ring and its backing buffer. NULL is a safe no-op.
 *
 * Arguments:  r may be NULL. Must not be called concurrently with push/pop. */
POKI_API void pokiRingFree(pokiRing *r);

/* =============================================================================
 * Data transfer (single producer / single consumer)
 * ==========================================================================*/

/* Push up to `len` bytes into the ring without blocking or allocating.
 *
 * Arguments:  r is the ring; src holds `len` bytes to copy.
 * Returns:    bytes actually stored (may be < len when full; drops are counted
 *             in `overruns`). Returns 0 on NULL args or full ring.
 * Threading:  producer thread only; real-time safe. */
POKI_API size_t pokiRingPush(pokiRing *r, const void *src, size_t len);

/* Pop up to `len` bytes from the ring into `dst` without blocking.
 *
 * Arguments:  r is the ring; dst receives up to `len` bytes.
 * Returns:    bytes actually copied (0 when empty or on NULL args).
 * Threading:  consumer thread only; real-time safe. */
POKI_API size_t pokiRingPop(pokiRing *r, void *dst, size_t len);

/* =============================================================================
 * Introspection
 * ==========================================================================*/

/* Return an estimate of unread bytes currently buffered in the ring.
 *
 * Arguments:  r may be NULL (returns 0).
 * Threading:  safe from any thread (approximate snapshot under concurrency). */
POKI_API size_t pokiRingUsed(const pokiRing *r);

/* Return an estimate of free bytes available for writing.
 *
 * Arguments:  r may be NULL (returns 0).
 * Threading:  safe from any thread (approximate snapshot under concurrency). */
POKI_API size_t pokiRingFreeSpace(const pokiRing *r);

/* Return the cumulative number of bytes dropped due to a full ring.
 *
 * Arguments:  r may be NULL (returns 0).
 * Threading:  safe from any thread (relaxed atomic load). */
POKI_API size_t pokiRingOverruns(const pokiRing *r);

/* Return the fixed backing-buffer capacity in bytes.
 *
 * Arguments:  r may be NULL (returns 0).
 * Threading:  immutable after creation; safe from any thread. */
POKI_API size_t pokiRingCap(const pokiRing *r);

#endif /* POKI_RING_H */
