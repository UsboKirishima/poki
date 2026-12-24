/* poki_test_text.c - Tests for poki_text helpers. */
#include "poki_test.h"
#include "poki_text.h"

#include <string.h>

static int test_normalize_basic(void) {
    char out[128];

    ASSERT_EQ(pokiTextNormalize("  Poki, accendi   la LUCE!  ", out, sizeof(out)), POKI_OK);
    ASSERT_STR_EQ(out, "poki accendi la luce");
    ASSERT_EQ(pokiTextNormalize("Che ore sono?", out, sizeof(out)), POKI_OK);
    ASSERT_STR_EQ(out, "che ore sono");
    ASSERT_EQ(pokiTextNormalize("", out, sizeof(out)), POKI_OK);
    ASSERT_STR_EQ(out, "");
    ASSERT_EQ(pokiTextNormalize("...", out, sizeof(out)), POKI_OK);
    ASSERT_STR_EQ(out, "");
    return 0;
}

static int test_normalize_accents_and_digits(void) {
    char out[128];

    ASSERT_EQ(pokiTextNormalize("Volume al 50 per cento, pi\xc3\xb9 alto", out, sizeof(out)),
              POKI_OK);
    ASSERT_STR_EQ(out, "volume al 50 per cento piu alto");
    ASSERT_EQ(pokiTextNormalize("perch\xc3\xa9", out, sizeof(out)), POKI_OK);
    ASSERT_STR_EQ(out, "perche");
    ASSERT_EQ(pokiTextNormalize("\xc3\x88 gi\xc3\xa0 sera", out, sizeof(out)), POKI_OK);
    ASSERT_STR_EQ(out, "e gia sera");
    ASSERT_EQ(pokiTextNormalize("stra\xc3\x9f"
                                "e",
                                out, sizeof(out)),
              POKI_OK);
    ASSERT_STR_EQ(out, "strasse");
    ASSERT_EQ(pokiTextNormalize("vol\xc3\xb9me", out, sizeof(out)), POKI_OK);
    ASSERT_STR_EQ(out, "volume");
    return 0;
}

static int test_normalize_errors(void) {
    char small[5];

    ASSERT_EQ(pokiTextNormalize(NULL, small, sizeof(small)), POKI_EINVAL);
    ASSERT_EQ(pokiTextNormalize("x", NULL, 0), POKI_EINVAL);
    ASSERT_EQ(pokiTextNormalize("poki", small, sizeof(small)), POKI_OK);
    ASSERT_STR_EQ(small, "poki");
    ASSERT_EQ(pokiTextNormalize("poki", small, 4), POKI_EFULL);
    ASSERT_STR_EQ(small, "pok");
    ASSERT_EQ(pokiTextNormalize("poki", small, sizeof(small)), POKI_OK);
    ASSERT_STR_EQ(small, "poki");
    return 0;
}

static int test_utf8_valid(void) {
    ASSERT_TRUE(pokiTextUtf8Valid("ciao", 4));
    ASSERT_TRUE(pokiTextUtf8Valid("perch\xc3\xa9", 7));
    ASSERT_TRUE(!pokiTextUtf8Valid("\xc3", 1));
    ASSERT_TRUE(!pokiTextUtf8Valid("\xff", 1));
    ASSERT_TRUE(!pokiTextUtf8Valid("\xc0\xaf", 2));
    ASSERT_TRUE(!pokiTextUtf8Valid("\xed\xa0\x80", 3));
    ASSERT_TRUE(pokiTextUtf8Valid("", 0));
    ASSERT_TRUE(pokiTextUtf8Valid(NULL, 0));
    ASSERT_TRUE(!pokiTextUtf8Valid(NULL, 1));
    return 0;
}

static int test_sanitize_single_line(void) {
    char out[128];

    ASSERT_EQ(pokiTextSanitize(" ciao   mondo \x1b[31mrosso\x07 ",
                               strlen(" ciao   mondo \x1b[31mrosso\x07 "), out, sizeof(out), 0),
              POKI_OK);
    ASSERT_STR_EQ(out, "ciao mondo [31mrosso");
    ASSERT_EQ(pokiTextSanitize("uno\ndue\r\ntre\rquattro", strlen("uno\ndue\r\ntre\rquattro"), out,
                               sizeof(out), 0),
              POKI_OK);
    ASSERT_STR_EQ(out, "uno due tre quattro");
    ASSERT_EQ(pokiTextSanitize("ok\xff\xfe!", 5, out, sizeof(out), 0), POKI_OK);
    ASSERT_STR_EQ(out, "ok!");
    ASSERT_EQ(pokiTextSanitize("  \t\n  ", 6, out, sizeof(out), 0), POKI_OK);
    ASSERT_STR_EQ(out, "");
    return 0;
}

static int test_sanitize_multiline_and_errors(void) {
    char out[128];
    char small[6];

    ASSERT_EQ(pokiTextSanitize("  uno\n\ndue\n\n\ntre  \n", strlen("  uno\n\ndue\n\n\ntre  \n"),
                               out, sizeof(out), 1),
              POKI_OK);
    ASSERT_STR_EQ(out, "uno\n\ndue\n\ntre");
    ASSERT_EQ(pokiTextSanitize("a\xc3\xa8"
                               "b",
                               4, out, sizeof(out), 1),
              POKI_OK);
    ASSERT_STR_EQ(out, "a\xc3\xa8"
                       "b");
    ASSERT_EQ(pokiTextSanitize("abcdef", 6, small, sizeof(small), 0), POKI_EFULL);
    ASSERT_STR_EQ(small, "abcde");
    ASSERT_EQ(pokiTextSanitize(NULL, 0, small, sizeof(small), 0), POKI_OK);
    ASSERT_EQ(pokiTextSanitize("x", 1, NULL, 0, 0), POKI_EINVAL);
    return 0;
}

int main(void) {
    TEST(test_normalize_basic);
    TEST(test_normalize_accents_and_digits);
    TEST(test_normalize_errors);
    TEST(test_utf8_valid);
    TEST(test_sanitize_single_line);
    TEST(test_sanitize_multiline_and_errors);
    TEST_SUMMARY();
}
