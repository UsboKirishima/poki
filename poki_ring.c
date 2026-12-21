/* poki_ring.c - Lock-free single-producer single-consumer byte ring.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This implements the SPSC ring from AGENTS.md section 6.5. It is safe for one
 * producer thread and one consumer thread with no locks. The producer only
 * mutates head; the consumer only mutates tail. Overruns are counted when the
 * producer would overwrite unread data.
 */

#include "poki_ring.h"

#include "poki_mem.h"

#include <string.h>

/* =============================================================================
 * Helpers
 * ==========================================================================*/

/* Round `v` up to the smallest power of two >= `v` (minimum 2).
 *
 * A power-of-two capacity lets pokiRingPush()/pokiRingPop() wrap indexes with
 * a bitwise mask (`idx & r->mask`) instead of a slower modulo instruction.
 *
 * Arguments:  v is the minimum requested capacity in bytes.
 * Returns:    power of two >= v, or the largest representable power of two on
 *             size_t overflow (caller checks `cap >= min_cap`). */
static size_t ringRoundPow2(size_t v) {
    size_t p = 1;

    if (v < 2) return 2;
    v--;
    while (p < v) {
        size_t next = p << 1;
        if (next < p) return p; /* overflow: keep largest power of two */
        p = next;
        if (p == ((size_t)1 << ((sizeof(size_t) * 8) - 1))) break;
    }
    /* Recompute cleanly from 1 so p is the smallest power of two >= original v. */
    p = 1;
    v++;
    while (p < v) {
        size_t next = p << 1;
        if (next == 0) return p;
        p = next;
    }
    return p;
}

/* =============================================================================
 * Create / free
 * ==========================================================================*/

/* Allocate a lock-free SPSC ring holding at least `min_cap` bytes.
 *
 * Arguments:  min_cap is the requested minimum capacity (> 0).
 * Returns:    initialized pokiRing pointer, or NULL on invalid arg, overflow,
 *             or OOM.
 * Ownership:  caller must release with pokiRingFree().
 * Errors:     cleans up partial allocation if backing buffer alloc fails. */
pokiRing *pokiRingCreate(size_t min_cap) {
    pokiRing *r = NULL;
    size_t cap = 0;

    if (min_cap == 0) return NULL;
    cap = ringRoundPow2(min_cap);
    if (cap == 0 || cap < min_cap) return NULL;

    r = (pokiRing *)pokiMalloc(sizeof(*r));
    if (r == NULL) return NULL;
    memset(r, 0, sizeof(*r));

    r->buf = (unsigned char *)pokiMalloc(cap);
    if (r->buf == NULL) {
        pokiFree(r);
        return NULL;
    }
    r->cap = cap;
    r->mask = cap - 1;
    atomic_init(&r->head, 0);
    atomic_init(&r->tail, 0);
    atomic_init(&r->overruns, 0);
    return r;
}

/* Free a pokiRing and its backing storage.
 *
 * Arguments:  r may be NULL (no-op).
 * Threading:  call only after producer and consumer threads have stopped. */
void pokiRingFree(pokiRing *r) {
    if (r == NULL) return;
    pokiFree(r->buf);
    r->buf = NULL;
    pokiFree(r);
}

/* =============================================================================
 * Push / pop
 * ==========================================================================*/

/* Push up to `len` bytes into the ring. Real-time safe: no allocation, no
 * locks, no syscalls. Only the producer thread may call this function.
 *
 * Memory layout. `head` and `tail` only ever grow; the physical position is
 * obtained by masking, which is why `cap` must be a power of two:
 *
 *      0                                   cap-1
 *      +-----------------------------------+
 *      |....DDDDDDDDDDDDDDDD...............|     D = unread data
 *      +-----------------------------------+
 *           ^               ^
 *           tail            head
 *
 * Arguments:  r is the ring; src points to `len` bytes to copy.
 * Returns:    number of bytes actually stored (less than `len` when the ring is
 *             full; the remainder is counted in `overruns`). Returns 0 on NULL
 *             args, len == 0, or full ring.
 * Threading:  single producer only; real-time safe. */
