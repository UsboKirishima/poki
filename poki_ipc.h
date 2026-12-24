/* poki_ipc.h - Local IPC protocol for pokid <-> poki.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Versioned, length-prefixed binary frames over a Unix domain socket.
 *
 * Frame layout (network byte order for integers):
 *
 *   +--------+--------+--------+--------+----------------------+
 *   | magic ("PK")    | ver    | cmd    | payload_len (u32be)  |
 *   +--------+--------+--------+--------+----------------------+
 *   | payload bytes ... (payload_len)                          |
 *   +----------------------------------------------------------+
 *
 * magic is "PK" (2 bytes). ver is 1. cmd is one of POKI_IPC_CMD_*.
 * payload_len is limited to POKI_IPC_MAX_PAYLOAD.
 */
#ifndef POKI_IPC_H
#define POKI_IPC_H

#include "poki_common.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* =============================================================================
 * Protocol constants and frame types
 * ==========================================================================*/

#define POKI_IPC_MAGIC0 'P'       /* First frame magic byte. */
#define POKI_IPC_MAGIC1 'K'       /* Second frame magic byte. */
#define POKI_IPC_VERSION 1        /* Wire protocol version. */
#define POKI_IPC_HEADER_LEN 8     /* Fixed header size in bytes. */
#define POKI_IPC_MAX_PAYLOAD 4096 /* Hard cap on payload bytes per frame. */

/* Closed set of IPC command opcodes accepted by pokid. */
enum pokiIpcCmd {
    POKI_IPC_CMD_PING = 1,
    POKI_IPC_CMD_STATUS = 2,
    POKI_IPC_CMD_MUTE = 3,
    POKI_IPC_CMD_UNMUTE = 4,
    POKI_IPC_CMD_SHUTDOWN = 5,
    POKI_IPC_CMD_LISTEN_START = 6,  /* Start a push-to-talk capture session. */
    POKI_IPC_CMD_LISTEN_STOP = 7,   /* Cancel the active capture session. */
    POKI_IPC_CMD_LISTEN_STATUS = 8, /* Snapshot listen state, stats, result. */
    POKI_IPC_CMD_UI_STATE = 9       /* Snapshot daemon->GUI display state. */
};

/* Decoded IPC frame returned by pokiIpcDecode() and pokiIpcRecvFrame(). */
typedef struct pokiIpcFrame {
    uint8_t ver;                            /* Wire protocol version (POKI_IPC_VERSION). */
    uint8_t cmd;                            /* Command opcode (enum pokiIpcCmd). */
    uint8_t flags;                          /* Reserved header flags (currently 0). */
    uint32_t payload_len;                   /* Number of valid bytes in `payload`. */
    char payload[POKI_IPC_MAX_PAYLOAD + 1]; /* NUL-terminated payload buffer. */
} pokiIpcFrame;

/* =============================================================================
 * Wire encoding / decoding
 * ==========================================================================*/

/* Serialize one IPC frame (header + payload) into `buf`.
 *
 * Arguments:  cmd is opcode; payload holds `payload_len` bytes (may be NULL
 *             when payload_len == 0); buf has `buf_size` bytes; out_len
 *             receives total encoded byte count.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EFULL. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcEncode(uint8_t cmd, const void *payload,
                                                   uint32_t payload_len, unsigned char *buf,
                                                   size_t buf_size, size_t *out_len);

/* Validate and deserialize one IPC frame from `buf` into `*out`.
 *
 * Arguments:  buf holds `len` raw bytes; out receives decoded frame (NUL-term).
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EPARSE (bad magic/ver/len). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcDecode(const unsigned char *buf, size_t len,
                                                   pokiIpcFrame *out);

/* =============================================================================
 * Unix domain socket helpers
 * ==========================================================================*/

/* Write default socket path ($XDG_RUNTIME_DIR/poki/pokid.sock) into `buf`.
 *
 * Arguments:  buf is caller-owned storage of `buf_size` bytes.
 * Returns:    `buf` on success, or NULL if buf is NULL or buf_size == 0. */
POKI_API const char *pokiIpcDefaultSocketPath(char *buf, size_t buf_size);

/* Ensure runtime directory `dir` exists, is owned by `uid`, and has mode 0700.
 *
 * Arguments:  dir is directory path; uid is expected owner UID.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPERM, or POKI_EIO. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcEnsureRuntimeDir(const char *dir, uid_t uid);

/* Create, bind (mode 0600), and listen on a Unix stream socket at `path`.
 *
 * Arguments:  path is socket path; uid owns the parent runtime dir; out_fd
 *             receives the listening fd (set to -1 on error).
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPERM, or POKI_EIO.
 * Ownership:  caller closes *out_fd and unlinks `path` on shutdown. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcListen(const char *path, uid_t uid, int *out_fd);

/* Accept one client connection and enforce same-UID peer auth via SO_PEERCRED.
 *
 * Arguments:  listen_fd is bound listening socket; expected_uid is allowed UID;
 *             out_fd receives accepted client fd (set to -1 on error).
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPERM (UID mismatch), or POKI_EIO.
 * Ownership:  caller closes *out_fd when done. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcAccept(int listen_fd, uid_t expected_uid, int *out_fd);

/* Connect a client stream socket to the daemon socket at `path`.
 *
 * Arguments:  path is socket path; out_fd receives connected fd (-1 on error).
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EIO.
 * Ownership:  caller closes *out_fd when done. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcConnect(const char *path, int *out_fd);

/* =============================================================================
 * Frame transport
 * ==========================================================================*/

/* Encode and write one complete frame to blocking descriptor `fd`.
 *
 * Handles short writes and EINTR internally.
 *
 * Arguments:  fd is connected socket; cmd/payload/payload_len define frame.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EIO. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcSendFrame(int fd, uint8_t cmd, const void *payload,
                                                      uint32_t payload_len);

/* Read, validate, and decode one complete frame from blocking descriptor `fd`.
 *
 * Reads the fixed header first, validates magic/version/length, then reads the
 * exact payload size. Handles short reads and EINTR internally.
 *
 * Arguments:  fd is connected socket; out receives the decoded frame.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPARSE, or POKI_EIO. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcRecvFrame(int fd, pokiIpcFrame *out);

/* Close `fd` when non-negative (negative values are ignored). */
POKI_API void pokiIpcCloseFd(int fd);

#endif /* POKI_IPC_H */
