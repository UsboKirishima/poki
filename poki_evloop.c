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

#define POKI_EV_MAX 64
#define POKI_EV_MAX_FDS 256
#define POKI_EV_MAX_TIMERS 64

typedef struct pokiEvFd {
    int used;
    int fd;
    unsigned events;
    pokiEvFileFn fn;
    void *user;
} pokiEvFd;

typedef struct pokiEvTimer {
    int used;
    int id;
    int fd;
    pokiEvTimerFn fn;
    void *user;
} pokiEvTimer;

struct pokiEvLoop {
    int epfd;
    int wake_fd;
    int running;
    int stop;
    int next_timer_id;
    pokiEvFd fds[POKI_EV_MAX_FDS];
    pokiEvTimer timers[POKI_EV_MAX_TIMERS];
};

static pokiEvFd *findFd(pokiEvLoop *loop, int fd) {
    int i = 0;
    for (i = 0; i < POKI_EV_MAX_FDS; i++) {
        if (loop->fds[i].used && loop->fds[i].fd == fd) return &loop->fds[i];
    }
    return NULL;
}

static pokiEvFd *allocFd(pokiEvLoop *loop) {
    int i = 0;
    for (i = 0; i < POKI_EV_MAX_FDS; i++) {
        if (!loop->fds[i].used) return &loop->fds[i];
    }
    return NULL;
}

static pokiEvTimer *findTimerByFd(pokiEvLoop *loop, int fd) {
    int i = 0;
    for (i = 0; i < POKI_EV_MAX_TIMERS; i++) {
        if (loop->timers[i].used && loop->timers[i].fd == fd) return &loop->timers[i];
    }
    return NULL;
}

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

int pokiEvLoopWake(pokiEvLoop *loop) {
    uint64_t v = 1;
    ssize_t n = 0;
    if (loop == NULL) return POKI_EINVAL;
    n = write(loop->wake_fd, &v, sizeof(v));
    if (n < 0 && errno != EAGAIN) return POKI_EIO;
    return POKI_OK;
}

void pokiEvLoopStop(pokiEvLoop *loop) {
    if (loop == NULL) return;
    loop->stop = 1;
    (void)pokiEvLoopWake(loop);
}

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

/* Create a signalfd for the given signals and block them in the process.
 * Returns fd >= 0 on success, -1 on error. Caller registers fd with AddFd. */
int pokiEvLoopCreateSignalFd(const int *signals, size_t count) {
    sigset_t mask;
    int fd = -1;
    size_t i = 0;
    if (signals == NULL || count == 0) return -1;
    sigemptyset(&mask);
    for (i = 0; i < count; i++) sigaddset(&mask, signals[i]);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0) return -1;
    fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    return fd;
}
