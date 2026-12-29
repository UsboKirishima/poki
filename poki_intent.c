/* poki_intent.c - Deterministic wake-word and command intent matching.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Pure string matching over normalized ASCII transcripts. Phrase tables are
 * terminated by NULL entries and are deliberately explicit: new commands add
 * phrases here, and the parser can only produce typed enum values plus bounded
 * integers. No shell strings, paths, or free-form arguments ever leave here.
 */

#include "poki_intent.h"

#include "poki_text.h"

#include <stdio.h>
#include <string.h>

/* =============================================================================
 * Phrase tables
 * ==========================================================================*/

/* Exact-match phrase tables per intent. Each list ends with NULL. */
static const char *const volume_up_phrases[] = {
    "volume up",      "turn up the volume", "turn the volume up", "volume su",
    "alza il volume", "alse il volume",     "alza volume",        "aumenta il volume",
    "aumenta volume", "alza l audio",       "alza audio",         "aumenta l audio",
    "aumenta audio",  "piu alto",           "piu forte",          NULL /* Terminator. */
};

static const char *const volume_down_phrases[] = {
    "volume down",
    "turn down the volume",
    "turn the volume down",
    "volume giu",
    "abbassa il volume",
    "abbassa volume",
    "diminuisci il volume",
    "diminuisci volume",
    "abbassa l audio",
    "abbassa audio",
    "diminuisci l audio",
    "diminuisci audio",
    "piu basso",
    "piu piano",
    NULL /* Terminator. */
};

static const char *const mute_phrases[] = {
    "mute",
    "muto",
    "silenzia",
    "silenzio",
    "metti muto",
    "metti in muto",
    "disattiva l audio",
    "disattiva audio",
    "mute audio",
    "audio off",
    NULL /* Terminator. */
};

static const char *const unmute_phrases[] = {
    "unmute",          "togli il muto",
    "togli muto",      "riattiva l audio",
    "riattiva audio",  "riaccendi l audio",
    "riaccendi audio", "audio on",
    "togli silenzio",  NULL /* Terminator. */
};

static const char *const media_play_phrases[] = {
    "play",
    "riproduci",
    "metti play",
    "metti la musica",
    "avvia la musica",
    "riproduci musica",
    "riprendi",
    "resume",
    "play music",
    NULL /* Terminator. */
};

static const char *const media_pause_phrases[] = {
    "pause", "pausa", "metti in pausa", "metti pausa", "sospendi", NULL /* Terminator. */
};

static const char *const media_next_phrases[] = {
    "next",
    "next track",
    "traccia successiva",
    "brano successivo",
    "canzone successiva",
    "prossima traccia",
    "prossimo brano",
    "avanti",
    "salta brano",
    "skip",
    NULL /* Terminator. */
};

static const char *const media_previous_phrases[] = {
    "previous",           "previous track",
    "traccia precedente", "brano precedente",
    "canzone precedente", "traccia prima",
    "precedente",         "indietro",
    "torna indietro",     NULL /* Terminator. */
};

static const char *const time_phrases[] = {
    "che ore sono",
    "che ora e",
    "che ore sono adesso",
    "dimmi l ora",
    "che ora fa",
    "what time is it",
    "what time is it now",
    "current time",
    "time",
    "ora attuale",
    "che ore sono ora",
    "chiore sono",
    NULL /* Terminator. */
};

static const char *const date_phrases[] = {
    "che giorno e", "che giorno e oggi", "che data e",        "che data e oggi",
    "data di oggi", "dimmi la data",     "what date is it",   "what is the date",
    "today s date", "che giorno siamo",  "oggi che giorno e", NULL /* Terminator. */
};

/* Prefixes introducing a volume percentage value. Each ends with a space;
 * the remainder must be `<number>[ optional percent suffix]`. */
static const char *const volume_set_prefixes[] = {
    "volume al ",
    "volume a ",
    "volume ",
    "imposta il volume a ",
    "imposta il volume al ",
    "imposta il volume ",
    "imposta volume a ",
    "imposta volume al ",
    "imposta volume ",
    "set the volume to ",
    "set the volume ",
    "set volume to ",
    "set volume ",
    "porta il volume a ",
    "porta il volume al ",
    "porta volume a ",
    "porta volume al ",
    "metti il volume a ",
    "metti il volume al ",
    "metti volume a ",
    "metti volume al ",
    "metti il volume ",
    "turn the volume to ",
    "turn volume to ",
    NULL /* Terminator. */
};

/* Optional suffixes accepted after the volume percentage digits. */
static const char *const volume_set_suffixes[] = {
    "", " per cento", " percento", " percent", " out of 100", NULL /* Terminator. */
};

/* =============================================================================
 * Helpers
 * ==========================================================================*/

/* Longest phrase length accepted by the bounded edit-distance helper. All
 * phrase-table entries and all spoken commands we try to match are far shorter
 * than this; longer input is intentionally ignored by fuzzy matching. */
#define POKI_INTENT_PHRASE_MAX 64u

