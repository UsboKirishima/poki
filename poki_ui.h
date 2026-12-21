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

/* =============================================================================
 * Modes and context
 * ==========================================================================*/

/* Color capability mode used when rendering terminal status tags. */
enum pokiUiColorMode {
    POKI_UI_COLOR_AUTO = 0,     /* Auto-detect from env and TTY state. */
    POKI_UI_COLOR_NONE = 1,     /* Disable ANSI escape sequences. */
    POKI_UI_COLOR_16 = 2,       /* Basic 16-color ANSI output. */
    POKI_UI_COLOR_256 = 3,      /* 256-color terminal output. */
    POKI_UI_COLOR_TRUECOLOR = 4 /* 24-bit RGB terminal output. */
};

/* Glyph set mode for spinners and borders. */
enum pokiUiGlyphMode {
    POKI_UI_GLYPH_ASCII = 0, /* 7-bit ASCII only (safe on dumb/non-UTF-8). */
    POKI_UI_GLYPH_UTF8 = 1   /* UTF-8 locale detected (may use richer glyphs). */
};

/* Rendering configuration context. Holds no heap memory. */
typedef struct pokiUi {
    int color_mode; /* Active POKI_UI_COLOR_* mode. */
    int glyph_mode; /* Active POKI_UI_GLYPH_* mode. */
    int is_tty;     /* 1 if stdout is a TTY at init time, 0 otherwise. */
} pokiUi;

/* =============================================================================
 * Lifecycle and configuration
 * ==========================================================================*/

/* Initialize `ui` by inspecting NO_COLOR, TERM, COLORTERM, locale, and TTY.
 *
 * Arguments:  ui is caller-owned storage (NULL is a safe no-op). */
POKI_API void pokiUiInit(pokiUi *ui);

/* Override the detected color mode (e.g. for CLI flags or unit tests).
 *
 * Arguments:  ui may be NULL (no-op); mode is a POKI_UI_COLOR_* value. */
POKI_API void pokiUiSetColorMode(pokiUi *ui, int mode);

/* Override the detected glyph mode (e.g. for CLI flags or unit tests).
 *
 * Arguments:  ui may be NULL (no-op); mode is a POKI_UI_GLYPH_* value. */
POKI_API void pokiUiSetGlyphMode(pokiUi *ui, int mode);

/* =============================================================================
 * Buffer-based renderers
 * ==========================================================================*/

/* Append a status line (`[kind] text\n`) into `out` with optional ANSI color.
 *
 * Arguments:  ui configures color (NULL renders plain text); out, kind, and
 *             text are non-NULL. Recognized kinds: ok, info, warn, error, ask.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiRenderMsg(const pokiUi *ui, pokiVstr *out,
                                                     const char *kind, const char *text);

/* Append an aligned two-column table into `out`.
 *
 * Arguments:  ui is reserved for future styling (may be NULL); out is non-NULL;
 *             rows holds `2 * row_count` strings in (key, value) pairs.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiRenderTable(const pokiUi *ui, pokiVstr *out,
                                                       const char *const *rows, size_t row_count);

/* Append one carriage-return spinner frame (`\r<glyph> <text>`) into `out`.
 *
 * Arguments:  ui selects glyph set (may be NULL); out and text are non-NULL;
 *             frame is an incrementing counter wrapped modulo 4.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiRenderSpinner(const pokiUi *ui, pokiVstr *out,
                                                         unsigned frame, const char *text);

/* Append a simple framed box with a title row and body row into `out`.
 *
 * Arguments:  ui selects glyph set (may be NULL); out is non-NULL; title and
 *             body may be NULL (treated as empty strings).
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, or POKI_ENOMEM. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiRenderBox(const pokiUi *ui, pokiVstr *out,
                                                     const char *title, const char *body);

#endif /* POKI_UI_H */
