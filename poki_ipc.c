/* poki_ipc.c - Local IPC protocol for pokid <-> poki.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Implements a small versioned frame protocol over Unix domain sockets.
 * The server only accepts same-UID peers (SO_PEERCRED).
 */

#include "poki_ipc.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <stdlib.h>

/* =============================================================================
 * Endianness helpers
 * ==========================================================================*/

/* Read an unsigned 32-bit big-endian integer from 4 bytes at `p`.
 *
 * Arguments:  p points to at least 4 readable bytes.
 * Returns:    decoded host-order uint32_t. */
static uint32_t readU32BE(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Write `v` as an unsigned 32-bit big-endian integer into 4 bytes at `p`.
 *
 * Arguments:  p points to at least 4 writable bytes; v is value to encode. */
static void writeU32BE(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)((v >> 24) & 0xff);
    p[1] = (unsigned char)((v >> 16) & 0xff);
    p[2] = (unsigned char)((v >> 8) & 0xff);
    p[3] = (unsigned char)(v & 0xff);
}

/* =============================================================================
 * Wire encoding / decoding
 * ==========================================================================*/

/* Encode an IPC frame (8-byte header + payload) into caller buffer `buf`.
 *
 * Arguments:  cmd is opcode; payload holds `payload_len` bytes (NULL allowed
 *             only if payload_len == 0); buf has `buf_size` bytes; out_len
 *             receives the total encoded frame size.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EFULL. */
int pokiIpcEncode(uint8_t cmd, const void *payload, uint32_t payload_len, unsigned char *buf,
                  size_t buf_size, size_t *out_len) {
    if (buf == NULL || out_len == NULL) return POKI_EINVAL;
    if (payload_len > POKI_IPC_MAX_PAYLOAD) return POKI_EINVAL;
    if (payload_len > 0 && payload == NULL) return POKI_EINVAL;
    if (buf_size < POKI_IPC_HEADER_LEN + (size_t)payload_len) return POKI_EFULL;
    buf[0] = (unsigned char)POKI_IPC_MAGIC0;
    buf[1] = (unsigned char)POKI_IPC_MAGIC1;
    buf[2] = (unsigned char)POKI_IPC_VERSION;
    buf[3] = cmd;
    /* Layout: [0..1]="PK", [2]=ver, [3]=cmd, [4..7]=payload_len (u32be). */
    writeU32BE(buf + 4, payload_len);
    if (payload_len > 0) memcpy(buf + POKI_IPC_HEADER_LEN, payload, payload_len);
    *out_len = POKI_IPC_HEADER_LEN + (size_t)payload_len;
    return POKI_OK;
}

/* Validate and decode a raw IPC frame from `buf` into `*out`.
 *
 * Always NUL-terminates `out->payload` so callers can safely inspect text
 * responses as C strings.
 *
 * Arguments:  buf holds `len` raw bytes; out receives decoded frame.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EPARSE (bad header or truncation). */
int pokiIpcDecode(const unsigned char *buf, size_t len, pokiIpcFrame *out) {
    uint32_t payload_len = 0;
    if (buf == NULL || out == NULL) return POKI_EINVAL;
    if (len < POKI_IPC_HEADER_LEN) return POKI_EPARSE;
    if (buf[0] != (unsigned char)POKI_IPC_MAGIC0 || buf[1] != (unsigned char)POKI_IPC_MAGIC1)
        return POKI_EPARSE;
    if (buf[2] != (unsigned char)POKI_IPC_VERSION) return POKI_EPARSE;
    payload_len = readU32BE(buf + 4);
    if (payload_len > POKI_IPC_MAX_PAYLOAD) return POKI_EPARSE;
    if (len < POKI_IPC_HEADER_LEN + (size_t)payload_len) return POKI_EPARSE;
    memset(out, 0, sizeof(*out));
    out->ver = buf[2];
    out->cmd = buf[3];
    out->flags = 0;
    out->payload_len = payload_len;
    if (payload_len > 0) memcpy(out->payload, buf + POKI_IPC_HEADER_LEN, payload_len);
    out->payload[payload_len] = '\0';
    return POKI_OK;
}

/* =============================================================================
 * Socket path and runtime directory
 * ==========================================================================*/

