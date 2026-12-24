/* poki_test_uistate.c - Tests for daemon-to-GUI state payloads. */
#include "poki_test.h"
#include "poki_uistate.h"

#include <string.h>

static int test_state_updates(void) {
    pokiUiState st;

    pokiUiStateInit(&st);
    ASSERT_EQ(st.seq, 0);
    ASSERT_EQ(st.mode, POKI_UI_MODE_HIDDEN);
    ASSERT_STR_EQ(st.text, "");

    ASSERT_EQ(pokiUiStateSet(&st, POKI_UI_MODE_LISTENING, "Ti ascolto..."), POKI_OK);
    ASSERT_EQ(st.seq, 1);
    ASSERT_EQ(st.mode, POKI_UI_MODE_LISTENING);
    ASSERT_STR_EQ(st.text, "Ti ascolto...");

    ASSERT_EQ(pokiUiStateSet(&st, POKI_UI_MODE_REPLY, "  ciao\n\x1b[31mrosso  "), POKI_OK);
    ASSERT_EQ(st.seq, 2);
    ASSERT_STR_EQ(st.text, "ciao [31mrosso");

    ASSERT_EQ(pokiUiStateSet(&st, POKI_UI_MODE_HIDDEN, "ignored"), POKI_OK);
    ASSERT_EQ(st.seq, 3);
    ASSERT_STR_EQ(st.text, "");

    ASSERT_EQ(pokiUiStateSet(&st, 99, "x"), POKI_EINVAL);
    ASSERT_EQ(st.seq, 3);
    ASSERT_EQ(pokiUiStateSet(NULL, POKI_UI_MODE_REPLY, "x"), POKI_EINVAL);
    ASSERT_EQ(pokiUiStateSet(&st, POKI_UI_MODE_REPLY, NULL), POKI_OK);
    ASSERT_EQ(st.seq, 4);
    ASSERT_STR_EQ(st.text, "");
    return 0;
}

static int test_format_and_parse(void) {
    pokiUiState st;
    pokiUiState parsed;
    char payload[4096];
    char big[POKI_UI_STATE_TEXT_MAX + 32];

    pokiUiStateInit(&st);
    ASSERT_EQ(pokiUiStateSet(&st, POKI_UI_MODE_REPLY, "Risposta: ciao mondo"), POKI_OK);
    ASSERT_EQ(pokiUiStateFormat(&st, payload, sizeof(payload)), POKI_OK);
    ASSERT_STR_EQ(payload, "seq=1 mode=reply text=Risposta: ciao mondo");

    ASSERT_EQ(pokiUiStateParse(payload, &parsed), POKI_OK);
    ASSERT_EQ(parsed.seq, 1);
    ASSERT_EQ(parsed.mode, POKI_UI_MODE_REPLY);
    ASSERT_STR_EQ(parsed.text, "Risposta: ciao mondo");

    ASSERT_EQ(pokiUiStateSet(&st, POKI_UI_MODE_ERROR, "bad\ntext"), POKI_OK);
    ASSERT_EQ(pokiUiStateFormat(&st, payload, sizeof(payload)), POKI_OK);
    ASSERT_STR_EQ(payload, "seq=2 mode=error text=bad text");
    ASSERT_EQ(pokiUiStateParse(payload, &parsed), POKI_OK);
    ASSERT_STR_EQ(parsed.text, "bad text");

    /* Text may contain '=' and spaces because it is the trailing field. */
    ASSERT_EQ(pokiUiStateParse("seq=42 mode=listening text=a=b c", &parsed), POKI_OK);
    ASSERT_EQ(parsed.seq, 42);
    ASSERT_EQ(parsed.mode, POKI_UI_MODE_LISTENING);
    ASSERT_STR_EQ(parsed.text, "a=b c");

    /* Parse defends against injected control characters. */
    ASSERT_EQ(pokiUiStateParse("seq=7 mode=reply text=a\x1b"
                               "b",
                               &parsed),
              POKI_OK);
    ASSERT_STR_EQ(parsed.text, "ab");

    /* Truncation keeps a valid NUL-terminated prefix. */
    memset(big, 'a', sizeof(big) - 1u);
    big[sizeof(big) - 1u] = '\0';
    ASSERT_EQ(pokiUiStateSet(&st, POKI_UI_MODE_REPLY, big), POKI_OK);
    ASSERT_EQ(strlen(st.text), POKI_UI_STATE_TEXT_MAX - 1u);
    ASSERT_EQ(pokiUiStateFormat(&st, payload, 32), POKI_EFULL);
    ASSERT_STR_EQ(payload, "");
    return 0;
}

static int test_parse_errors(void) {
    pokiUiState parsed;

    ASSERT_EQ(pokiUiStateParse(NULL, &parsed), POKI_EINVAL);
    ASSERT_EQ(pokiUiStateParse("seq=1 mode=reply text=x", NULL), POKI_EINVAL);
    ASSERT_EQ(pokiUiStateParse("", &parsed), POKI_EPARSE);
    ASSERT_EQ(pokiUiStateParse("seq=x mode=reply text=x", &parsed), POKI_EPARSE);
    ASSERT_EQ(pokiUiStateParse("seq=999999999999999999999999 mode=reply text=x", &parsed),
              POKI_EPARSE);
    ASSERT_EQ(pokiUiStateParse("seq=1 mode=weird text=x", &parsed), POKI_EPARSE);
    ASSERT_EQ(pokiUiStateParse("seq=1 mode=reply", &parsed), POKI_EPARSE);
    ASSERT_EQ(pokiUiStateParse("seq=1 mode=reply text=", &parsed), POKI_OK);
    ASSERT_STR_EQ(parsed.text, "");
    ASSERT_EQ(pokiUiStateParse("seq=0 mode=hidden text=stale", &parsed), POKI_OK);
    ASSERT_STR_EQ(parsed.text, "");
    ASSERT_EQ(pokiUiStateFormat(NULL, NULL, 0), POKI_EINVAL);
    return 0;
}

int main(void) {
    TEST(test_state_updates);
    TEST(test_format_and_parse);
    TEST(test_parse_errors);
    TEST_SUMMARY();
}
