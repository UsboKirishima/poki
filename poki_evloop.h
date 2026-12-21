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

/* Event flags. */
#define POKI_EV_READ  0x01
#define POKI_EV_WRITE 0x02

typedef struct pokiEvLoop pokiEvLoop;
typedef void (*pokiEvFileFn)(pokiEvLoop *loop, int fd, unsigned events, void *user);
typedef void (*pokiEvTimerFn)(pokiEvLoop *loop, int timer_id, void *user);

POKI_API pokiEvLoop *pokiEvLoopCreate(void);
POKI_API void pokiEvLoopFree(pokiEvLoop *loop);

/* Register/unregister fd handler. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiEvLoopAddFd(pokiEvLoop *loop, int fd, unsigned events,
                                                      pokiEvFileFn fn, void *user);
POKI_API int pokiEvLoopDelFd(pokiEvLoop *loop, int fd);

/* Add one-shot timer in milliseconds from now. Returns timer id >= 0. */
POKI_API int pokiEvLoopAddTimer(pokiEvLoop *loop, uint64_t after_ms, pokiEvTimerFn fn, void *user);
POKI_API int pokiEvLoopDelTimer(pokiEvLoop *loop, int timer_id);

/* Wake the loop from another thread/signal-safe context. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiEvLoopWake(pokiEvLoop *loop);

/* Run/stop loop. pokiEvLoopRun blocks until stopped. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiEvLoopRun(pokiEvLoop *loop);
POKI_API void pokiEvLoopStop(pokiEvLoop *loop);

/* Create a signalfd for the given signals and block them with sigprocmask.
 * Returns fd >= 0 on success, -1 on error. Caller registers it with
 * pokiEvLoopAddFd() and reads struct signalfd_siginfo on events. */
POKI_API int pokiEvLoopCreateSignalFd(const int *signals, size_t count);

#endif /* POKI_EVLOOP_H */
