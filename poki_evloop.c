/* poki_evloop.c - epoll-based event loop.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This is a small Linux event loop built on epoll. Timers use timerfd
 * (CLOCK_MONOTONIC) and wakeups use eventfd so the loop can be interrupted
 * without busy polling. Signals are handled by registering a signalfd with
 * pokiEvLoopAddFd() (see pokiEvLoopAddSignalFd helper).
 */

#include "poki_evloop.h"
#include "poki_mem.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

/* =============================================================================
 * Limits and internal structures
 * ==========================================================================*/

/* Maximum epoll events drained per epoll_wait() syscall. */
#define POKI_EV_MAX 64

/* Maximum concurrently registered file descriptors (includes wake and timers). */
#define POKI_EV_MAX_FDS 256

/* Maximum concurrently active one-shot timers. */
#define POKI_EV_MAX_TIMERS 64

/* One registered file-descriptor slot in pokiEvLoop.fds. */
typedef struct pokiEvFd {
    int used;        /* 1 when slot holds an active registration, 0 when free. */
    int fd;          /* Registered descriptor (not owned by the loop). */
    unsigned events; /* Requested POKI_EV_* bitmask. */
    pokiEvFileFn fn; /* Callback invoked when fd becomes ready. */
    void *user;      /* Opaque caller context passed to `fn`. */
} pokiEvFd;

/* One active monotonic one-shot timer slot in pokiEvLoop.timers. */
typedef struct pokiEvTimer {
    int used;         /* 1 when slot holds a live timerfd, 0 when free. */
    int id;           /* Monotonically assigned positive timer identifier. */
    int fd;           /* Owned timerfd descriptor (closed on cancel/free). */
    pokiEvTimerFn fn; /* Callback invoked once when timer expires. */
    void *user;       /* Opaque caller context passed to `fn`. */
} pokiEvTimer;

/* Concrete event-loop state (opaque in poki_evloop.h). */
struct pokiEvLoop {
    int epfd;                               /* Owned epoll instance fd. */
    int wake_fd;                            /* Owned eventfd used to wake epoll_wait. */
    int running;                            /* 1 while executing pokiEvLoopRun(). */
    int stop;                               /* Set to 1 by pokiEvLoopStop() to exit. */
    int next_timer_id;                      /* Next ID assigned to a new timer (>= 1). */
    pokiEvFd fds[POKI_EV_MAX_FDS];          /* Fixed table of fd handler slots. */
    pokiEvTimer timers[POKI_EV_MAX_TIMERS]; /* Fixed table of active timer slots. */
};

/* =============================================================================
 * Internal helpers
 * ==========================================================================*/

/* Find the active fd slot matching `fd`.
 *
 * Arguments:  loop is non-NULL; fd is descriptor to search for.
 * Returns:    pointer to matching pokiEvFd slot, or NULL if not registered. */
static pokiEvFd *findFd(pokiEvLoop *loop, int fd) {
    int i = 0;
    for (i = 0; i < POKI_EV_MAX_FDS; i++) {
        if (loop->fds[i].used && loop->fds[i].fd == fd) return &loop->fds[i];
    }
    return NULL;
}

/* Return the first free slot in `loop->fds`, or NULL when the table is full.
 *
 * Arguments:  loop is non-NULL.
 * Returns:    pointer to unused pokiEvFd slot, or NULL if POKI_EV_MAX_FDS used. */
static pokiEvFd *allocFd(pokiEvLoop *loop) {
    int i = 0;
    for (i = 0; i < POKI_EV_MAX_FDS; i++) {
        if (!loop->fds[i].used) return &loop->fds[i];
    }
    return NULL;
}

/* Internal fd callback that drains the eventfd counter after a wakeup.
 *
 * Arguments:  loop, events, user are unused; fd is loop->wake_fd. */
static void wakeHandler(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    uint64_t v = 0;
    ssize_t n = 0;
    (void)loop;
    (void)events;
    (void)user;
    /* Drain eventfd; value is irrelevant. */
    while ((n = read(fd, &v, sizeof(v))) > 0) {
    }
    (void)n;
}

/* =============================================================================
 * Lifecycle
 * ==========================================================================*/

/* Allocate and initialize an epoll event loop with an internal wake eventfd.
 *
 * Uses CLOEXEC on all created descriptors so exec'd children never inherit
 * internal loop fds.
 *
 * Returns:    initialized pokiEvLoop, or NULL on OOM or syscall error.
 * Ownership:  caller frees with pokiEvLoopFree(). */
pokiEvLoop *pokiEvLoopCreate(void) {
    pokiEvLoop *loop = (pokiEvLoop *)pokiMalloc(sizeof(*loop));
    if (loop == NULL) return NULL;
    memset(loop, 0, sizeof(*loop));
    loop->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (loop->epfd < 0) {
        pokiFree(loop);
        return NULL;
    }
    loop->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (loop->wake_fd < 0) {
        close(loop->epfd);
        pokiFree(loop);
        return NULL;
    }
    loop->next_timer_id = 1;
    if (pokiEvLoopAddFd(loop, loop->wake_fd, POKI_EV_READ, wakeHandler, NULL) != POKI_OK) {
        close(loop->wake_fd);
        close(loop->epfd);
        pokiFree(loop);
        return NULL;
    }
    return loop;
}

