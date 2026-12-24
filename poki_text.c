/* poki_text.c - Spoken-text normalization and UTF-8 sanitization helpers.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Pure functions only: no I/O, no allocation, no global state. See
 * poki_text.h for the contracts. The UTF-8 decoder is strict because both the
 * normalizer and sanitizer are exposed to untrusted transcripts and IPC bytes.
 */

#include "poki_text.h"

#include <stdint.h>
#include <string.h>

/* =============================================================================
 * UTF-8 decoding and encoding
 * ==========================================================================*/

/* Decode one strict UTF-8 code point from `s[0..avail-1]`.
 *
 * Arguments:  s points to the first byte; avail is remaining byte count;
 *             cp receives the decoded code point on success.
 * Returns:    byte length (1..4), or 0 for invalid/truncated/overlong input.
 * Threading:  pure function, safe from any thread. */
static size_t decodeUtf8(const unsigned char *s, size_t avail, uint32_t *cp) {
    unsigned char c = s[0];
    uint32_t v = 0;

    if (c < 0x80u) {
        *cp = (uint32_t)c;
        return 1;
    }
    if (c >= 0xc2u && c <= 0xdfu) {
        if (avail < 2u || (s[1] & 0xc0u) != 0x80u) return 0;
        *cp = ((uint32_t)(c & 0x1fu) << 6) | (uint32_t)(s[1] & 0x3fu);
        return 2;
    }
    if (c >= 0xe0u && c <= 0xefu) {
        if (avail < 3u || (s[1] & 0xc0u) != 0x80u || (s[2] & 0xc0u) != 0x80u) return 0;
        v = ((uint32_t)(c & 0x0fu) << 12) | ((uint32_t)(s[1] & 0x3fu) << 6) |
            (uint32_t)(s[2] & 0x3fu);
        if (v < 0x800u || (v >= 0xd800u && v <= 0xdfffu)) return 0;
        *cp = v;
        return 3;
    }
    if (c >= 0xf0u && c <= 0xf4u) {
        if (avail < 4u || (s[1] & 0xc0u) != 0x80u || (s[2] & 0xc0u) != 0x80u ||
            (s[3] & 0xc0u) != 0x80u)
            return 0;
        v = ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(s[1] & 0x3fu) << 12) |
            ((uint32_t)(s[2] & 0x3fu) << 6) | (uint32_t)(s[3] & 0x3fu);
        if (v < 0x10000u || v > 0x10ffffu) return 0;
        *cp = v;
        return 4;
    }
    return 0;
}

/* Encode one Unicode code point as UTF-8 into `out[0..out_size-1]`.
 *
 * Arguments:  cp is a valid scalar value; out has `out_size` bytes (>= 4
 *             required for code points above U+FFFF).
 * Returns:    number of bytes written (1..4), or 0 if it does not fit. */
static size_t encodeUtf8(uint32_t cp, char *out, size_t out_size) {
    if (cp < 0x80u) {
        if (out_size < 1u) return 0;
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        if (out_size < 2u) return 0;
        out[0] = (char)(0xc0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3fu));
        return 2;
    }
    if (cp < 0x10000u) {
        if (out_size < 3u) return 0;
        out[0] = (char)(0xe0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3fu));
        out[2] = (char)(0x80u | (cp & 0x3fu));
        return 3;
    }
    if (cp <= 0x10ffffu && out_size >= 4u) {
        out[0] = (char)(0xf0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3fu));
        out[3] = (char)(0x80u | (cp & 0x3fu));
        return 4;
    }
    return 0;
}

/* =============================================================================
 * Normalization
 * ==========================================================================*/

/* Map a common Latin letter code point to its ASCII base letter.
 *
 * Covers Latin-1 Supplement letters plus a few ligatures; returns 0 for code
 * points that should act as word separators. Output may be two characters
 * (`ss` for sharp s, `ae`, `oe`). */
