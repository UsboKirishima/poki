/* poki_uistate.c - Daemon -> GUI display state snapshot and text protocol.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Pure state mutation, formatting, and parsing. Text is sanitized on both
 * sides: the daemon never exports raw transcript text, and the GUI parser
 * re-sanitizes so a malformed payload cannot inject control bytes into GTK.
 */

#include "poki_uistate.h"

#include "poki_text.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

/* =============================================================================
 * Mode names and state updates
 * ==========================================================================*/

const char *pokiUiStateModeName(int mode) {
    switch (mode) {
        case POKI_UI_MODE_HIDDEN:
            return "hidden";
        case POKI_UI_MODE_LISTENING:
            return "listening";
        case POKI_UI_MODE_THINKING:
            return "thinking";
        case POKI_UI_MODE_REPLY:
            return "reply";
        case POKI_UI_MODE_ERROR:
            return "error";
        default:
            return "hidden";
    }
}

/* Parse a mode token into its enum value, or -1 when unknown. */
static int modeFromName(const char *name, size_t len) {
    static const struct {
        const char *name;
        int mode;
    } modes[] = {
        {"hidden", POKI_UI_MODE_HIDDEN},     {"listening", POKI_UI_MODE_LISTENING},
        {"thinking", POKI_UI_MODE_THINKING}, {"reply", POKI_UI_MODE_REPLY},
        {"error", POKI_UI_MODE_ERROR},       {NULL, 0} /* Terminator. */
    };
    size_t i = 0;

    for (i = 0; modes[i].name != NULL; i++) {
        if (strlen(modes[i].name) == len && memcmp(modes[i].name, name, len) == 0)
            return modes[i].mode;
    }
    return -1;
}

void pokiUiStateInit(pokiUiState *state) {
    if (state == NULL) return;
    memset(state, 0, sizeof(*state));
    state->seq = 0;
    state->mode = POKI_UI_MODE_HIDDEN;
    state->text[0] = '\0';
}

int pokiUiStateSet(pokiUiState *state, int mode, const char *text) {
    int rc = POKI_OK;

    if (state == NULL) return POKI_EINVAL;
    if (mode < POKI_UI_MODE_HIDDEN || mode > POKI_UI_MODE_ERROR) return POKI_EINVAL;
    state->mode = mode;
    state->text[0] = '\0';
    if (mode == POKI_UI_MODE_HIDDEN || text == NULL || text[0] == '\0') {
        state->seq++;
        return POKI_OK;
    }
    rc = pokiTextSanitize(text, strlen(text), state->text, sizeof(state->text), 0);
    /* EFULL still leaves a valid truncated UTF-8 prefix in state->text. */
    if (rc != POKI_OK && rc != POKI_EFULL) {
        state->text[0] = '\0';
        return rc;
    }
    state->seq++;
    return POKI_OK;
}

/* =============================================================================
 * Wire formatting and parsing
 * ==========================================================================*/

int pokiUiStateFormat(const pokiUiState *state, char *out, size_t out_size) {
    int n = 0;

    if (state == NULL || out == NULL || out_size == 0) return POKI_EINVAL;
    out[0] = '\0';
    if (state->mode < POKI_UI_MODE_HIDDEN || state->mode > POKI_UI_MODE_ERROR) return POKI_EINVAL;
    n = snprintf(out, out_size, "seq=%llu mode=%s text=%s", (unsigned long long)state->seq,
                 pokiUiStateModeName(state->mode), state->text);
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return POKI_EFULL;
    }
    return POKI_OK;
}

/* Parse an unsigned decimal uint64 at `*p`, advancing past digits. */
static int parseU64(const char **p, uint64_t *out) {
    const char *s = *p;
    uint64_t v = 0;

    if (*s < '0' || *s > '9') return POKI_EPARSE;
    while (*s >= '0' && *s <= '9') {
        unsigned d = (unsigned)(*s - '0');
        if (v > (UINT64_MAX - d) / 10u) return POKI_EPARSE;
        v = v * 10u + d;
        s++;
    }
    *p = s;
    *out = v;
    return POKI_OK;
}

int pokiUiStateParse(const char *payload, pokiUiState *out) {
    const char *p = payload;
    uint64_t seq = 0;
    const char *mode_start = NULL;
    size_t mode_len = 0;
    int mode = -1;
    const char *text = NULL;
    int rc = POKI_OK;

    if (payload == NULL || out == NULL) return POKI_EINVAL;
    pokiUiStateInit(out);
    if (strncmp(p, "seq=", 4u) != 0) return POKI_EPARSE;
    p += 4;
    rc = parseU64(&p, &seq);
    if (rc != POKI_OK) return rc;
    if (strncmp(p, " mode=", 6u) != 0) return POKI_EPARSE;
    p += 6;
    mode_start = p;
    while (*p != '\0' && *p != ' ')
        p++;
    mode_len = (size_t)(p - mode_start);
    mode = modeFromName(mode_start, mode_len);
    if (mode < 0) return POKI_EPARSE;
    if (strncmp(p, " text=", 6u) != 0) return POKI_EPARSE;
    p += 6;
    text = p;

    out->seq = seq;
    out->mode = mode;
    out->text[0] = '\0';
    if (text[0] != '\0' && mode != POKI_UI_MODE_HIDDEN) {
        rc = pokiTextSanitize(text, strlen(text), out->text, sizeof(out->text), 0);
        if (rc != POKI_OK && rc != POKI_EFULL) {
            pokiUiStateInit(out);
            return rc;
        }
    }
    return POKI_OK;
}