/* Close all loop-owned timer, wake, and epoll descriptors and free `loop`.
 *
 * Arguments:  loop may be NULL (no-op). Caller-owned fds remain open. */
void pokiEvLoopFree(pokiEvLoop *loop) {
    int i = 0;
    if (loop == NULL) return;
    for (i = 0; i < POKI_EV_MAX_TIMERS; i++) {
        if (loop->timers[i].used) {
            (void)pokiEvLoopDelFd(loop, loop->timers[i].fd);
            close(loop->timers[i].fd);
            loop->timers[i].used = 0;
        }
    }
    if (loop->wake_fd >= 0) {
        (void)pokiEvLoopDelFd(loop, loop->wake_fd);
        close(loop->wake_fd);
    }
    if (loop->epfd >= 0) close(loop->epfd);
    pokiFree(loop);
}

/* =============================================================================
 * File descriptor registration
 * ==========================================================================*/

/* Add `fd` to the epoll set and store its handler in `loop->fds`.
 *
 * Arguments:  loop is non-NULL; fd >= 0; events is POKI_EV_* mask; fn is
 *             non-NULL callback; user is opaque pointer forwarded to `fn`.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EBUSY (already added), POKI_EFULL,
 *             or POKI_EIO (epoll_ctl failure). */
int pokiEvLoopAddFd(pokiEvLoop *loop, int fd, unsigned events, pokiEvFileFn fn, void *user) {
    struct epoll_event ev;
    pokiEvFd *slot = NULL;
    if (loop == NULL || fd < 0 || fn == NULL) return POKI_EINVAL;
    if (findFd(loop, fd) != NULL) return POKI_EBUSY;
    slot = allocFd(loop);
    if (slot == NULL) return POKI_EFULL;
    memset(&ev, 0, sizeof(ev));
    ev.data.fd = fd;
    if (events & POKI_EV_READ) ev.events |= EPOLLIN;
    if (events & POKI_EV_WRITE) ev.events |= EPOLLOUT;
    if (epoll_ctl(loop->epfd, EPOLL_CTL_ADD, fd, &ev) != 0) return POKI_EIO;
    slot->used = 1;
    slot->fd = fd;
    slot->events = events;
    slot->fn = fn;
    slot->user = user;
    return POKI_OK;
}

/* Remove `fd` from epoll and clear its handler slot (does not close `fd`).
 *
 * Arguments:  loop is non-NULL; fd >= 0.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOTFOUND. */
int pokiEvLoopDelFd(pokiEvLoop *loop, int fd) {
    pokiEvFd *slot = NULL;
    if (loop == NULL || fd < 0) return POKI_EINVAL;
    slot = findFd(loop, fd);
    if (slot == NULL) return POKI_ENOTFOUND;
    (void)epoll_ctl(loop->epfd, EPOLL_CTL_DEL, fd, NULL);
    slot->used = 0;
    slot->fd = -1;
    slot->fn = NULL;
    slot->user = NULL;
    slot->events = 0;
    return POKI_OK;
}

/* =============================================================================
 * One-shot monotonic timers
 * ==========================================================================*/

/* Internal fd handler invoked when a timerfd fires; dispatches and frees it.
 *
 * Arguments:  loop is owning loop; fd is timerfd; events is unused; user
 *             points to the pokiEvTimer slot. */
static void timerFdHandler(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    pokiEvTimer *t = (pokiEvTimer *)user;
    uint64_t expirations = 0;
    ssize_t n = 0;
    (void)events;
    if (t == NULL || !t->used) return;
    n = read(fd, &expirations, sizeof(expirations));
    if (n < 0) return;
    if (t->fn) t->fn(loop, t->id, t->user);
    /* one-shot timer */
    (void)pokiEvLoopDelTimer(loop, t->id);
}

/* Arm a CLOCK_MONOTONIC one-shot timer firing after `after_ms` milliseconds.
 *
 * Maps `after_ms == 0` to 1 ns because timerfd_settime() treats a zero
 * it_value as disarming the timer.
 *
 * Arguments:  loop and fn are non-NULL; after_ms is delay; user is opaque.
 * Returns:    positive timer_id on success, or -1 on error / full table. */
