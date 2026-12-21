/* poki_evloop.h - epoll-based event loop.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Minimal single-threaded event loop for pokid. It multiplexes file descriptors
 * with epoll and supports monotonic timers via timerfd, wakeups via eventfd, and
 * Linux signal handling via signalfd. No busy loops: the loop blocks in epoll_wait
 * with a timeout derived from the next timer.
 */
#ifndef POKI_EVLOOP_H
#define POKI_EVLOOP_H

#include "poki_common.h"

#include <stdint.h>

/* =============================================================================
 * Event flags and callback types
 * ==========================================================================*/

/* Bitmask event flags passed to pokiEvLoopAddFd() and pokiEvFileFn. */
#define POKI_EV_READ 0x01  /* Descriptor is readable (or hung up / errored). */
#define POKI_EV_WRITE 0x02 /* Descriptor is writable without blocking. */

/* Opaque handle for an epoll-based single-threaded event loop. */
typedef struct pokiEvLoop pokiEvLoop;

/* Callback invoked when a registered file descriptor becomes ready.
 *
 * Arguments:  loop is the owning event loop.
 *             fd is the ready descriptor.
 *             events is a bitmask of POKI_EV_READ / POKI_EV_WRITE.
 *             user is the opaque pointer supplied to pokiEvLoopAddFd(). */
typedef void (*pokiEvFileFn)(pokiEvLoop *loop, int fd, unsigned events, void *user);

/* Callback invoked when a one-shot timer expires.
 *
 * Arguments:  loop is the owning event loop.
 *             timer_id is the identifier returned by pokiEvLoopAddTimer().
 *             user is the opaque pointer supplied to pokiEvLoopAddTimer(). */
typedef void (*pokiEvTimerFn)(pokiEvLoop *loop, int timer_id, void *user);

/* =============================================================================
 * Lifecycle
 * ==========================================================================*/

/* Allocate and initialize an event loop with epoll and an internal wake fd.
 *
 * Returns:    heap-allocated pokiEvLoop, or NULL on OOM or syscall failure.
 * Ownership:  caller must release with pokiEvLoopFree(). */
POKI_API pokiEvLoop *pokiEvLoopCreate(void);

/* Close all owned timer/wake/epoll fds and free the event loop.
 *
 * Arguments:  loop may be NULL (no-op). User-registered fds are NOT closed. */
POKI_API void pokiEvLoopFree(pokiEvLoop *loop);

/* =============================================================================
 * File descriptor handlers
 * ==========================================================================*/

/* Register `fd` with the loop to invoke `fn` when `events` become ready.
 *
 * Arguments:  loop is non-NULL; fd >= 0 (not already registered); events is a
 *             bitmask of POKI_EV_*; fn is non-NULL callback; user is opaque.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EBUSY, POKI_EFULL, or POKI_EIO. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiEvLoopAddFd(pokiEvLoop *loop, int fd, unsigned events,
                                                     pokiEvFileFn fn, void *user);

/* Unregister `fd` from the loop (does not close `fd`).
 *
 * Arguments:  loop is non-NULL; fd >= 0.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOTFOUND. */
POKI_API int pokiEvLoopDelFd(pokiEvLoop *loop, int fd);

/* =============================================================================
 * Timers
 * ==========================================================================*/

/* Schedule a monotonic one-shot timer firing `after_ms` milliseconds from now.
 *
 * Arguments:  loop and fn are non-NULL; after_ms is delay (0 fires ASAP).
 *             user is forwarded to `fn`.
 * Returns:    positive timer_id on success, or -1 on error / table full. */
POKI_API int pokiEvLoopAddTimer(pokiEvLoop *loop, uint64_t after_ms, pokiEvTimerFn fn, void *user);

/* Cancel and release a pending timer by its `timer_id`.
 *
 * Arguments:  loop is non-NULL; timer_id was returned by pokiEvLoopAddTimer().
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOTFOUND. */
POKI_API int pokiEvLoopDelTimer(pokiEvLoop *loop, int timer_id);

/* =============================================================================
 * Loop control and signals
 * ==========================================================================*/

/* Interrupt a blocked epoll_wait() via the internal eventfd.
 *
 * Arguments:  loop is non-NULL.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EIO.
 * Threading:  safe to call from another thread or async-signal-safe context. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiEvLoopWake(pokiEvLoop *loop);

/* Block in epoll_wait() dispatching fd, timer, and wake events until stopped.
 *
 * Arguments:  loop is non-NULL.
 * Returns:    POKI_OK when stopped cleanly, POKI_EINVAL, or POKI_EIO. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiEvLoopRun(pokiEvLoop *loop);

/* Request that pokiEvLoopRun() exit after the current dispatch batch.
 *
 * Arguments:  loop may be NULL (no-op). */
POKI_API void pokiEvLoopStop(pokiEvLoop *loop);

/* Block `signals` in the calling process and create a non-blocking signalfd.
 *
 * Arguments:  signals is an array of `count` signal numbers (e.g. SIGTERM).
 * Returns:    fd >= 0 on success, or -1 on error.
 * Ownership:  caller owns the returned fd, registers it via pokiEvLoopAddFd(),
 *             reads struct signalfd_siginfo on readiness, and closes it. */
POKI_API int pokiEvLoopCreateSignalFd(const int *signals, size_t count);

#endif /* POKI_EVLOOP_H */
