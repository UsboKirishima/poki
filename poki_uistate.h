/* poki_uistate.h - Daemon -> GUI display state snapshot and text protocol.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * The daemon owns a single pokiUiState value (seq, mode, sanitized text). IPC
 * command POKI_IPC_CMD_UI_STATE serializes it as one line:
 *
 *   seq=<u64> mode=<hidden|listening|thinking|reply|error> text=<utf-8>
 *
 * `text` is the trailing field and is always sanitized single-line UTF-8 with
 * control characters removed, so it cannot inject protocol fields or terminal
 * escapes into the GUI. The GUI polls this command, compares seq, and updates
 * its floating card. All functions are pure and allocation-free.
 */
#ifndef POKI_UISTATE_H
#define POKI_UISTATE_H

#include "poki_common.h"

#include <stddef.h>
#include <stdint.h>

#define POKI_UI_STATE_TEXT_MAX 2048u /* Display text bytes including NUL. */

/* Visual modes shown by poki-gui. */
enum pokiUiMode {
    POKI_UI_MODE_HIDDEN = 0,    /* No card; idle waiting for the wake word. */
    POKI_UI_MODE_LISTENING = 1, /* Wake word detected; waiting for a command. */
    POKI_UI_MODE_THINKING = 2,  /* Running deterministic action or LLM request. */
    POKI_UI_MODE_REPLY = 3,     /* Showing an answer/action result. */
    POKI_UI_MODE_ERROR = 4      /* Showing a failure explanation. */
};

/* One display snapshot. Zero-initialize then call pokiUiStateInit(). */
typedef struct pokiUiState {
    uint64_t seq;                      /* Increments on every visible change. */
    int mode;                          /* enum pokiUiMode. */
    char text[POKI_UI_STATE_TEXT_MAX]; /* Sanitized single-line display text. */
} pokiUiState;

/* Reset `state` to hidden, seq 0, empty text. NULL is safe. */
POKI_API void pokiUiStateInit(pokiUiState *state);

/* Update mode and text, increment seq, and sanitize text to single-line UTF-8.
 *
 * Text longer than the buffer is truncated at a UTF-8 boundary. A NULL/empty
 * text clears the text field. Invalid mode or NULL state changes nothing.
 * Returns: POKI_OK or POKI_EINVAL. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiStateSet(pokiUiState *state, int mode, const char *text);

/* Return the stable lowercase token for a mode ("hidden", "listening", ...). */
POKI_API const char *pokiUiStateModeName(int mode);

/* Format `state` into the single-line IPC payload. Returns POKI_OK, POKI_EINVAL,
 * or POKI_EFULL when out is too small. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiStateFormat(const pokiUiState *state, char *out,
                                                       size_t out_size);

/* Parse an IPC UI_STATE payload into `out` (defensively re-sanitizes text).
 * Returns POKI_OK, POKI_EINVAL, or POKI_EPARSE. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiUiStateParse(const char *payload, pokiUiState *out);

#endif /* POKI_UISTATE_H */