static size_t foldLatin(uint32_t cp, char out[2]) {
    struct pair {
        uint32_t cp;
        char a;
        char b;
    };
    static const struct pair table[] = {
        {0x00c0, 'a', 0},   {0x00c1, 'a', 0}, {0x00c2, 'a', 0},   {0x00c3, 'a', 0},
        {0x00c4, 'a', 0},   {0x00c5, 'a', 0}, {0x00c6, 'a', 'e'}, {0x00c7, 'c', 0},
        {0x00c8, 'e', 0},   {0x00c9, 'e', 0}, {0x00ca, 'e', 0},   {0x00cb, 'e', 0},
        {0x00cc, 'i', 0},   {0x00cd, 'i', 0}, {0x00ce, 'i', 0},   {0x00cf, 'i', 0},
        {0x00d1, 'n', 0},   {0x00d2, 'o', 0}, {0x00d3, 'o', 0},   {0x00d4, 'o', 0},
        {0x00d5, 'o', 0},   {0x00d6, 'o', 0}, {0x00d8, 'o', 0},   {0x00d9, 'u', 0},
        {0x00da, 'u', 0},   {0x00db, 'u', 0}, {0x00dc, 'u', 0},   {0x00dd, 'y', 0},
        {0x00df, 's', 's'}, {0x00e0, 'a', 0}, {0x00e1, 'a', 0},   {0x00e2, 'a', 0},
        {0x00e3, 'a', 0},   {0x00e4, 'a', 0}, {0x00e5, 'a', 0},   {0x00e6, 'a', 'e'},
        {0x00e7, 'c', 0},   {0x00e8, 'e', 0}, {0x00e9, 'e', 0},   {0x00ea, 'e', 0},
        {0x00eb, 'e', 0},   {0x00ec, 'i', 0}, {0x00ed, 'i', 0},   {0x00ee, 'i', 0},
        {0x00ef, 'i', 0},   {0x00f1, 'n', 0}, {0x00f2, 'o', 0},   {0x00f3, 'o', 0},
        {0x00f4, 'o', 0},   {0x00f5, 'o', 0}, {0x00f6, 'o', 0},   {0x00f8, 'o', 0},
        {0x00f9, 'u', 0},   {0x00fa, 'u', 0}, {0x00fb, 'u', 0},   {0x00fc, 'u', 0},
        {0x00fd, 'y', 0},   {0x00ff, 'y', 0}, {0x0152, 'o', 'e'}, {0x0153, 'o', 'e'},
    };
    size_t i = 0;

    for (i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (table[i].cp == cp) {
            out[0] = table[i].a;
            if (table[i].b != 0) {
                out[1] = table[i].b;
                return 2;
            }
            return 1;
        }
    }
    return 0;
}

/* Append one ASCII byte to `out` while reserving room for the NUL terminator.
 *
 * Returns:    POKI_OK, or POKI_EFULL (output marked terminated). */
static int appendByte(char *out, size_t out_size, size_t *len, char ch) {
    if (*len + 1u >= out_size) {
        out[out_size - 1u] = '\0';
        return POKI_EFULL;
    }
    out[(*len)++] = ch;
    out[*len] = '\0';
    return POKI_OK;
}

int pokiTextNormalize(const char *in, char *out, size_t out_size) {
    size_t i = 0;
    size_t len = 0;
    int pending_space = 0;
    int rc = POKI_OK;

    if (out == NULL || out_size == 0) return POKI_EINVAL;
    out[0] = '\0';
    if (in == NULL) return POKI_EINVAL;

    for (i = 0; in[i] != '\0';) {
        uint32_t cp = 0;
        size_t n = decodeUtf8((const unsigned char *)in + i, strlen(in + i), &cp);
        char folded[2];
        size_t fn = 0;
        size_t k = 0;

        if (n == 0) {
            /* Invalid bytes separate words; skip one byte and resync. */
            i++;
            if (len > 0) pending_space = 1;
            continue;
        }
        i += n;
        if (cp < 0x80u) {
            if (cp >= 'A' && cp <= 'Z') {
                folded[0] = (char)(cp - 'A' + 'a');
                fn = 1;
            } else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
                folded[0] = (char)cp;
                fn = 1;
            } else if (cp < 0x20u || cp == 0x7fu) {
                /* Control bytes never join words. */
                fn = 0;
            } else {
                fn = 0;
            }
        } else {
            fn = foldLatin(cp, folded);
        }
        if (fn == 0) {
            if (len > 0) pending_space = 1;
            continue;
        }
        if (pending_space && len > 0) {
            rc = appendByte(out, out_size, &len, ' ');
            if (rc != POKI_OK) return rc;
        }
        pending_space = 0;
        for (k = 0; k < fn; k++) {
            rc = appendByte(out, out_size, &len, folded[k]);
            if (rc != POKI_OK) return rc;
        }
    }
    out[len] = '\0';
    return POKI_OK;
}

