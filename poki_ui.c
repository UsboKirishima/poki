/* poki_ui.c - Terminal UI rendering helpers.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Buffer-based rendering for CLI output. No raw printf outside this module in
 * future CLI code. Supports NO_COLOR, TERM=dumb, and non-TTY fallback.
 */

#include "poki_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* =============================================================================
 * Capability detection
 * ==========================================================================*/

/* Detect terminal color support from NO_COLOR, TERM, COLORTERM, and isatty().
 *
 * Honors https://no-color.org (any present NO_COLOR disables color) and avoids
 * emitting ANSI escapes when stdout is redirected to a pipe or file.
 *
 * Returns:    one of POKI_UI_COLOR_*. */
static int detectColorMode(void) {
    const char *term = getenv("TERM");
    const char *colorterm = getenv("COLORTERM");
    if (getenv("NO_COLOR") != NULL) return POKI_UI_COLOR_NONE;
    if (term != NULL && strcmp(term, "dumb") == 0) return POKI_UI_COLOR_NONE;
    if (!isatty(STDOUT_FILENO)) return POKI_UI_COLOR_NONE;
    if (colorterm && (strstr(colorterm, "truecolor") || strstr(colorterm, "24bit")))
        return POKI_UI_COLOR_TRUECOLOR;
    if (term && strstr(term, "256color")) return POKI_UI_COLOR_256;
    if (term) return POKI_UI_COLOR_16;
    return POKI_UI_COLOR_NONE;
}

/* Detect UTF-8 glyph support from LC_ALL, LC_CTYPE, LANG, and TERM.
 *
 * Returns:    POKI_UI_GLYPH_UTF8 or POKI_UI_GLYPH_ASCII. */
static int detectGlyphMode(void) {
    const char *term = getenv("TERM");
    const char *ctype = getenv("LC_ALL");
    if (ctype == NULL || ctype[0] == '\0') ctype = getenv("LC_CTYPE");
    if (ctype == NULL || ctype[0] == '\0') ctype = getenv("LANG");
    if (term && strcmp(term, "dumb") == 0) return POKI_UI_GLYPH_ASCII;
    if (ctype && (strstr(ctype, "UTF-8") || strstr(ctype, "utf8"))) return POKI_UI_GLYPH_UTF8;
    return POKI_UI_GLYPH_ASCII;
}

/* =============================================================================
 * Lifecycle and configuration
 * ==========================================================================*/

/* Populate `ui` by auto-detecting TTY status, color mode, and glyph mode.
 *
 * Arguments:  ui may be NULL (no-op). */
void pokiUiInit(pokiUi *ui) {
    if (ui == NULL) return;
    ui->is_tty = isatty(STDOUT_FILENO) ? 1 : 0;
    ui->color_mode = detectColorMode();
    ui->glyph_mode = detectGlyphMode();
}

/* Force `ui->color_mode` to `mode`.
 *
 * Arguments:  ui may be NULL (no-op); mode is a POKI_UI_COLOR_* value. */
void pokiUiSetColorMode(pokiUi *ui, int mode) {
    if (ui == NULL) return;
    ui->color_mode = mode;
}

/* Force `ui->glyph_mode` to `mode`.
 *
 * Arguments:  ui may be NULL (no-op); mode is a POKI_UI_GLYPH_* value. */
void pokiUiSetGlyphMode(pokiUi *ui, int mode) {
    if (ui == NULL) return;
    ui->glyph_mode = mode;
}

/* =============================================================================
 * ANSI styling helpers
 * ==========================================================================*/

/* Return the ANSI SGR color prefix for a status tag (`ok`, `info`, etc.).
 *
 * Arguments:  ui controls whether color is enabled; kind is non-NULL tag name.
 * Returns:    static escape sequence or "" when color is disabled/unknown. */
static const char *kindColor(const pokiUi *ui, const char *kind) {
    if (ui == NULL || ui->color_mode == POKI_UI_COLOR_NONE) return "";
    if (strcmp(kind, "ok") == 0) return "\033[32m";
    if (strcmp(kind, "info") == 0) return "\033[36m";
    if (strcmp(kind, "warn") == 0) return "\033[33m";
    if (strcmp(kind, "error") == 0) return "\033[31m";
    if (strcmp(kind, "ask") == 0) return "\033[35m";
    return "";
}

/* Return the ANSI reset escape sequence when color is active, else "".
 *
 * Arguments:  ui controls whether color is enabled (NULL disables color). */
static const char *colorReset(const pokiUi *ui) {
    if (ui == NULL || ui->color_mode == POKI_UI_COLOR_NONE) return "";
    return "\033[0m";
}

/* =============================================================================
 * Buffer-based renderers
 * ==========================================================================*/

/* Append a formatted status line (`[kind] text\n`) into `out`.
 *
 * Arguments:  ui controls color (NULL renders plain); out, kind, text non-NULL.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, or POKI_ENOMEM. */
