/* poki_test_ui.c - Tests for poki_ui. */
#include "poki_test.h"
#include "poki_ui.h"

#include <string.h>

static int test_msg_no_color(void) {
    pokiUi ui;
    pokiVstr out;
    pokiUiInit(&ui);
    pokiUiSetColorMode(&ui, POKI_UI_COLOR_NONE);
    pokiVstrInit(&out);
    ASSERT_EQ(pokiUiRenderMsg(&ui, &out, "ok", "done"), POKI_OK);
    ASSERT_STR_EQ(pokiVstrCStr(&out), "[ok] done\n");
    pokiVstrFree(&out);
    return 0;
}

static int test_msg_color(void) {
    pokiUi ui;
    pokiVstr out;
    pokiUiInit(&ui);
    pokiUiSetColorMode(&ui, POKI_UI_COLOR_16);
    pokiVstrInit(&out);
    ASSERT_EQ(pokiUiRenderMsg(&ui, &out, "error", "bad"), POKI_OK);
    ASSERT_NOT_NULL(strstr(pokiVstrCStr(&out), "\033[31m[error]\033[0m bad"));
    pokiVstrFree(&out);
    return 0;
}

static int test_table(void) {
    pokiUi ui;
    pokiVstr out;
    const char *rows[] = {"name", "poki", "status", "ok"};
    pokiUiInit(&ui);
    pokiUiSetColorMode(&ui, POKI_UI_COLOR_NONE);
    pokiVstrInit(&out);
    ASSERT_EQ(pokiUiRenderTable(&ui, &out, rows, 2), POKI_OK);
    ASSERT_NOT_NULL(strstr(pokiVstrCStr(&out), "name"));
    ASSERT_NOT_NULL(strstr(pokiVstrCStr(&out), "status"));
    pokiVstrFree(&out);
    return 0;
}

static int test_box_spinner(void) {
    pokiUi ui;
    pokiVstr out;
    pokiUiInit(&ui);
    pokiUiSetGlyphMode(&ui, POKI_UI_GLYPH_ASCII);
    pokiUiSetColorMode(&ui, POKI_UI_COLOR_NONE);
    pokiVstrInit(&out);
    ASSERT_EQ(pokiUiRenderSpinner(&ui, &out, 0, "working"), POKI_OK);
    ASSERT_NOT_NULL(strstr(pokiVstrCStr(&out), "working"));
    pokiVstrClear(&out);
    ASSERT_EQ(pokiUiRenderBox(&ui, &out, "Confirm", "Proceed?"), POKI_OK);
    ASSERT_NOT_NULL(strstr(pokiVstrCStr(&out), "Confirm"));
    ASSERT_NOT_NULL(strstr(pokiVstrCStr(&out), "Proceed?"));
    pokiVstrFree(&out);
    return 0;
}

int main(void) {
    TEST(test_msg_no_color);
    TEST(test_msg_color);
    TEST(test_table);
    TEST(test_box_spinner);
    TEST_SUMMARY();
}
