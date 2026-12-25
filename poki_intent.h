/* poki_intent.h - Deterministic wake-word and command intent matching.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Spoken text is untrusted data. This module never executes anything: it maps
 * an already-normalized ASCII transcript (see pokiTextNormalize()) to a small
 * closed set of typed intents with bounded numeric arguments. Anything that
 * does not match a deterministic command is left for the optional LLM path.
 *
 * Wake-word matching accepts the configured word at the start of the
 * normalized transcript, optionally preceded by a short greeting ("hey", "ok",
 * "okay"). The remainder of the transcript is returned so "poki che ore sono"
 * works as a one-shot command while a bare "poki" starts a command session.
 */
#ifndef POKI_INTENT_H
#define POKI_INTENT_H

#include "poki_common.h"

#include <stddef.h>

/* =============================================================================
 * Types
 * ==========================================================================*/

/* Closed set of deterministic intents. Values are stable for logging/tests. */
enum pokiIntentKind {
    POKI_INTENT_NONE = 0,       /* No deterministic intent; eligible for LLM. */
    POKI_INTENT_VOLUME_UP = 1,  /* Raise output volume by one step. */
    POKI_INTENT_VOLUME_DOWN,    /* Lower output volume by one step. */
    POKI_INTENT_VOLUME_SET,     /* Set output volume to `value` percent (0..100). */
    POKI_INTENT_MUTE,           /* Mute output audio. */
    POKI_INTENT_UNMUTE,         /* Unmute output audio. */
    POKI_INTENT_MEDIA_PLAY,     /* Start/resume media playback. */
    POKI_INTENT_MEDIA_PAUSE,    /* Pause media playback. */
    POKI_INTENT_MEDIA_NEXT,     /* Next media track. */
    POKI_INTENT_MEDIA_PREVIOUS, /* Previous media track. */
    POKI_INTENT_TIME,           /* Speak the current local time. */
    POKI_INTENT_DATE            /* Speak the current local date. */
};

/* One parsed intent and its typed argument. `value` is only meaningful for
 * POKI_INTENT_VOLUME_SET and is guaranteed to be within 0..100. */
typedef struct pokiIntent {
    int kind;  /* enum pokiIntentKind. */
    int value; /* 0..100 for VOLUME_SET, otherwise 0. */
} pokiIntent;

/* =============================================================================
 * Wake word and intent matching
 * ==========================================================================*/

/* Match a wake word at the start of a normalized transcript.
 *
 * Optional greeting prefixes "hey ", "ok ", and "okay " are accepted before
 * the wake word. The wake word itself is normalized internally, so config
 * values with punctuation or case still work. Matching requires a token
 * boundary: "pokibook" does not match wake word "poki". When the configured
 * wake word is the default "poki" (or a common STT spelling of it), equivalent
 * first tokens such as "pochi", "pokey", "poky", "boki", or "bochi" are
 * accepted so local STT spelling variance does not disable activation.
 *
 * Arguments:  normalized is lowercase ASCII from pokiTextNormalize();
 *             wake_word is the configured wake word (may contain UTF-8);
 *             rest_out has `rest_size` bytes and receives any trailing command
 *             text without leading/trailing spaces (empty for a bare wake).
 * Returns:    1 on match, 0 when the transcript does not start with the wake
 *             word, POKI_EINVAL for NULL/empty invalid arguments, or
 *             POKI_EFULL when rest_out is too small for the remainder.
 * Ownership:  rest_out is caller-owned and NUL-terminated on success/0. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIntentMatchWake(const char *normalized,
                                                         const char *wake_word, char *rest_out,
                                                         size_t rest_size);

/* Parse a normalized transcript into a deterministic intent.
 *
 * Recognizes Italian and English phrases for volume, mute, media transport,
 * time, and date. Argument values are parsed as base-10 integers and rejected
 * when outside 0..100 or when trailing words are invalid.
 *
 * Arguments:  normalized is lowercase ASCII from pokiTextNormalize(); out is
 *             non-NULL and is always reset (kind=NONE, value=0) first.
 * Returns:    POKI_OK when an intent matched, POKI_ENOTFOUND when the text is
 *             not a deterministic command, or POKI_EINVAL on bad arguments. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiIntentParse(const char *normalized, pokiIntent *out);

/* Return a stable lowercase identifier for an intent kind (for logs/JSON). */
POKI_API const char *pokiIntentName(int kind);

#endif /* POKI_INTENT_H */
