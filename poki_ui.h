/* poki_ui.h - Terminal UI rendering helpers.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * poki_ui provides small, dependency-free rendering helpers for the CLI:
 * color/no-color/ASCII fallbacks, message formatting, aligned tables,
 * spinners, and boxed blocks. Rendering is buffer-based so tests can assert
 * exact output without touching a real terminal.
 */
#ifndef POKI_UI_H
#define POKI_UI_H

#include "poki_common.h"
#include "poki_vstr.h"

#include <stddef.h>

/* Color mode selection. */
enum pokiUiColorMode {
    POKI_UI_COLOR_AUTO = 0,
    POKI_UI_COLOR_NONE = 1,
    POKI_UI_COLOR_16 = 2,
    POKI_UI_COLOR_256 = 3,
    POKI_UI_COLOR_TRUECOLOR = 4
};

/* Glyph mode. */
enum pokiUiGlyphMode {
    POKI_UI_GLYPH_ASCII = 0,
    POKI_UI_GLYPH_UTF8 = 1
};

typedef struct pokiUi {
    int color_mode;
    int glyph_mode;
    int is_tty;
} pokiUi;

/* Initialize UI with defaults (auto-detect from env/TTY). */
POKI_API void pokiUiInit(pokiUi *ui);

/* Force modes (used by tests/flags). */
POKI_API void pokiUiSetColorMode(pokiUi *ui, int mode);
POKI_API void pokiUiSetGlyphMode(pokiUi *ui, int mode);

/* Render a status message into out: [ok] / [info] / [warn] / [error] / [ask]. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiRenderMsg(const pokiUi *ui, pokiVstr *out,
                                                      const char *kind, const char *text);

/* Render a simple aligned two-column table. Rows is array of 2*row_count strings. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiRenderTable(const pokiUi *ui, pokiVstr *out,
                                                        const char *const *rows, size_t row_count);

/* Render a spinner frame. frame is an incrementing counter. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiRenderSpinner(const pokiUi *ui, pokiVstr *out,
                                                          unsigned frame, const char *text);

/* Render a boxed block (for future approvals/messages). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiRenderBox(const pokiUi *ui, pokiVstr *out,
                                                      const char *title, const char *body);

#endif /* POKI_UI_H */
