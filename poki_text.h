/* poki_text.h - Spoken-text normalization and UTF-8 sanitization helpers.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Voice input is untrusted data. Before matching wake words or deterministic
 * commands the daemon folds a transcript into a small, deterministic ASCII form
 * (lowercase ASCII letters/digits, single spaces, common Latin accents folded).
 * Text that crosses into the UI, IPC replies, or logs is sanitized to valid
 * UTF-8 with control characters removed, so terminal escapes or invalid bytes
 * cannot reach GTK, logs, or protocol frames.
 *
 * All functions are pure: no I/O, no allocation, no global state.
 */
#ifndef POKI_TEXT_H
#define POKI_TEXT_H

#include "poki_common.h"

#include <stddef.h>

/* Fold `in` into an ASCII matching form in `out`.
 *
 * ASCII letters are lowercased, ASCII digits kept, common Latin-1 accented
 * letters folded to their base letter (for example `è` becomes `e`), other
 * characters act as word separators, runs of separators collapse to one
 * space, and leading/trailing separators are removed.
 *
 * Arguments:  in is a NUL-terminated byte string (may contain invalid UTF-8,
 *             which is treated as a separator); out has `out_size` bytes.
 * Returns:    POKI_OK, POKI_EINVAL on NULL/zero-size, or POKI_EFULL when the
 *             result (including NUL) does not fit.
 * Ownership:  `out` is caller-owned and NUL-terminated when out_size > 0. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiTextNormalize(const char *in, char *out, size_t out_size);

/* Return 1 when `in[0..len-1]` is valid UTF-8, 0 otherwise. NULL with len 0 is
 * valid; NULL with len > 0 is invalid. Rejects overlongs, surrogates, values
 * above U+10FFFF, and truncated sequences. */
POKI_API int pokiTextUtf8Valid(const char *in, size_t len);

/* Sanitize arbitrary bytes into safe display text in `out`.
 *
 * Invalid UTF-8 bytes and C0/C1 control code points are dropped (TAB and
 * newlines are treated as whitespace), CRLF/CR become LF, runs of spaces are
 * collapsed, and leading/trailing whitespace is trimmed. With
 * `keep_newlines` non-zero, single line breaks are preserved and runs of more
 * than two newlines collapse to two; otherwise newlines become spaces.
 *
 * Arguments:  in/in_len are the input bytes (in may be NULL only if in_len is
 *             0); out has `out_size` bytes; keep_newlines selects multiline
 *             display mode.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EFULL if the sanitized text does
 *             not fit (out is still NUL-terminated when out_size > 0).
 * Ownership:  `out` is caller-owned. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiTextSanitize(const char *in, size_t in_len, char *out,
                                                      size_t out_size, int keep_newlines);

#endif /* POKI_TEXT_H */