size_t pokiRingPush(pokiRing *r, const void *src, size_t len) {
    size_t head = 0;
    size_t tail = 0;
    size_t room = 0;
    size_t off = 0;
    size_t first = 0;
    const unsigned char *bytes = (const unsigned char *)src;

    if (r == NULL || src == NULL || len == 0) return 0;

    head = atomic_load_explicit(&r->head, memory_order_relaxed);
    tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    room = r->cap - (head - tail); /* Unsigned wrap-around is fine. */

    if (len > room) {
        atomic_fetch_add_explicit(&r->overruns, len - room, memory_order_relaxed);
        len = room;
    }
    if (len == 0) return 0;

    off = head & r->mask;
    first = r->cap - off; /* Bytes until the physical end. */
    if (first > len) first = len;
    memcpy(r->buf + off, bytes, first);
    memcpy(r->buf, bytes + first, len - first);

    /* Publish the data: pairs with the acquire load in pokiRingPop(). */
    atomic_store_explicit(&r->head, head + len, memory_order_release);
    return len;
}

/* Pop up to `len` bytes from the ring into `dst`.
 *
 * Performs at most two memcpy calls to handle wrap-around past the end of
 * r->buf, then publishes the updated `tail` with release semantics so the
 * producer sees the newly freed room.
 *
 * Arguments:  r is the ring; dst is caller-owned storage of at least `len`.
 * Returns:    number of bytes copied (0 when empty or on NULL/zero args).
 * Threading:  single consumer only; real-time safe. */
size_t pokiRingPop(pokiRing *r, void *dst, size_t len) {
    size_t head = 0;
    size_t tail = 0;
    size_t avail = 0;
    size_t off = 0;
    size_t first = 0;
    unsigned char *bytes = (unsigned char *)dst;

    if (r == NULL || dst == NULL || len == 0) return 0;

    head = atomic_load_explicit(&r->head, memory_order_acquire);
    tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    avail = head - tail;
    if (len > avail) len = avail;
    if (len == 0) return 0;

    off = tail & r->mask;
    first = r->cap - off;
    if (first > len) first = len;
    memcpy(bytes, r->buf + off, first);
    memcpy(bytes + first, r->buf, len - first);

    /* Publish consumption: pairs with acquire load in pokiRingPush(). */
    atomic_store_explicit(&r->tail, tail + len, memory_order_release);
    return len;
}

/* =============================================================================
 * Introspection
 * ==========================================================================*/

/* Return an approximate count of unread bytes currently in `r`.
 *
 * Arguments:  r may be NULL (returns 0).
 * Threading:  safe from any thread; head/tail may advance between loads. */
size_t pokiRingUsed(const pokiRing *r) {
    size_t head = 0;
    size_t tail = 0;
    if (r == NULL) return 0;
    head = atomic_load_explicit(&r->head, memory_order_acquire);
    tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    return head - tail;
}

/* Return an approximate count of free bytes available for writing.
 *
 * Arguments:  r may be NULL (returns 0). */
size_t pokiRingFreeSpace(const pokiRing *r) {
    if (r == NULL) return 0;
    return r->cap - pokiRingUsed(r);
}

/* Return the cumulative byte count dropped because the ring was full.
 *
 * Arguments:  r may be NULL (returns 0). */
size_t pokiRingOverruns(const pokiRing *r) {
    if (r == NULL) return 0;
    return atomic_load_explicit(&r->overruns, memory_order_relaxed);
}

/* Return the total fixed capacity of `r->buf` in bytes.
 *
 * Arguments:  r may be NULL (returns 0). */
size_t pokiRingCap(const pokiRing *r) {
    if (r == NULL) return 0;
    return r->cap;
}