int pokiEvLoopAddTimer(pokiEvLoop *loop, uint64_t after_ms, pokiEvTimerFn fn, void *user) {
    struct itimerspec its;
    pokiEvTimer *t = NULL;
    int fd = -1;
    int i = 0;
    if (loop == NULL || fn == NULL) return -1;
    for (i = 0; i < POKI_EV_MAX_TIMERS; i++) {
        if (!loop->timers[i].used) {
            t = &loop->timers[i];
            break;
        }
    }
    if (t == NULL) return -1;
    fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (fd < 0) return -1;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec = (time_t)(after_ms / 1000ULL);
    its.it_value.tv_nsec = (long)((after_ms % 1000ULL) * 1000000ULL);
    if (its.it_value.tv_sec == 0 && its.it_value.tv_nsec == 0) its.it_value.tv_nsec = 1;
    if (timerfd_settime(fd, 0, &its, NULL) != 0) {
        close(fd);
        return -1;
    }
    t->used = 1;
    t->id = loop->next_timer_id++;
    t->fd = fd;
    t->fn = fn;
    t->user = user;
    if (pokiEvLoopAddFd(loop, fd, POKI_EV_READ, timerFdHandler, t) != POKI_OK) {
        t->used = 0;
        close(fd);
        return -1;
    }
    return t->id;
}

/* Cancel a timer, remove its fd from epoll, close the timerfd, and clear slot.
 *
 * Arguments:  loop is non-NULL; timer_id was returned by pokiEvLoopAddTimer().
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOTFOUND. */
int pokiEvLoopDelTimer(pokiEvLoop *loop, int timer_id) {
    int i = 0;
    if (loop == NULL) return POKI_EINVAL;
    for (i = 0; i < POKI_EV_MAX_TIMERS; i++) {
        if (loop->timers[i].used && loop->timers[i].id == timer_id) {
            (void)pokiEvLoopDelFd(loop, loop->timers[i].fd);
            close(loop->timers[i].fd);
            loop->timers[i].used = 0;
            loop->timers[i].fd = -1;
            loop->timers[i].fn = NULL;
            loop->timers[i].user = NULL;
            loop->timers[i].id = 0;
            return POKI_OK;
        }
    }
    return POKI_ENOTFOUND;
}

/* =============================================================================
 * Wakeup, run loop, and signal helper
 * ==========================================================================*/

/* Write 1 to the internal eventfd so a blocked epoll_wait() returns promptly.
 *
 * Treats EAGAIN as success because the eventfd counter is already non-zero and
 * epoll_wait() will wake on the pending value anyway.
 *
 * Arguments:  loop is non-NULL.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EIO.
 * Threading:  safe from other threads or async-signal handlers. */
int pokiEvLoopWake(pokiEvLoop *loop) {
    uint64_t v = 1;
    ssize_t n = 0;
    if (loop == NULL) return POKI_EINVAL;
    n = write(loop->wake_fd, &v, sizeof(v));
    if (n < 0 && errno != EAGAIN) return POKI_EIO;
    return POKI_OK;
}

/* Signal pokiEvLoopRun() to exit and wake epoll_wait() if blocked.
 *
 * Arguments:  loop may be NULL (no-op). */
void pokiEvLoopStop(pokiEvLoop *loop) {
    if (loop == NULL) return;
    loop->stop = 1;
    if (pokiEvLoopWake(loop) != POKI_OK) {
        /* stop flag is already set; wake failure only matters if blocked in epoll_wait. */
    }
}

/* Block in epoll_wait() dispatching ready handlers until stopped.
 *
 * Retries automatically on EINTR so unrelated signals do not abort the loop.
 *
 * Arguments:  loop is non-NULL.
 * Returns:    POKI_OK on clean stop, POKI_EINVAL, or POKI_EIO on epoll error.
 * Threading:  main thread only (not re-entrant). */
int pokiEvLoopRun(pokiEvLoop *loop) {
    struct epoll_event events[POKI_EV_MAX];
    if (loop == NULL) return POKI_EINVAL;
    loop->running = 1;
    loop->stop = 0;
    while (!loop->stop) {
        int n = epoll_wait(loop->epfd, events, POKI_EV_MAX, -1);
        int i = 0;
        if (n < 0) {
            if (errno == EINTR) continue;
            return POKI_EIO;
        }
        for (i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            pokiEvFd *slot = findFd(loop, fd);
            unsigned ev = 0;
            if (slot == NULL || slot->fn == NULL) continue;
            if (events[i].events & (EPOLLIN | EPOLLHUP | EPOLLERR)) ev |= POKI_EV_READ;
            if (events[i].events & EPOLLOUT) ev |= POKI_EV_WRITE;
            slot->fn(loop, fd, ev, slot->user);
        }
    }
    loop->running = 0;
    return POKI_OK;
}

/* Block `signals` in the process signal mask and return a signalfd for them.
 *
 * Arguments:  signals is an array of `count` (> 0) POSIX signal numbers.
 * Returns:    non-blocking CLOEXEC signalfd >= 0 on success, or -1 on error.
 * Ownership:  caller registers the fd with pokiEvLoopAddFd() and closes it. */
int pokiEvLoopCreateSignalFd(const int *signals, size_t count) {
    sigset_t mask;
    int fd = -1;
    size_t i = 0;
    if (signals == NULL || count == 0) return -1;
    sigemptyset(&mask);
    for (i = 0; i < count; i++)
        sigaddset(&mask, signals[i]);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0) return -1;
    fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    return fd;
}
