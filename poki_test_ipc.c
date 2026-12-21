/* poki_test_ipc.c - Tests for poki_ipc. */
#include "poki_test.h"
#include "poki_ipc.h"

#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int test_encode_decode(void) {
    unsigned char buf[64];
    size_t out_len = 0;
    pokiIpcFrame f;
    int rc = pokiIpcEncode(POKI_IPC_CMD_PING, "hi", 2, buf, sizeof(buf), &out_len);
    ASSERT_EQ(rc, POKI_OK);
    rc = pokiIpcDecode(buf, out_len, &f);
    ASSERT_EQ(rc, POKI_OK);
    ASSERT_EQ(f.cmd, POKI_IPC_CMD_PING);
    ASSERT_EQ((long long)f.payload_len, 2);
    ASSERT_EQ(memcmp(f.payload, "hi", 2), 0);
    return 0;
}

static int test_decode_bad(void) {
    unsigned char buf[POKI_IPC_HEADER_LEN] = {'X', 'K', 1, 1, 0, 0, 0, 0};
    pokiIpcFrame f;
    ASSERT_EQ(pokiIpcDecode(buf, sizeof(buf), &f), POKI_EPARSE);
    buf[0] = 'P';
    buf[1] = 'K';
    buf[2] = 9;
    ASSERT_EQ(pokiIpcDecode(buf, sizeof(buf), &f), POKI_EPARSE);
    buf[2] = 1;
    buf[4] = 0xff;
    buf[5] = 0xff;
    buf[6] = 0xff;
    buf[7] = 0xff;
    ASSERT_EQ(pokiIpcDecode(buf, sizeof(buf), &f), POKI_EPARSE);
    return 0;
}

static int test_send_recv(void) {
    int sv[2];
    pokiIpcFrame f;
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    ASSERT_EQ(rc, 0);
    rc = pokiIpcSendFrame(sv[0], POKI_IPC_CMD_STATUS, "ok", 2);
    ASSERT_EQ(rc, POKI_OK);
    rc = pokiIpcRecvFrame(sv[1], &f);
    ASSERT_EQ(rc, POKI_OK);
    ASSERT_EQ(f.cmd, POKI_IPC_CMD_STATUS);
    ASSERT_STR_EQ(f.payload, "ok");
    close(sv[0]);
    close(sv[1]);
    return 0;
}

int main(void) {
    TEST(test_encode_decode);
    TEST(test_decode_bad);
    TEST(test_send_recv);
    TEST_SUMMARY();
}
