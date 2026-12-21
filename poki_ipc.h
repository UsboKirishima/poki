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

/* Protocol constants. */
#define POKI_IPC_MAGIC0 'P'
#define POKI_IPC_MAGIC1 'K'
#define POKI_IPC_VERSION 1
#define POKI_IPC_HEADER_LEN 8
#define POKI_IPC_MAX_PAYLOAD 4096

/* Closed command set. */
enum pokiIpcCmd {
    POKI_IPC_CMD_PING = 1,
    POKI_IPC_CMD_STATUS = 2,
    POKI_IPC_CMD_MUTE = 3,
    POKI_IPC_CMD_UNMUTE = 4,
    POKI_IPC_CMD_SHUTDOWN = 5,
    POKI_IPC_CMD_LISTEN_START = 6, /* Start a push-to-talk capture session. */
    POKI_IPC_CMD_LISTEN_STOP = 7,  /* Cancel the active capture session. */
    POKI_IPC_CMD_LISTEN_STATUS = 8 /* Snapshot listen state, stats, result. */
};

typedef struct pokiIpcFrame {
    uint8_t ver;
    uint8_t cmd;
    uint8_t flags;
    uint32_t payload_len;
    char payload[POKI_IPC_MAX_PAYLOAD + 1];
} pokiIpcFrame;

/* Encode frame into buf. Returns POKI_OK or error. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcEncode(uint8_t cmd, const void *payload,
                                                   uint32_t payload_len, unsigned char *buf,
                                                   size_t buf_size, size_t *out_len);

/* Decode frame from buf. Returns POKI_OK or error. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcDecode(const unsigned char *buf, size_t len,
                                                   pokiIpcFrame *out);

/* Write default socket path into caller-provided buf and return buf (or NULL). */
POKI_API const char *pokiIpcDefaultSocketPath(char *buf, size_t buf_size);

/* Ensure runtime dir exists with mode 0700 and owned by uid. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcEnsureRuntimeDir(const char *dir, uid_t uid);

/* Create/bind/listen unix socket at path (mode 0600). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcListen(const char *path, uid_t uid, int *out_fd);

/* Accept one client and verify peer UID matches expected_uid. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcAccept(int listen_fd, uid_t expected_uid, int *out_fd);

/* Connect to server socket. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcConnect(const char *path, int *out_fd);

/* Send/receive a full frame (blocking fd). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcSendFrame(int fd, uint8_t cmd, const void *payload,
                                                      uint32_t payload_len);
POKI_API POKI_WARN_UNUSED_RESULT int pokiIpcRecvFrame(int fd, pokiIpcFrame *out);

/* Close fd if >= 0. */
POKI_API void pokiIpcCloseFd(int fd);

#endif /* POKI_IPC_H */