int pokiUiRenderMsg(const pokiUi *ui, pokiVstr *out, const char *kind, const char *text) {
    const char *c = NULL;
    const char *r = NULL;
    if (out == NULL || kind == NULL || text == NULL) return POKI_EINVAL;
    c = kindColor(ui, kind);
    r = colorReset(ui);
    return pokiVstrAppendFmt(out, "%s[%s]%s %s\n", c, kind, r, text);
}

/* Append an aligned two-column key/value table into `out`.
 *
 * Computes the widest key in pass 1, then pads each key in pass 2 so values
 * start at a consistent column. NULL cell strings are rendered as "".
 *
 * Arguments:  ui is reserved (may be NULL); out is non-NULL; rows contains
 *             `2 * row_count` pointers (key, value pairs).
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, or POKI_ENOMEM. */
int pokiUiRenderTable(const pokiUi *ui, pokiVstr *out, const char *const *rows, size_t row_count) {
    size_t i = 0;
    size_t max0 = 0;
    (void)ui;
    if (out == NULL || (rows == NULL && row_count > 0)) return POKI_EINVAL;
    for (i = 0; i < row_count; i++) {
        size_t l = strlen(rows[i * 2] ? rows[i * 2] : "");
        if (l > max0) max0 = l;
    }
    for (i = 0; i < row_count; i++) {
        const char *k = rows[i * 2] ? rows[i * 2] : "";
        const char *v = rows[i * 2 + 1] ? rows[i * 2 + 1] : "";
        int rc = pokiVstrAppendFmt(out, "%-*s  %s\n", (int)max0, k, v);
        if (rc != POKI_OK) return rc;
    }
    return POKI_OK;
}

/* Append one spinner frame (`\r<glyph> <text>`) into `out`.
 *
 * Arguments:  ui selects glyph table (may be NULL); out and text are non-NULL;
 *             frame is incremented by the caller and wrapped mod 4.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, or POKI_ENOMEM. */
int pokiUiRenderSpinner(const pokiUi *ui, pokiVstr *out, unsigned frame, const char *text) {
    static const char *ascii[] = {"|", "/", "-", "\\"};
    static const char *utf8[] = {"|", "/", "-", "\\"}; /* keep ASCII-safe in source */
    const char *glyph = NULL;
    int use_utf8 = (ui != NULL && ui->glyph_mode == POKI_UI_GLYPH_UTF8);
    if (out == NULL || text == NULL) return POKI_EINVAL;
    glyph = use_utf8 ? utf8[frame % 4] : ascii[frame % 4];
    return pokiVstrAppendFmt(out, "\r%s %s", glyph, text);
}

/* Append a simple ASCII-framed box with a title line and body line into `out`.
 *
 * Width is max(strlen(title), strlen(body), 20) so short messages still look
 * balanced.
 *
 * Arguments:  ui selects glyph mode (may be NULL); out is non-NULL; title and
 *             body may be NULL (rendered as empty lines).
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, or POKI_ENOMEM. */
int pokiUiRenderBox(const pokiUi *ui, pokiVstr *out, const char *title, const char *body) {
    int ascii = (ui == NULL || ui->glyph_mode == POKI_UI_GLYPH_ASCII);
    const char *tl = ascii ? "+" : "+";
    const char *tr = ascii ? "+" : "+";
    const char *bl = ascii ? "+" : "+";
    const char *br = ascii ? "+" : "+";
    const char *h = ascii ? "-" : "-";
    const char *v = ascii ? "|" : "|";
    size_t width = 0;
    size_t tlen = title ? strlen(title) : 0;
    size_t blen = body ? strlen(body) : 0;
    size_t i = 0;
    int rc = POKI_OK;
    (void)tr;
    (void)bl;
    (void)br;
    width = tlen > blen ? tlen : blen;
    if (width < 20) width = 20;
    rc = pokiVstrAppendFmt(out, "%s", tl);
    if (rc != POKI_OK) return rc;
    for (i = 0; i < width + 2; i++) {
        rc = pokiVstrAppend(out, h);
        if (rc != POKI_OK) return rc;
    }
    rc = pokiVstrAppendFmt(out, "+\n");
    if (rc != POKI_OK) return rc;
    rc = pokiVstrAppendFmt(out, "%s %-*s %s\n", v, (int)width, title ? title : "", v);
    if (rc != POKI_OK) return rc;
    rc = pokiVstrAppendFmt(out, "%s", tl);
    if (rc != POKI_OK) return rc;
    for (i = 0; i < width + 2; i++) {
        rc = pokiVstrAppend(out, h);
        if (rc != POKI_OK) return rc;
    }
    rc = pokiVstrAppendFmt(out, "+\n");
    if (rc != POKI_OK) return rc;
    rc = pokiVstrAppendFmt(out, "%s %-*s %s\n", v, (int)width, body ? body : "", v);
    if (rc != POKI_OK) return rc;
    rc = pokiVstrAppendFmt(out, "%s", tl);
    if (rc != POKI_OK) return rc;
    for (i = 0; i < width + 2; i++) {
        rc = pokiVstrAppend(out, h);
        if (rc != POKI_OK) return rc;
    }
    rc = pokiVstrAppendFmt(out, "+\n");
    return rc;
}