/* Return 1 when `s` equals any phrase in the NULL-terminated table. */
static int phraseMatchesExact(const char *s, const char *const *table) {
    size_t i = 0;

    for (i = 0; table[i] != NULL; i++) {
        if (strcmp(s, table[i]) == 0) return 1;
    }
    return 0;
}

/* Return the Levenshtein distance between two short strings, or `limit + 1`
 * as soon as it exceeds `limit`. Two fixed stack rows avoid any allocation;
 * rows are bounded so long/untrusted transcripts cannot overflow them. */
static size_t boundedEditDistance(const char *a, const char *b, size_t limit) {
    size_t alen = strlen(a);
    size_t blen = strlen(b);
    unsigned char prev[POKI_INTENT_PHRASE_MAX];
    unsigned char cur[POKI_INTENT_PHRASE_MAX];
    size_t i = 0;
    size_t j = 0;

    if (alen >= POKI_INTENT_PHRASE_MAX || blen >= POKI_INTENT_PHRASE_MAX) return limit + 1u;
    for (j = 0; j <= blen; j++)
        prev[j] = j <= limit ? (unsigned char)j : (unsigned char)(limit + 1u);
    for (i = 1; i <= alen; i++) {
        size_t best = i <= limit ? i : limit + 1u;
        cur[0] = (unsigned char)best;
        for (j = 1; j <= blen; j++) {
            size_t sub = prev[j - 1u] + (a[i - 1u] != b[j - 1u] ? 1u : 0u);
            size_t del = prev[j] + 1u;
            size_t ins = cur[j - 1u] + 1u;
            best = sub < del ? sub : del;
            if (ins < best) best = ins;
            cur[j] = best > limit ? (unsigned char)(limit + 1u) : (unsigned char)best;
        }
        for (j = 0; j <= blen; j++)
            prev[j] = cur[j];
    }
    return prev[blen];
}

/* Return 1 when `s` is within one edit (or two for long phrases) of any entry
 * in `table`. Local STT tiny models regularly substitute a single vowel
 * ("Alze il volume" for "Alza il volume", "mette in pausa" for "metti in
 * pausa"). The tight bound keeps distinct intents such as "volume su" and
 * "volume giu" (two edits apart) strictly separate, and free-form questions
 * still fall through to the LLM path. */
static int phraseMatchesNear(const char *s, const char *const *table) {
    size_t len = strlen(s);
    size_t allowed = len >= 20u ? 2u : 1u;
    size_t i = 0;

    if (len == 0 || len >= POKI_INTENT_PHRASE_MAX) return 0;
    for (i = 0; table[i] != NULL; i++) {
        size_t plen = strlen(table[i]);

        if (plen == 0 || plen >= POKI_INTENT_PHRASE_MAX) continue;
        if (plen + allowed < len || len + allowed < plen) continue;
        if (boundedEditDistance(s, table[i], allowed) <= allowed) return 1;
    }
    return 0;
}

/* Exact match first; tolerant match only as an ASR-error fallback. */
static int phraseMatches(const char *s, const char *const *table) {
    if (phraseMatchesExact(s, table)) return 1;
    return phraseMatchesNear(s, table);
}

/* Parse a decimal percentage at `s`: one to three digits in 0..100 followed by
 * one of the accepted optional suffixes. Returns 1 and stores the value on
 * success, 0 otherwise. No sign, whitespace, or trailing garbage is accepted. */
static int parseVolumeValue(const char *s, int *value_out) {
    unsigned value = 0;
    size_t digits = 0;
    const char *p = s;
    size_t i = 0;

    while (*p >= '0' && *p <= '9') {
        if (digits >= 3u) return 0;
        value = value * 10u + (unsigned)(*p - '0');
        digits++;
        p++;
        if (value > 100u) return 0;
    }
    if (digits == 0) return 0;
    for (i = 0; volume_set_suffixes[i] != NULL; i++) {
        if (strcmp(p, volume_set_suffixes[i]) == 0) {
            *value_out = (int)value;
            return 1;
        }
    }
    return 0;
}

/* =============================================================================
 * Wake word
 * ==========================================================================*/

/* Equivalent spellings of the default wake word "poki" that local STT engines
 * commonly produce. Whisper tiny writes an Italian pronunciation of "poki" as
 * "pochi"/"pocchi", sometimes voices the initial P as B ("boki", "bochi"), and
 * drops or alters the final vowel in English phrasing ("pokey", "poky",
 * "poke"); accent folding turns "Pocí" into "poci". Matching still requires a
 * whole first token, so ordinary words cannot match as a prefix. If the
 * configured wake word normalizes to any member of this group, all members are
 * accepted. The list ends with NULL. */
static const char *const poki_wake_variants[] = {
    "poki",  "pokey",  "poky",  "poke",  "pokie", "pockey", "pocki", "pocky", "pocket",
    "pochi", "pocchi", "poche", "pochy", "poci",  "boki",   "bochi", "boci",  NULL /* Terminator. */
};

