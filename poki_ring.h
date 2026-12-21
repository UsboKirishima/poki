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

/* Opaque ring type.
 *
 * Explicit 64-byte padding separates read-mostly fields, producer-owned `head`,
 * and consumer-owned `tail` onto distinct cache lines without over-aligning
 * the struct beyond max_align_t (so pokiMalloc/pokiFree remain valid). */
typedef struct pokiRing {
    unsigned char *buf;         /* Backing storage, `cap` bytes. */
    size_t cap;                 /* Capacity, power of two. */
    size_t mask;                /* cap - 1. */
    unsigned char pad_head[64]; /* Cache-line separation before head. */
    atomic_size_t head;         /* Total bytes written. Producer only. */
    unsigned char pad_tail[64]; /* Cache-line separation before tail. */
    atomic_size_t tail;         /* Total bytes read. Consumer only. */
    atomic_size_t overruns;     /* Bytes dropped because ring was full. */
} pokiRing;

/* Create a ring with capacity >= min_cap rounded up to power of two.
 * Returns NULL on invalid arg or OOM. */
POKI_API pokiRing *pokiRingCreate(size_t min_cap);

/* Free ring. NULL is safe. */
POKI_API void pokiRingFree(pokiRing *r);

/* Push up to len bytes. Real-time safe.
 * Returns number of bytes stored (may be < len when full). */
POKI_API size_t pokiRingPush(pokiRing *r, const void *src, size_t len);

/* Pop up to len bytes.
 * Returns number of bytes read. */
POKI_API size_t pokiRingPop(pokiRing *r, void *dst, size_t len);

/* Return bytes currently available to read. */
POKI_API size_t pokiRingUsed(const pokiRing *r);

/* Return free bytes available for writing. */
POKI_API size_t pokiRingFreeSpace(const pokiRing *r);

/* Return total dropped bytes since creation. */
POKI_API size_t pokiRingOverruns(const pokiRing *r);

/* Return capacity in bytes. */
POKI_API size_t pokiRingCap(const pokiRing *r);

#endif /* POKI_RING_H */
