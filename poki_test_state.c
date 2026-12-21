/* poki_test_state.c - Tests for state machine. */
#include "poki_test.h"
#include "poki_state.h"

static int test_idle_mute_unmute(void) {
    int st = POKI_STATE_IDLE;
    int running = 1;
    ASSERT_EQ(pokiStateTransition(&st, &running, POKI_EVENT_MUTE), POKI_OK);
    ASSERT_EQ(st, POKI_STATE_MUTED);
    ASSERT_EQ(running, 1);
    ASSERT_EQ(pokiStateTransition(&st, &running, POKI_EVENT_UNMUTE), POKI_OK);
    ASSERT_EQ(st, POKI_STATE_IDLE);
    return 0;
}

static int test_shutdown(void) {
    int st = POKI_STATE_MUTED;
    int running = 1;
    ASSERT_EQ(pokiStateTransition(&st, &running, POKI_EVENT_SHUTDOWN), POKI_OK);
    ASSERT_EQ(running, 0);
    return 0;
}

int main(void) {
    TEST(test_idle_mute_unmute);
    TEST(test_shutdown);
    TEST_SUMMARY();
}
