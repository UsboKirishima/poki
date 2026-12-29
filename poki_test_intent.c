/* poki_test_intent.c - Tests for wake-word and deterministic intent matching. */
#include "poki_test.h"
#include "poki_intent.h"

#include <string.h>

static int test_wake_basic(void) {
    char rest[128];

    ASSERT_EQ(pokiIntentMatchWake("poki", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "");
    ASSERT_EQ(pokiIntentMatchWake("poki che ore sono", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "che ore sono");
    ASSERT_EQ(pokiIntentMatchWake("hey poki accendi la luce", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "accendi la luce");
    ASSERT_EQ(pokiIntentMatchWake("okay poki", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "");
    ASSERT_EQ(pokiIntentMatchWake("ok poki volume su", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "volume su");

    /* Common local-STT spellings of the default wake word are equivalent. */
    ASSERT_EQ(pokiIntentMatchWake("pochi che ore sono", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "che ore sono");
    ASSERT_EQ(pokiIntentMatchWake("pocchi dimmi una curiosita", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "dimmi una curiosita");
    ASSERT_EQ(pokiIntentMatchWake("pokey tell me something", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "tell me something");
    ASSERT_EQ(pokiIntentMatchWake("poky", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "");
    ASSERT_EQ(pokiIntentMatchWake("poke what time is it", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "what time is it");
    ASSERT_EQ(pokiIntentMatchWake("poci", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "");
    ASSERT_EQ(pokiIntentMatchWake("boki che ore sono", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "che ore sono");
    ASSERT_EQ(pokiIntentMatchWake("pocket turn the volume down", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "turn the volume down");
    ASSERT_EQ(pokiIntentMatchWake("poche che ore sono", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "che ore sono");
    ASSERT_EQ(pokiIntentMatchWake("bochi", "poki", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "");
    ASSERT_EQ(pokiIntentMatchWake("pochi", "pochi", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "");
    ASSERT_EQ(pokiIntentMatchWake("poki", "pochi", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "");
    return 0;
}

static int test_wake_no_match_and_errors(void) {
    char rest[128];

    ASSERT_EQ(pokiIntentMatchWake("pokibook", "poki", rest, sizeof(rest)), 0);
    ASSERT_STR_EQ(rest, "");
    ASSERT_EQ(pokiIntentMatchWake("pokibook", "pokey", rest, sizeof(rest)), 0);
    ASSERT_STR_EQ(rest, "");
    ASSERT_EQ(pokiIntentMatchWake("poco fa", "poki", rest, sizeof(rest)), 0);
    ASSERT_STR_EQ(rest, "");
    ASSERT_EQ(pokiIntentMatchWake("ciao poki", "poki", rest, sizeof(rest)), 0);
    ASSERT_EQ(pokiIntentMatchWake("ciao poki", "pochi", rest, sizeof(rest)), 0);
    ASSERT_EQ(pokiIntentMatchWake("", "poki", rest, sizeof(rest)), 0);
    ASSERT_EQ(pokiIntentMatchWake("poki", "", rest, sizeof(rest)), POKI_EINVAL);
    ASSERT_EQ(pokiIntentMatchWake(NULL, "poki", rest, sizeof(rest)), POKI_EINVAL);
    ASSERT_EQ(pokiIntentMatchWake("poki", "poki", rest, 0), POKI_EINVAL);
    ASSERT_EQ(pokiIntentMatchWake("poki abcdef", "poki", rest, 4), POKI_EFULL);
    ASSERT_EQ(pokiIntentMatchWake("poki", "  POKI! ", rest, sizeof(rest)), 1);
    ASSERT_STR_EQ(rest, "");
    return 0;
}

static int test_parse_actions(void) {
    pokiIntent in;
    static const struct {
        const char *text;
        int kind;
    } cases[] = {
        {"volume su", POKI_INTENT_VOLUME_UP},
        {"alza il volume", POKI_INTENT_VOLUME_UP},
        {"turn up the volume", POKI_INTENT_VOLUME_UP},
        {"volume down", POKI_INTENT_VOLUME_DOWN},
        {"abbassa il volume", POKI_INTENT_VOLUME_DOWN},
        {"mute", POKI_INTENT_MUTE},
        {"silenzia", POKI_INTENT_MUTE},
        {"unmute", POKI_INTENT_UNMUTE},
        {"togli il muto", POKI_INTENT_UNMUTE},
        {"play", POKI_INTENT_MEDIA_PLAY},
        {"metti la musica", POKI_INTENT_MEDIA_PLAY},
        {"pausa", POKI_INTENT_MEDIA_PAUSE},
        {"metti in pausa", POKI_INTENT_MEDIA_PAUSE},
        {"next", POKI_INTENT_MEDIA_NEXT},
        {"traccia successiva", POKI_INTENT_MEDIA_NEXT},
        {"previous", POKI_INTENT_MEDIA_PREVIOUS},
        {"torna indietro", POKI_INTENT_MEDIA_PREVIOUS},
        {"che ore sono", POKI_INTENT_TIME},
        {"what time is it", POKI_INTENT_TIME},
        {"che giorno e", POKI_INTENT_DATE},
        {"che data e oggi", POKI_INTENT_DATE},
        {NULL, 0} /* Terminator. */
    };
    size_t i = 0;

    for (i = 0; cases[i].text != NULL; i++) {
        ASSERT_EQ(pokiIntentParse(cases[i].text, &in), POKI_OK);
        ASSERT_EQ(in.kind, cases[i].kind);
        ASSERT_EQ(in.value, 0);
    }
    return 0;
}

static int test_parse_volume_set(void) {
    pokiIntent in;

    ASSERT_EQ(pokiIntentParse("volume al 50", &in), POKI_OK);
    ASSERT_EQ(in.kind, POKI_INTENT_VOLUME_SET);
    ASSERT_EQ(in.value, 50);
    ASSERT_EQ(pokiIntentParse("volume 0", &in), POKI_OK);
    ASSERT_EQ(in.value, 0);
    ASSERT_EQ(pokiIntentParse("volume 100 per cento", &in), POKI_OK);
    ASSERT_EQ(in.value, 100);
    ASSERT_EQ(pokiIntentParse("imposta il volume a 35", &in), POKI_OK);
    ASSERT_EQ(in.kind, POKI_INTENT_VOLUME_SET);
    ASSERT_EQ(in.value, 35);
    ASSERT_EQ(pokiIntentParse("set volume to 72", &in), POKI_OK);
    ASSERT_EQ(in.value, 72);
    ASSERT_EQ(pokiIntentParse("volume al 101", &in), POKI_ENOTFOUND);
    ASSERT_EQ(pokiIntentParse("volume al 50 forse", &in), POKI_ENOTFOUND);
    ASSERT_EQ(pokiIntentParse("volume al -5", &in), POKI_ENOTFOUND);
    ASSERT_EQ(pokiIntentParse("volume al", &in), POKI_ENOTFOUND);
    ASSERT_EQ(in.kind, POKI_INTENT_NONE);
    return 0;
}

static int test_parse_none_and_errors(void) {
    pokiIntent in;

    ASSERT_EQ(pokiIntentParse("chi sei", &in), POKI_ENOTFOUND);
    ASSERT_EQ(in.kind, POKI_INTENT_NONE);
    ASSERT_EQ(pokiIntentParse("", &in), POKI_ENOTFOUND);
    ASSERT_EQ(pokiIntentParse(NULL, &in), POKI_EINVAL);
    ASSERT_EQ(pokiIntentParse("volume su", NULL), POKI_EINVAL);
    ASSERT_STR_EQ(pokiIntentName(POKI_INTENT_VOLUME_SET), "volume.set");
    ASSERT_STR_EQ(pokiIntentName(POKI_INTENT_TIME), "system.time");
    ASSERT_STR_EQ(pokiIntentName(POKI_INTENT_NONE), "none");
    return 0;
}

/* Tiny local STT models emit single-letter substitutions on short commands.
 * Fuzzy matching must absorb those without collapsing distinct intents. */
static int test_parse_asr_variants(void) {
    pokiIntent in;
    static const struct {
        const char *text;
        int kind;
    } cases[] = {
        {"alze il volume", POKI_INTENT_VOLUME_UP},
        {"alse il volume", POKI_INTENT_VOLUME_UP},
        {"alza il volune", POKI_INTENT_VOLUME_UP},
        {"abbassa il volune", POKI_INTENT_VOLUME_DOWN},
        {"mette in pausa", POKI_INTENT_MEDIA_PAUSE},
        {"metti in paussa", POKI_INTENT_MEDIA_PAUSE},
        {"chiore sono", POKI_INTENT_TIME},
        {"che giorno e oggi", POKI_INTENT_DATE},
        {NULL, 0} /* Terminator. */
    };
    size_t i = 0;

    for (i = 0; cases[i].text != NULL; i++) {
        ASSERT_EQ(pokiIntentParse(cases[i].text, &in), POKI_OK);
        ASSERT_EQ(in.kind, cases[i].kind);
    }
    /* Two edits apart: volume up / down must never merge. */
    ASSERT_EQ(pokiIntentParse("volume giu", &in), POKI_OK);
    ASSERT_EQ(in.kind, POKI_INTENT_VOLUME_DOWN);
    ASSERT_EQ(pokiIntentParse("volume su", &in), POKI_OK);
    ASSERT_EQ(in.kind, POKI_INTENT_VOLUME_UP);
    /* Free-form questions remain unmatched for the opt-in LLM path. */
    ASSERT_EQ(pokiIntentParse("che cosa fa la luna", &in), POKI_ENOTFOUND);
    ASSERT_EQ(pokiIntentParse("what date is it", &in), POKI_OK);
    ASSERT_EQ(in.kind, POKI_INTENT_DATE);
    ASSERT_EQ(pokiIntentParse("what time is it", &in), POKI_OK);
    ASSERT_EQ(in.kind, POKI_INTENT_TIME);
    return 0;
}

int main(void) {
    TEST(test_wake_basic);
    TEST(test_wake_no_match_and_errors);
    TEST(test_parse_actions);
    TEST(test_parse_volume_set);
    TEST(test_parse_asr_variants);
    TEST(test_parse_none_and_errors);
    TEST_SUMMARY();
}