/* Format the default Unix socket path into caller buffer `buf`.
 *
 * Uses `$XDG_RUNTIME_DIR/poki/pokid.sock`, falling back to `/tmp/poki/...`
 * when XDG_RUNTIME_DIR is unset or empty.
 *
 * Arguments:  buf receives the path; buf_size is buffer capacity in bytes.
 * Returns:    `buf`, or NULL if buf is NULL or buf_size == 0. */
const char *pokiIpcDefaultSocketPath(char *buf, size_t buf_size) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (buf == NULL || buf_size == 0) return NULL;
    if (runtime == NULL || runtime[0] == '\0') runtime = "/tmp";
    snprintf(buf, buf_size, "%s/poki/pokid.sock", runtime);
    return buf;
}

/* Create `dir` (if missing) and verify it is a mode-0700 dir owned by `uid`.
 *
 * Arguments:  dir is directory path; uid is the required owner UID.
 * Returns:    POKI_OK, POKI_EINVAL (not a dir), POKI_EPERM (wrong owner), or
 *             POKI_EIO (mkdir/stat/chmod failed). */
int pokiIpcEnsureRuntimeDir(const char *dir, uid_t uid) {
    struct stat st;
    if (dir == NULL) return POKI_EINVAL;
    if (mkdir(dir, 0700) != 0) {
        if (errno != EEXIST) return POKI_EIO;
    }
    if (stat(dir, &st) != 0) return POKI_EIO;
    if (!S_ISDIR(st.st_mode)) return POKI_EINVAL;
    if (st.st_uid != uid) return POKI_EPERM;
    if ((st.st_mode & 0777) != 0700) {
        if (chmod(dir, 0700) != 0) return POKI_EIO;
    }
    return POKI_OK;
}

/* Populate a sockaddr_un with `path`, rejecting paths that would truncate.
 *
 * Arguments:  addr receives initialized sockaddr_un; path is NUL-terminated.
 * Returns:    POKI_OK or POKI_EINVAL. */
static int setSockPath(struct sockaddr_un *addr, const char *path) {
    size_t len = 0;
    if (addr == NULL || path == NULL) return POKI_EINVAL;
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    len = strlen(path);
    if (len >= sizeof(addr->sun_path)) return POKI_EINVAL;
    memcpy(addr->sun_path, path, len + 1);
    return POKI_OK;
}

/* =============================================================================
 * Connection setup
 * ==========================================================================*/

/* Ensure parent runtime dir is secure, bind Unix socket (0600), and listen.
 *
 * Sets umask(077) before bind() and explicitly chmods to 0600 so the socket is
 * never briefly accessible to other local users (threat T3).
 *
 * Arguments:  path is socket path; uid owns runtime dir; out_fd gets fd.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPERM, or POKI_EIO.
 * Ownership:  caller owns *out_fd and should unlink `path` on exit. */
int pokiIpcListen(const char *path, uid_t uid, int *out_fd) {
    int fd = -1;
    struct sockaddr_un addr;
    char dir[512];
    char *slash = NULL;
    if (path == NULL || out_fd == NULL) return POKI_EINVAL;
    *out_fd = -1;
    snprintf(dir, sizeof(dir), "%s", path);
    slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        if (pokiIpcEnsureRuntimeDir(dir, uid) != POKI_OK) return POKI_EPERM;
    }
    unlink(path);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return POKI_EIO;
    if (setSockPath(&addr, path) != POKI_OK) {
        close(fd);
        return POKI_EINVAL;
    }
    umask(077); /* ensure socket is created with restrictive mode */
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return POKI_EIO;
    }
    if (chmod(path, 0600) != 0) {
        close(fd);
        unlink(path);
        return POKI_EIO;
    }
    if (listen(fd, 16) != 0) {
        close(fd);
        unlink(path);
        return POKI_EIO;
    }
    *out_fd = fd;
    return POKI_OK;
}

/* Accept one client socket and verify its kernel-reported UID via SO_PEERCRED.
 *
 * Arguments:  listen_fd is server fd; expected_uid is required peer UID;
 *             out_fd receives accepted CLOEXEC client fd (-1 on error).
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPERM (wrong UID), or POKI_EIO. */
int pokiIpcAccept(int listen_fd, uid_t expected_uid, int *out_fd) {
    int fd = -1;
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (out_fd == NULL) return POKI_EINVAL;
    *out_fd = -1;
    fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) return POKI_EIO;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        close(fd);
        return POKI_EIO;
    }
    if (cred.uid != expected_uid) {
        close(fd);
        return POKI_EPERM;
    }
    *out_fd = fd;
    return POKI_OK;
}