/* =============================================================================
 * Validation and sanitization
 * ==========================================================================*/

int pokiTextUtf8Valid(const char *in, size_t len) {
    size_t i = 0;

    if (in == NULL) return len == 0;
    while (i < len) {
        uint32_t cp = 0;
        size_t n = decodeUtf8((const unsigned char *)in + i, len - i, &cp);
        if (n == 0) return 0;
        i += n;
    }
    return 1;
}

/* Append bytes to the sanitizer output while reserving the NUL terminator.
 *
 * Returns:    POKI_OK, or POKI_EFULL (out remains NUL-terminated). */
static int emitBytes(char *out, size_t out_size, size_t *pos, const char *bytes, size_t n) {
    if (n > out_size - 1u - *pos) {
        out[out_size - 1u] = '\0';
        return POKI_EFULL;
    }
    memcpy(out + *pos, bytes, n);
    *pos += n;
    out[*pos] = '\0';
    return POKI_OK;
}

int pokiTextSanitize(const char *in, size_t in_len, char *out, size_t out_size, int keep_newlines) {
    size_t i = 0;
    size_t pos = 0;
    size_t newlines = 0;
    int pending_space = 0;
    int started = 0;
    int rc = POKI_OK;

    if (out == NULL || out_size == 0) return POKI_EINVAL;
    out[0] = '\0';
    if (in == NULL && in_len > 0) return POKI_EINVAL;
    if (in == NULL) in_len = 0;

    while (i < in_len) {
        uint32_t cp = 0;
        size_t n = decodeUtf8((const unsigned char *)in + i, in_len - i, &cp);
        char enc[4];
        size_t en = 0;

        if (n == 0) {
            i++;
            continue;
        }
        i += n;

        if (cp == '\r' || cp == '\n') {
            /* CRLF counts as one newline: swallow CR when followed by LF. */
            if (cp == '\r' && i < in_len && in[i] == '\n') i++;
            pending_space = 0;
            if (!keep_newlines) {
                if (started) pending_space = 1;
                continue;
            }
            if (!started) continue;
            if (newlines < 2u) {
                rc = emitBytes(out, out_size, &pos, "\n", 1u);
                if (rc != POKI_OK) return rc;
                newlines++;
            }
            continue;
        }
        if (cp == ' ' || cp == '\t') {
            if (started) pending_space = 1;
            continue;
        }
        if (cp < 0x20u || cp == 0x7fu || (cp >= 0x80u && cp <= 0x9fu) || cp == 0x2028u ||
            cp == 0x2029u) {
            continue;
        }
        if (pending_space && started && pos > 0 && out[pos - 1u] != '\n') {
            rc = emitBytes(out, out_size, &pos, " ", 1u);
            if (rc != POKI_OK) return rc;
        }
        pending_space = 0;
        en = encodeUtf8(cp, enc, sizeof(enc));
        if (en == 0) continue;
        rc = emitBytes(out, out_size, &pos, enc, en);
        if (rc != POKI_OK) return rc;
        started = 1;
        newlines = 0;
    }

    /* Trim trailing newlines when multiline mode preserved them. */
    while (pos > 0 && out[pos - 1u] == '\n')
        pos--;
    out[pos] = '\0';
    return POKI_OK;
}
