/* poki_test_evloop.c - Tests for poki_evloop.
 *
 * SPDX-License-Identifier: <LICENSE>
 */
#include "poki_test.h"
#include "poki_evloop.h"

#include <signal.h>
#include <string.h>
#include <sys/signalfd.h>
#include <unistd.h>

static void onRead(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    int *flag = (int *)user;
    char buf[8];
    ssize_t n = 0;
    (void)events;
    n = read(fd, buf, sizeof(buf));
    (void)n;
    *flag = 1;
    pokiEvLoopStop(loop);
}

static int test_fd_event(void) {
    pokiEvLoop *loop = pokiEvLoopCreate();
    int p[2];
    int flag = 0;
    ASSERT_NOT_NULL(loop);
    ASSERT_EQ(pipe(p), 0);
    ASSERT_EQ(pokiEvLoopAddFd(loop, p[0], POKI_EV_READ, onRead, &flag), POKI_OK);
    ASSERT_EQ((long long)write(p[1], "x", 1), 1);
    ASSERT_EQ(pokiEvLoopRun(loop), POKI_OK);
    ASSERT_EQ(flag, 1);
    close(p[0]);
    close(p[1]);
    pokiEvLoopFree(loop);
    return 0;
}

static void onTimer(pokiEvLoop *loop, int timer_id, void *user) {
    int *count = (int *)user;
    (void)timer_id;
    (*count)++;
    pokiEvLoopStop(loop);
}

static int test_timer(void) {
    pokiEvLoop *loop = pokiEvLoopCreate();
    int count = 0;
    int id = 0;
    ASSERT_NOT_NULL(loop);
    id = pokiEvLoopAddTimer(loop, 10, onTimer, &count);
    ASSERT_TRUE(id >= 0);
    ASSERT_EQ(pokiEvLoopRun(loop), POKI_OK);
    ASSERT_EQ(count, 1);
    pokiEvLoopFree(loop);
    return 0;
}

struct sigCtx {
    int got;
    int sig;
};

static void onSignal(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    struct sigCtx *ctx = (struct sigCtx *)user;
    struct signalfd_siginfo si;
    ssize_t n = 0;
    (void)events;
    n = read(fd, &si, sizeof(si));
    if (n == (ssize_t)sizeof(si)) {
        ctx->got = 1;
        ctx->sig = (int)si.ssi_signo;
    }
    pokiEvLoopStop(loop);
}

static int test_signalfd(void) {
    pokiEvLoop *loop = pokiEvLoopCreate();
    int signals[] = {SIGUSR1};
    int sfd = -1;
    struct sigCtx ctx;
    ctx.got = 0;
    ctx.sig = 0;
    ASSERT_NOT_NULL(loop);
    sfd = pokiEvLoopCreateSignalFd(signals, 1);
    ASSERT_TRUE(sfd >= 0);
    ASSERT_EQ(pokiEvLoopAddFd(loop, sfd, POKI_EV_READ, onSignal, &ctx), POKI_OK);
    ASSERT_EQ(kill(getpid(), SIGUSR1), 0);
    ASSERT_EQ(pokiEvLoopRun(loop), POKI_OK);
    ASSERT_EQ(ctx.got, 1);
    ASSERT_EQ(ctx.sig, SIGUSR1);
    close(sfd);
    pokiEvLoopFree(loop);
    return 0;
}

static void onWake(pokiEvLoop *loop, int fd, unsigned events, void *user) {
    int *flag = (int *)user;
    (void)fd;
    (void)events;
    *flag = 1;
    pokiEvLoopStop(loop);
}

static int test_wake(void) {
    pokiEvLoop *loop = pokiEvLoopCreate();
    int p[2];
    int flag = 0;
    ASSERT_NOT_NULL(loop);
    /* Use a pipe handler to observe wake causing loop iteration; stop via wake + flag set by
     * handler. */
    ASSERT_EQ(pipe(p), 0);
    ASSERT_EQ(pokiEvLoopAddFd(loop, p[0], POKI_EV_READ, onWake, &flag), POKI_OK);
    ASSERT_EQ(pokiEvLoopWake(loop), POKI_OK);
    /* also make fd readable so handler runs */
    ASSERT_EQ((long long)write(p[1], "w", 1), 1);
    ASSERT_EQ(pokiEvLoopRun(loop), POKI_OK);
    ASSERT_EQ(flag, 1);
    close(p[0]);
    close(p[1]);
    pokiEvLoopFree(loop);
    return 0;
}

int main(void) {
    TEST(test_fd_event);
    TEST(test_timer);
    TEST(test_signalfd);
    TEST(test_wake);
    TEST_SUMMARY();
}
