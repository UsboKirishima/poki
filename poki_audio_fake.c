/* poki_audio_fake.c - Deterministic fake capture backend for tests.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * The fake backend reads raw PCM bytes from a regular file and feeds them to
 * the capture callback from a dedicated thread, in chunks of about 20 ms.
 * There is no pacing: tests stay deterministic and fast, and ring overflows
 * are exercised explicitly with small ring capacities. At EOF (or a read
 * error) the thread invokes the callback with bytes == 0 and exits.
 *
 * The file is interpreted in the requested format; no negotiation occurs.
 * This backend requires no hardware and is always compiled in.
 */

#include "poki_audio_internal.h"

#include "poki_log.h"
#include "poki_mem.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Captured stream source and thread state. `fd` and `buf` are created by
 * open() and released by close(); the thread touches them until joined. */
typedef struct pokiAudioFake {
    int fd;              /* Source file descriptor, owned by this backend. */
    size_t frame_bytes;  /* Bytes per interleaved source frame. */
    size_t chunk_frames; /* Frames per callback invocation. */
    unsigned char *buf;  /* Thread-owned read buffer, buf_bytes long. */
    size_t buf_bytes;    /* Allocated size of buf. */
    pthread_t thread;    /* Capture thread, valid when thread_started. */
    int thread_started;  /* 1 after successful start, cleared by stop. */
    atomic_int stop;     /* Set by stop(); read by the audio thread. */
} pokiAudioFake;

/* Capture thread entry point. Reads whole frames, calls the callback while
 * not stopping, and emits a zero-byte end-of-stream notification at natural
 * EOF or on a read error. */
static void *fakeThreadMain(void *arg) {
    pokiAudioBackend *b = (pokiAudioBackend *)arg;
    pokiAudioFake *f = (pokiAudioFake *)b->impl;

    while (!atomic_load_explicit(&f->stop, memory_order_acquire)) {
        size_t want = f->buf_bytes;
        size_t got = 0;
        size_t usable = 0;
        int io_error = 0;

        /* Fill one bounded chunk unless EOF or stop interrupts us. A regular
         * file may return short reads, so loop until `want` or EOF. */
        while (got < want && !atomic_load_explicit(&f->stop, memory_order_acquire)) {
            ssize_t n = read(f->fd, f->buf + got, want - got);
            if (n < 0) {
                if (errno == EINTR) continue;
                io_error = 1;
                break;
            }
            if (n == 0) break;
            got += (size_t)n;
        }
        if (atomic_load_explicit(&f->stop, memory_order_acquire)) break;

        usable = got - (got % f->frame_bytes);
        if (usable > 0) b->cb(b->user, f->buf, usable);
        if (got < want) {
            /* EOF or a read error: signal end of stream once and exit. The
             * callback is skipped if stop raced in above. */
            if (!atomic_load_explicit(&f->stop, memory_order_acquire)) {
                if (io_error) pokiLogWarn("audio.fake", "read error: %s", strerror(errno));
                b->cb(b->user, NULL, 0);
            }
            break;
        }
    }
    return NULL;
}

/* Open the fake backend: validate source, open the PCM file, and allocate the
 * bounded read buffer sized to about 20 ms of source frames. */
static int fakeOpen(pokiAudioBackend *b, const pokiAudioFormat *requested, const char *source) {
    pokiAudioFake *f = NULL;
    size_t frame_bytes = 0;
    size_t chunk_frames = 0;
    size_t buf_bytes = 0;
    struct stat st;

    if (source == NULL || source[0] == '\0') return POKI_EINVAL;
    frame_bytes = pokiAudioFrameBytes(requested);
    if (frame_bytes == 0) return POKI_EINVAL;

    f = pokiCalloc(1, sizeof(*f));
    if (f == NULL) return POKI_ENOMEM;
    f->fd = -1;

    f->fd = open(source, O_RDONLY | O_CLOEXEC);
    if (f->fd < 0) {
        pokiFree(f);
        return POKI_EIO;
    }
    if (fstat(f->fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        /* Reading from a pipe/device would block or never end; the fake is a
         * fixture backend, so require a regular file. */
        close(f->fd);
        pokiFree(f);
        return POKI_EINVAL;
    }

    chunk_frames = (size_t)(requested->sample_rate_hz / 50u); /* 20 ms. */
    if (chunk_frames < 1u) chunk_frames = 1u;
    if (chunk_frames > POKI_AUDIO_MAX_CHUNK_FRAMES) chunk_frames = POKI_AUDIO_MAX_CHUNK_FRAMES;
    if (pokiMulSize(chunk_frames, frame_bytes, &buf_bytes) != POKI_OK) {
        close(f->fd);
        pokiFree(f);
        return POKI_EINVAL;
    }
    f->buf = pokiMalloc(buf_bytes);
    if (f->buf == NULL) {
        close(f->fd);
        pokiFree(f);
        return POKI_ENOMEM;
    }
    f->frame_bytes = frame_bytes;
    f->chunk_frames = chunk_frames;
    f->buf_bytes = buf_bytes;
    atomic_init(&f->stop, 0);
    b->impl = f;
    b->format = *requested;
    return POKI_OK;
}

/* Rewind the source file, clear the stop flag, and spawn the capture thread. */
static int fakeStart(pokiAudioBackend *b) {
    pokiAudioFake *f = (pokiAudioFake *)b->impl;
    int rc = 0;

    if (lseek(f->fd, 0, SEEK_SET) == (off_t)-1) return POKI_EIO;
    atomic_store_explicit(&f->stop, 0, memory_order_release);
    rc = pthread_create(&f->thread, NULL, fakeThreadMain, b);
    if (rc != 0) return POKI_EIO;
    f->thread_started = 1;
    return POKI_OK;
}

/* Ask the capture thread to stop and wait for it to finish. */
static int fakeStop(pokiAudioBackend *b) {
    pokiAudioFake *f = (pokiAudioFake *)b->impl;
    int rc = 0;

    if (!f->thread_started) return POKI_ESTATE;
    atomic_store_explicit(&f->stop, 1, memory_order_release);
    rc = pthread_join(f->thread, NULL);
    f->thread_started = 0;
    return rc == 0 ? POKI_OK : POKI_EIO;
}

/* Release all backend state. The thread must already be joined. */
static void fakeClose(pokiAudioBackend *b) {
    pokiAudioFake *f = (pokiAudioFake *)b->impl;

    if (f == NULL) return;
    if (f->thread_started) {
        atomic_store_explicit(&f->stop, 1, memory_order_release);
        (void)pthread_join(f->thread, NULL);
        f->thread_started = 0;
    }
    if (f->fd >= 0) close(f->fd);
    pokiFree(f->buf);
    pokiFree(f);
    b->impl = NULL;
}

const pokiAudioBackendOps pokiAudioFakeOps = {
    .name = "fake",
    .open = fakeOpen,
    .start = fakeStart,
    .stop = fakeStop,
    .close = fakeClose,
};