int pokiIntentMatchWake(const char *normalized, const char *wake_word, char *rest_out,
                        size_t rest_size) {
    char norm_wake[64];
    const char *p = normalized;
    size_t wlen = 0;
    int rc = POKI_OK;
    int poki_variant = 0;
    static const char *const greetings[] = {"hey ", "ok ", "okay ", NULL /* Terminator. */};
    size_t i = 0;

    if (normalized == NULL || wake_word == NULL || rest_out == NULL || rest_size == 0)
        return POKI_EINVAL;
    rest_out[0] = '\0';
    rc = pokiTextNormalize(wake_word, norm_wake, sizeof(norm_wake));
    if (rc != POKI_OK) return rc == POKI_EFULL ? POKI_EINVAL : rc;
    wlen = strlen(norm_wake);
    if (wlen == 0) return POKI_EINVAL;
    poki_variant = phraseMatchesExact(norm_wake, poki_wake_variants);

    for (i = 0; greetings[i] != NULL; i++) {
        size_t glen = strlen(greetings[i]);
        if (strncmp(p, greetings[i], glen) == 0) {
            p += glen;
            break;
        }
    }
    if (poki_variant) {
        char token[64];
        size_t tlen = 0;

        while (p[tlen] != '\0' && p[tlen] != ' ')
            tlen++;
        if (tlen == 0 || tlen >= sizeof(token)) return 0;
        memcpy(token, p, tlen);
        token[tlen] = '\0';
        if (!phraseMatchesExact(token, poki_wake_variants)) return 0;
        p += tlen;
    } else {
        if (strncmp(p, norm_wake, wlen) != 0) return 0;
        p += wlen;
        if (*p != '\0' && *p != ' ') return 0;
    }
    while (*p == ' ')
        p++;
    if (strlen(p) >= rest_size) return POKI_EFULL;
    memcpy(rest_out, p, strlen(p) + 1u);
    return 1;
}

/* =============================================================================
 * Intent parsing
 * ==========================================================================*/

int pokiIntentParse(const char *normalized, pokiIntent *out) {
    size_t i = 0;

    if (normalized == NULL || out == NULL) return POKI_EINVAL;
    out->kind = POKI_INTENT_NONE;
    out->value = 0;
    if (normalized[0] == '\0') return POKI_ENOTFOUND;

    if (phraseMatches(normalized, volume_up_phrases)) {
        out->kind = POKI_INTENT_VOLUME_UP;
        return POKI_OK;
    }
    if (phraseMatches(normalized, volume_down_phrases)) {
        out->kind = POKI_INTENT_VOLUME_DOWN;
        return POKI_OK;
    }
    if (phraseMatches(normalized, mute_phrases)) {
        out->kind = POKI_INTENT_MUTE;
        return POKI_OK;
    }
    if (phraseMatches(normalized, unmute_phrases)) {
        out->kind = POKI_INTENT_UNMUTE;
        return POKI_OK;
    }
    if (phraseMatches(normalized, media_play_phrases)) {
        out->kind = POKI_INTENT_MEDIA_PLAY;
        return POKI_OK;
    }
    if (phraseMatches(normalized, media_pause_phrases)) {
        out->kind = POKI_INTENT_MEDIA_PAUSE;
        return POKI_OK;
    }
    if (phraseMatches(normalized, media_next_phrases)) {
        out->kind = POKI_INTENT_MEDIA_NEXT;
        return POKI_OK;
    }
    if (phraseMatches(normalized, media_previous_phrases)) {
        out->kind = POKI_INTENT_MEDIA_PREVIOUS;
        return POKI_OK;
    }
    if (phraseMatches(normalized, time_phrases)) {
        out->kind = POKI_INTENT_TIME;
        return POKI_OK;
    }
    if (phraseMatches(normalized, date_phrases)) {
        out->kind = POKI_INTENT_DATE;
        return POKI_OK;
    }

    for (i = 0; volume_set_prefixes[i] != NULL; i++) {
        size_t plen = strlen(volume_set_prefixes[i]);
        int value = 0;

        if (strncmp(normalized, volume_set_prefixes[i], plen) != 0) continue;
        if (!parseVolumeValue(normalized + plen, &value)) continue;
        out->kind = POKI_INTENT_VOLUME_SET;
        out->value = value;
        return POKI_OK;
    }
    return POKI_ENOTFOUND;
}

const char *pokiIntentName(int kind) {
    switch (kind) {
        case POKI_INTENT_VOLUME_UP:
            return "volume.up";
        case POKI_INTENT_VOLUME_DOWN:
            return "volume.down";
        case POKI_INTENT_VOLUME_SET:
            return "volume.set";
        case POKI_INTENT_MUTE:
            return "volume.mute";
        case POKI_INTENT_UNMUTE:
            return "volume.unmute";
        case POKI_INTENT_MEDIA_PLAY:
            return "media.play";
        case POKI_INTENT_MEDIA_PAUSE:
            return "media.pause";
        case POKI_INTENT_MEDIA_NEXT:
            return "media.next";
        case POKI_INTENT_MEDIA_PREVIOUS:
            return "media.previous";
        case POKI_INTENT_TIME:
            return "system.time";
        case POKI_INTENT_DATE:
            return "system.date";
        default:
            return "none";
    }
}