/* Open a CLOEXEC Unix stream socket and connect to `path`.
 *
 * Arguments:  path is daemon socket path; out_fd receives fd (-1 on error).
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EIO. */
int pokiIpcConnect(const char *path, int *out_fd) {
    int fd = -1;
    struct sockaddr_un addr;
    if (path == NULL || out_fd == NULL) return POKI_EINVAL;
    *out_fd = -1;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return POKI_EIO;
    if (setSockPath(&addr, path) != POKI_OK) {
        close(fd);
        return POKI_EINVAL;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return POKI_EIO;
    }
    *out_fd = fd;
    return POKI_OK;
}

/* =============================================================================
 * Full-frame I/O
 * ==========================================================================*/

/* Write all `len` bytes from `buf` to `fd`, retrying on EINTR and short writes.
 *
 * Arguments:  fd is writable descriptor; buf holds `len` bytes.
 * Returns:    POKI_OK, or POKI_EIO on EOF/write error. */
static int writeFull(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return POKI_EIO;
        }
        if (n == 0) return POKI_EIO;
        off += (size_t)n;
    }
    return POKI_OK;
}

/* Read exactly `len` bytes from `fd` into `buf`, retrying on EINTR/short read.
 *
 * Arguments:  fd is readable descriptor; buf has capacity `len`.
 * Returns:    POKI_OK, or POKI_EIO on EOF/read error. */
static int readFull(int fd, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return POKI_EIO;
        }
        if (n == 0) return POKI_EIO;
        off += (size_t)n;
    }
    return POKI_OK;
}

/* Encode and transmit one complete IPC frame on blocking descriptor `fd`.
 *
 * Arguments:  fd is connected socket; cmd/payload/payload_len define frame.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EIO. */
int pokiIpcSendFrame(int fd, uint8_t cmd, const void *payload, uint32_t payload_len) {
    unsigned char buf[POKI_IPC_HEADER_LEN + POKI_IPC_MAX_PAYLOAD];
    size_t out_len = 0;
    int rc = pokiIpcEncode(cmd, payload, payload_len, buf, sizeof(buf), &out_len);
    if (rc != POKI_OK) return rc;
    return writeFull(fd, buf, out_len);
}

/* Receive, validate, and decode one complete IPC frame from blocking `fd`.
 *
 * Validates magic, version, and payload length before reading payload bytes so
 * a hostile peer cannot trigger oversized reads or buffer overruns.
 *
 * Arguments:  fd is connected socket; out receives decoded frame.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPARSE, or POKI_EIO. */
int pokiIpcRecvFrame(int fd, pokiIpcFrame *out) {
    unsigned char header[POKI_IPC_HEADER_LEN];
    unsigned char buf[POKI_IPC_HEADER_LEN + POKI_IPC_MAX_PAYLOAD];
    uint32_t payload_len = 0;
    int rc = POKI_OK;
    if (out == NULL) return POKI_EINVAL;
    rc = readFull(fd, header, sizeof(header));
    if (rc != POKI_OK) return rc;
    if (header[0] != (unsigned char)POKI_IPC_MAGIC0 || header[1] != (unsigned char)POKI_IPC_MAGIC1)
        return POKI_EPARSE;
    if (header[2] != (unsigned char)POKI_IPC_VERSION) return POKI_EPARSE;
    payload_len = readU32BE(header + 4);
    if (payload_len > POKI_IPC_MAX_PAYLOAD) return POKI_EPARSE;
    memcpy(buf, header, POKI_IPC_HEADER_LEN);
    if (payload_len > 0) {
        rc = readFull(fd, buf + POKI_IPC_HEADER_LEN, payload_len);
        if (rc != POKI_OK) return rc;
    }
    return pokiIpcDecode(buf, POKI_IPC_HEADER_LEN + payload_len, out);
}

/* Close descriptor `fd` if it is non-negative (safe no-op for -1).
 *
 * Arguments:  fd is file descriptor or negative sentinel. */
void pokiIpcCloseFd(int fd) {
    if (fd >= 0) close(fd);
}
