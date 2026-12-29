/* poki_llm.c - Opt-in LLM request building, response parsing, and transport.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Pure JSON construction/parsing lives at the top so it can be unit-tested
 * without a network. The libcurl transport is compiled only when
 * POKI_WITH_CURL=1 and includes curl.h in this single translation unit.
 * Provider credentials come from poki_provider/poki_auth and are sent only in
 * headers; the request body carries sanitized transcript data as JSON strings.
 */

#include "poki_llm.h"

#include "poki_auth.h"
#include "poki_log.h"
#include "poki_mem.h"
#include "poki_provider.h"
#include "poki_text.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(POKI_WITH_CURL) && POKI_WITH_CURL
#include <curl/curl.h>
#endif

/* =============================================================================
 * Small output writer and JSON escaping
 * ==========================================================================*/

/* Append-only bounded writer. Sets overflow=1 once anything does not fit and
 * never writes past `cap`. */
typedef struct outWriter {
    char *buf;    /* Caller-owned destination. */
    size_t cap;   /* Total capacity in bytes, including NUL. */
    size_t len;   /* Bytes written so far. */
    int overflow; /* 1 once a write was truncated. */
} outWriter;

static void writerInit(outWriter *w, char *buf, size_t cap) {
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->overflow = 0;
    if (buf != NULL && cap > 0) buf[0] = '\0';
}

static void writerAppend(outWriter *w, const char *s, size_t n) {
    if (w->overflow || s == NULL) return;
    if (n == 0) return;
    if (w->buf == NULL || w->cap == 0 || n >= w->cap - w->len) {
        w->overflow = 1;
        return;
    }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = '\0';
}

static void writerChar(outWriter *w, char ch) {
    writerAppend(w, &ch, 1u);
}

static void writerRaw(outWriter *w, const char *s) {
    writerAppend(w, s, strlen(s));
}

/* Append a JSON string literal for ASCII/UTF-8 input. */
static void writerJsonString(outWriter *w, const char *s) {
    static const char hex[] = "0123456789abcdef";
    const unsigned char *p = (const unsigned char *)(s != NULL ? s : "");
    char esc[6];

    writerChar(w, '"');
    for (; *p != '\0'; p++) {
        unsigned char ch = *p;
        if (ch == '"') {
            writerRaw(w, "\\\"");
        } else if (ch == '\\') {
            writerRaw(w, "\\\\");
        } else if (ch == '\b') {
            writerRaw(w, "\\b");
        } else if (ch == '\f') {
            writerRaw(w, "\\f");
        } else if (ch == '\n') {
            writerRaw(w, "\\n");
        } else if (ch == '\r') {
            writerRaw(w, "\\r");
        } else if (ch == '\t') {
            writerRaw(w, "\\t");
        } else if (ch < 0x20u || ch == 0x7fu) {
            esc[0] = '\\';
            esc[1] = 'u';
            esc[2] = '0';
            esc[3] = '0';
            esc[4] = hex[(ch >> 4) & 0x0fu];
            esc[5] = hex[ch & 0x0fu];
            writerAppend(w, esc, sizeof(esc));
        } else {
            writerChar(w, (char)ch);
        }
    }
    writerChar(w, '"');
}

/* =============================================================================
 * Validation helpers
 * ==========================================================================*/

int pokiLlmModelValid(const char *model) {
    size_t i = 0;

    if (model == NULL || model[0] == '\0' || strlen(model) >= POKI_LLM_MODEL_MAX) return 0;
    for (i = 0; model[i] != '\0'; i++) {
        unsigned char ch = (unsigned char)model[i];
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                 ch == '.' || ch == '_' || ch == '-' || ch == ':';
        if (!ok) return 0;
    }
    return 1;
}

/* Return 1 if prefix `pre` matches and the host after it is loopback. */
static int loopbackHttp(const char *url) {
    const char *p = url + 7; /* strlen("http://") */
    static const char *const hosts[] = {"127.0.0.1", "localhost", "[::1]", NULL /* Terminator. */};
    size_t i = 0;

    for (i = 0; hosts[i] != NULL; i++) {
        size_t hlen = strlen(hosts[i]);
        if (strncmp(p, hosts[i], hlen) == 0) {
            char next = p[hlen];
            if (next == '\0' || next == '/' || next == ':') return 1;
        }
    }
    return 0;
}

int pokiLlmUrlAllowed(const char *url) {
    size_t len = 0;
    size_t i = 0;

    if (url == NULL) return 0;
    len = strlen(url);
    if (len == 0 || len >= POKI_LLM_BASE_URL_MAX) return 0;
    for (i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)url[i];
        if (ch <= 0x20u || ch == 0x7fu || ch == '?' || ch == '#' || ch == '@') return 0;
    }
    if (strncmp(url, "https://", 8u) == 0) return url[8] != '\0' && url[8] != '/';
    if (strncmp(url, "http://", 7u) == 0) return loopbackHttp(url);
    return 0;
}

int pokiLlmFormatForProvider(const char *provider) {
    const pokiProvider *p = pokiProviderFind(provider);

    if (p == NULL) return POKI_EINVAL;
    if (strcmp(p->id, "anthropic") == 0) return POKI_LLM_FORMAT_ANTHROPIC;
    if (strcmp(p->id, "gemini") == 0) return POKI_LLM_FORMAT_GEMINI;
    return POKI_LLM_FORMAT_OPENAI;
}

const char *pokiLlmFormatName(int format) {
    switch (format) {
        case POKI_LLM_FORMAT_OPENAI:
            return "openai";
        case POKI_LLM_FORMAT_ANTHROPIC:
            return "anthropic";
        case POKI_LLM_FORMAT_GEMINI:
            return "gemini";
        default:
            return "none";
    }
}

/* =============================================================================
 * Request construction
 * ==========================================================================*/

/* Built-in system prompt kept ASCII so the source stays ASCII-only. */
static const char default_system_prompt[] =
    "You are poki, a concise local voice assistant. Reply in the user's language in one short "
    "plain-text answer suitable for display in a small floating card. Do not use markdown.";

int pokiLlmBuildRequest(int format, const char *model, const char *system_prompt,
                        const char *prompt, int max_tokens, char *out, size_t out_size) {
    char clean_prompt[POKI_LLM_PROMPT_MAX];
    char clean_system[POKI_LLM_SYSTEM_MAX];
    char num[16];
    outWriter w;
    int rc = POKI_OK;
    const char *sys = system_prompt;

    if (out == NULL || out_size == 0) return POKI_EINVAL;
    out[0] = '\0';
    if (prompt == NULL || !pokiLlmModelValid(model)) return POKI_EINVAL;
    if (max_tokens < POKI_LLM_MIN_MAX_TOKENS || max_tokens > POKI_LLM_MAX_MAX_TOKENS)
        return POKI_EINVAL;
    if (format != POKI_LLM_FORMAT_OPENAI && format != POKI_LLM_FORMAT_ANTHROPIC &&
        format != POKI_LLM_FORMAT_GEMINI)
        return POKI_EINVAL;

    /* Sanitize untrusted prompt and configurable system prompt to valid
     * single-line UTF-8 before JSON escaping. */
    rc = pokiTextSanitize(prompt, strlen(prompt), clean_prompt, sizeof(clean_prompt), 0);
    if (rc != POKI_OK) return rc == POKI_EFULL ? POKI_EFULL : rc;
    if (clean_prompt[0] == '\0') return POKI_EINVAL;
    if (sys == NULL || sys[0] == '\0') sys = default_system_prompt;
    rc = pokiTextSanitize(sys, strlen(sys), clean_system, sizeof(clean_system), 0);
    if (rc != POKI_OK) return rc == POKI_EFULL ? POKI_EFULL : rc;
    if (clean_system[0] == '\0') sys = default_system_prompt;
    else sys = clean_system;

    writerInit(&w, out, out_size);
    {
        int n = snprintf(num, sizeof(num), "%d", max_tokens);
        if (n < 0 || (size_t)n >= sizeof(num)) return POKI_EINVAL;
    }

    if (format == POKI_LLM_FORMAT_OPENAI) {
        writerRaw(&w, "{\"model\":");
        writerJsonString(&w, model);
        writerRaw(&w, ",\"messages\":[{\"role\":\"system\",\"content\":");
        writerJsonString(&w, sys);
        writerRaw(&w, "},{\"role\":\"user\",\"content\":");
        writerJsonString(&w, clean_prompt);
        writerRaw(&w, "}],\"max_tokens\":");
        writerRaw(&w, num);
        writerRaw(&w, ",\"stream\":false}");
    } else if (format == POKI_LLM_FORMAT_ANTHROPIC) {
        writerRaw(&w, "{\"model\":");
        writerJsonString(&w, model);
        writerRaw(&w, ",\"max_tokens\":");
        writerRaw(&w, num);
        writerRaw(&w, ",\"system\":");
        writerJsonString(&w, sys);
        writerRaw(&w, ",\"messages\":[{\"role\":\"user\",\"content\":");
        writerJsonString(&w, clean_prompt);
        writerRaw(&w, "}]}");
    } else {
        writerRaw(&w, "{\"systemInstruction\":{\"parts\":[{\"text\":");
        writerJsonString(&w, sys);
        writerRaw(&w, "}]},\"contents\":[{\"role\":\"user\",\"parts\":[{\"text\":");
        writerJsonString(&w, clean_prompt);
        writerRaw(&w, "}]}],\"generationConfig\":{\"maxOutputTokens\":");
        writerRaw(&w, num);
        writerRaw(&w, "}}");
    }
    if (w.overflow) {
        out[0] = '\0';
        return POKI_EFULL;
    }
    return POKI_OK;
}

/* =============================================================================
 * Strict bounded JSON scanner for response extraction
 * ==========================================================================*/

#define POKI_LLM_JSON_MAX_DEPTH 32 /* Reject pathological nesting early. */

typedef struct jsonCursor {
    const char *s; /* Input bytes. */
    size_t len;    /* Total input length. */
    size_t pos;    /* Current offset. */
} jsonCursor;

/* Encode one Unicode scalar as UTF-8 and append to `out` if it fits whole. */
static void jsonAppendCp(uint32_t cp, char *out, size_t cap, size_t *len) {
    char tmp[4];
    size_t n = 0;

    if (out == NULL || cap == 0 || cp == 0) return;
    if (cp < 0x80u) {
        tmp[0] = (char)cp;
        n = 1u;
    } else if (cp < 0x800u) {
        tmp[0] = (char)(0xc0u | (cp >> 6));
        tmp[1] = (char)(0x80u | (cp & 0x3fu));
        n = 2u;
    } else if (cp < 0x10000u) {
        tmp[0] = (char)(0xe0u | (cp >> 12));
        tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3fu));
        tmp[2] = (char)(0x80u | (cp & 0x3fu));
        n = 3u;
    } else if (cp <= 0x10ffffu) {
        tmp[0] = (char)(0xf0u | (cp >> 18));
        tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3fu));
        tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3fu));
        tmp[3] = (char)(0x80u | (cp & 0x3fu));
        n = 4u;
    } else {
        return;
    }
    if (*len + n < cap) {
        memcpy(out + *len, tmp, n);
        *len += n;
        out[*len] = '\0';
    }
}

/* Append one already-encoded byte to a JSON string output. */
static void jsonAppendByte(char ch, char *out, size_t cap, size_t *len) {
    if (out == NULL || cap == 0) return;
    if (*len + 1u < cap) {
        out[*len] = ch;
        (*len)++;
        out[*len] = '\0';
    }
}

static void jsonSkipWs(jsonCursor *c) {
    while (c->pos < c->len && (c->s[c->pos] == ' ' || c->s[c->pos] == '\t' ||
                               c->s[c->pos] == '\n' || c->s[c->pos] == '\r'))
        c->pos++;
}

/* Convert one hex digit or return -1. */
static int jsonHex(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Parse four hex digits at c->pos and advance, returning -1 on failure. */
static int jsonHex4(jsonCursor *c, uint32_t *out) {
    uint32_t v = 0;
    size_t i = 0;

    if (c->pos + 4u > c->len) return -1;
    for (i = 0; i < 4u; i++) {
        int h = jsonHex(c->s[c->pos + i]);
        if (h < 0) return -1;
        v = (v << 4) | (uint32_t)h;
    }
    c->pos += 4u;
    *out = v;
    return 0;
}

/* Parse a JSON string at the cursor. When `out` is non-NULL it decodes text
 * into out/cap (always NUL-terminated when cap > 0). Extra closing quote and
 * invalid escapes are errors. */
static int jsonParseString(jsonCursor *c, char *out, size_t cap, size_t *out_len) {
    size_t len = 0;

    jsonSkipWs(c);
    if (out != NULL && cap > 0) out[0] = '\0';
    if (c->pos >= c->len || c->s[c->pos] != '"') return POKI_EPARSE;
    c->pos++;
    while (c->pos < c->len) {
        unsigned char ch = (unsigned char)c->s[c->pos++];
        if (ch == '"') {
            if (out_len != NULL) *out_len = len;
            return POKI_OK;
        }
        if (ch < 0x20u) return POKI_EPARSE;
        if (ch != '\\') {
            jsonAppendByte((char)ch, out, cap, &len);
            continue;
        }
        if (c->pos >= c->len) return POKI_EPARSE;
        {
            char esc = c->s[c->pos++];
            uint32_t cp = 0;
            if (esc == '"' || esc == '\\' || esc == '/') {
                jsonAppendByte(esc, out, cap, &len);
                continue;
            }
            if (esc == 'b') {
                jsonAppendByte('\b', out, cap, &len);
                continue;
            }
            if (esc == 'f') {
                jsonAppendByte('\f', out, cap, &len);
                continue;
            }
            if (esc == 'n') {
                jsonAppendByte('\n', out, cap, &len);
                continue;
            }
            if (esc == 'r') {
                jsonAppendByte('\r', out, cap, &len);
                continue;
            }
            if (esc == 't') {
                jsonAppendByte('\t', out, cap, &len);
                continue;
            }
            if (esc != 'u') return POKI_EPARSE;
            if (jsonHex4(c, &cp) < 0) return POKI_EPARSE;
            if (cp >= 0xd800u && cp <= 0xdbffu) {
                uint32_t low = 0;
                if (c->pos + 2u > c->len || c->s[c->pos] != '\\' || c->s[c->pos + 1] != 'u')
                    return POKI_EPARSE;
                c->pos += 2u;
                if (jsonHex4(c, &low) < 0) return POKI_EPARSE;
                if (low < 0xdc00u || low > 0xdfffu) return POKI_EPARSE;
                cp = 0x10000u + ((cp - 0xd800u) << 10) + (low - 0xdc00u);
            } else if (cp >= 0xdc00u && cp <= 0xdfffu) {
                return POKI_EPARSE;
            }
            jsonAppendCp(cp, out, cap, &len);
        }
    }
    return POKI_EPARSE;
}

/* Validate and skip one JSON string. */
static int jsonSkipString(jsonCursor *c) {
    return jsonParseString(c, NULL, 0, NULL);
}

/* Validate and skip one JSON number. */
static int jsonSkipNumber(jsonCursor *c) {
    if (c->pos < c->len && c->s[c->pos] == '-') c->pos++;
    if (c->pos >= c->len) return POKI_EPARSE;
    if (c->s[c->pos] == '0') {
        c->pos++;
    } else if (c->s[c->pos] >= '1' && c->s[c->pos] <= '9') {
        while (c->pos < c->len && c->s[c->pos] >= '0' && c->s[c->pos] <= '9')
            c->pos++;
    } else {
        return POKI_EPARSE;
    }
    if (c->pos < c->len && c->s[c->pos] == '.') {
        c->pos++;
        if (c->pos >= c->len || c->s[c->pos] < '0' || c->s[c->pos] > '9') return POKI_EPARSE;
        while (c->pos < c->len && c->s[c->pos] >= '0' && c->s[c->pos] <= '9')
            c->pos++;
    }
    if (c->pos < c->len && (c->s[c->pos] == 'e' || c->s[c->pos] == 'E')) {
        c->pos++;
        if (c->pos < c->len && (c->s[c->pos] == '+' || c->s[c->pos] == '-')) c->pos++;
        if (c->pos >= c->len || c->s[c->pos] < '0' || c->s[c->pos] > '9') return POKI_EPARSE;
        while (c->pos < c->len && c->s[c->pos] >= '0' && c->s[c->pos] <= '9')
            c->pos++;
    }
    return POKI_OK;
}

static int jsonSkipValue(jsonCursor *c, int depth);

/* Validate and skip one JSON array or object body after the opening byte. */
static int jsonSkipContainer(jsonCursor *c, int depth, int is_object) {
    char close = is_object ? '}' : ']';

    jsonSkipWs(c);
    if (c->pos >= c->len) return POKI_EPARSE;
    if (c->s[c->pos] == close) {
        c->pos++;
        return POKI_OK;
    }
    for (;;) {
        jsonSkipWs(c);
        if (is_object) {
            int rc = jsonSkipString(c);
            if (rc != POKI_OK) return rc;
            jsonSkipWs(c);
            if (c->pos >= c->len || c->s[c->pos] != ':') return POKI_EPARSE;
            c->pos++;
        }
        {
            int rc = jsonSkipValue(c, depth + 1);
            if (rc != POKI_OK) return rc;
        }
        jsonSkipWs(c);
        if (c->pos >= c->len) return POKI_EPARSE;
        if (c->s[c->pos] == ',') {
            c->pos++;
            continue;
        }
        if (c->s[c->pos] == close) {
            c->pos++;
            return POKI_OK;
        }
        return POKI_EPARSE;
    }
}

/* Validate and skip one complete JSON value, bounded by nesting depth. */
static int jsonSkipValue(jsonCursor *c, int depth) {
    char ch = 0;

    if (depth > POKI_LLM_JSON_MAX_DEPTH) return POKI_EPARSE;
    jsonSkipWs(c);
    if (c->pos >= c->len) return POKI_EPARSE;
    ch = c->s[c->pos];
    if (ch == '"') return jsonSkipString(c);
    if (ch == '{') {
        c->pos++;
        return jsonSkipContainer(c, depth, 1);
    }
    if (ch == '[') {
        c->pos++;
        return jsonSkipContainer(c, depth, 0);
    }
    if (ch == 't') {
        if (c->pos + 4u > c->len || memcmp(c->s + c->pos, "true", 4u) != 0) return POKI_EPARSE;
        c->pos += 4u;
        return POKI_OK;
    }
    if (ch == 'f') {
        if (c->pos + 5u > c->len || memcmp(c->s + c->pos, "false", 5u) != 0) return POKI_EPARSE;
        c->pos += 5u;
        return POKI_OK;
    }
    if (ch == 'n') {
        if (c->pos + 4u > c->len || memcmp(c->s + c->pos, "null", 4u) != 0) return POKI_EPARSE;
        c->pos += 4u;
        return POKI_OK;
    }
    return jsonSkipNumber(c);
}

/* Path step for extracting a nested string from the validated document. */
typedef struct jsonStep {
    int is_index;    /* 1: array index, 0: object key. */
    const char *key; /* Key when !is_index. */
    size_t index;    /* Index when is_index. */
} jsonStep;

/* Walk the selected path from a validated cursor and copy the target string. */
static int jsonWalk(jsonCursor *c, const jsonStep *path, size_t steps, size_t step, char *out,
                    size_t out_size, size_t *out_len) {
    jsonSkipWs(c);
    if (step == steps) {
        if (c->pos >= c->len || c->s[c->pos] != '"') return POKI_ENOTFOUND;
        return jsonParseString(c, out, out_size, out_len);
    }
    if (c->pos >= c->len) return POKI_EPARSE;
    if (path[step].is_index) {
        size_t i = 0;
        if (c->s[c->pos] != '[') return POKI_ENOTFOUND;
        c->pos++;
        for (i = 0;; i++) {
            jsonSkipWs(c);
            if (c->pos >= c->len) return POKI_EPARSE;
            if (c->s[c->pos] == ']') return POKI_ENOTFOUND;
            if (i == path[step].index)
                return jsonWalk(c, path, steps, step + 1u, out, out_size, out_len);
            {
                int rc = jsonSkipValue(c, 0);
                if (rc != POKI_OK) return rc;
            }
            jsonSkipWs(c);
            if (c->pos >= c->len) return POKI_EPARSE;
            if (c->s[c->pos] == ',') {
                c->pos++;
                continue;
            }
            if (c->s[c->pos] == ']') return POKI_ENOTFOUND;
            return POKI_EPARSE;
        }
    }
    if (c->s[c->pos] != '{') return POKI_ENOTFOUND;
    c->pos++;
    jsonSkipWs(c);
    if (c->pos < c->len && c->s[c->pos] == '}') return POKI_ENOTFOUND;
    for (;;) {
        char key[64];
        size_t key_len = 0;
        int rc = 0;
        jsonSkipWs(c);
        rc = jsonParseString(c, key, sizeof(key), &key_len);
        if (rc != POKI_OK) return rc;
        jsonSkipWs(c);
        if (c->pos >= c->len || c->s[c->pos] != ':') return POKI_EPARSE;
        c->pos++;
        jsonSkipWs(c);
        if (strcmp(key, path[step].key) == 0)
            return jsonWalk(c, path, steps, step + 1u, out, out_size, out_len);
        rc = jsonSkipValue(c, 0);
        if (rc != POKI_OK) return rc;
        jsonSkipWs(c);
        if (c->pos >= c->len) return POKI_EPARSE;
        if (c->s[c->pos] == ',') {
            c->pos++;
            continue;
        }
        if (c->s[c->pos] == '}') return POKI_ENOTFOUND;
        return POKI_EPARSE;
    }
}

/* Parse one Gemini `content.parts[]` object. Sets `*is_thought` if
 * `"thought": true` is present, and decodes `"text"` into `out` when found.
 * Expects `c` to be positioned just after the opening '{'. */
static int jsonReadGeminiPart(jsonCursor *c, int *is_thought, int *has_text, char *out,
                              size_t out_size, size_t *out_len) {
    *is_thought = 0;
    *has_text = 0;
    if (out != NULL && out_size > 0) out[0] = '\0';
    if (out_len != NULL) *out_len = 0;

    jsonSkipWs(c);
    if (c->pos < c->len && c->s[c->pos] == '}') {
        c->pos++;
        return POKI_OK;
    }
    for (;;) {
        char key[64];
        size_t key_len = 0;
        int rc = 0;
        jsonSkipWs(c);
        rc = jsonParseString(c, key, sizeof(key), &key_len);
        if (rc != POKI_OK) return rc;
        jsonSkipWs(c);
        if (c->pos >= c->len || c->s[c->pos] != ':') return POKI_EPARSE;
        c->pos++;
        jsonSkipWs(c);
        if (strcmp(key, "thought") == 0) {
            if (c->pos + 4u <= c->len && memcmp(c->s + c->pos, "true", 4u) == 0) {
                *is_thought = 1;
                c->pos += 4u;
            } else {
                rc = jsonSkipValue(c, 0);
                if (rc != POKI_OK) return rc;
            }
        } else if (strcmp(key, "text") == 0 && c->pos < c->len && c->s[c->pos] == '"') {
            rc = jsonParseString(c, out, out_size, out_len);
            if (rc != POKI_OK) return rc;
            *has_text = 1;
        } else {
            rc = jsonSkipValue(c, 0);
            if (rc != POKI_OK) return rc;
        }
        jsonSkipWs(c);
        if (c->pos >= c->len) return POKI_EPARSE;
        if (c->s[c->pos] == ',') {
            c->pos++;
            continue;
        }
        if (c->s[c->pos] == '}') {
            c->pos++;
            return POKI_OK;
        }
        return POKI_EPARSE;
    }
}

/* Locate `candidates[0].content.parts[]` in a validated Gemini reply and
 * return the text of the first non-thought part. */
static int jsonFindGeminiReply(jsonCursor *c, char *out, size_t out_size, size_t *out_len) {
    static const jsonStep parts_path[] = {
        {0, "candidates", 0}, {1, NULL, 0}, {0, "content", 0}, {0, "parts", 0}};
    size_t i = 0;

    for (i = 0; i < sizeof(parts_path) / sizeof(parts_path[0]); i++) {
        jsonSkipWs(c);
        if (c->pos >= c->len) return POKI_ENOTFOUND;
        if (parts_path[i].is_index) {
            size_t idx = 0;
            if (c->s[c->pos] != '[') return POKI_ENOTFOUND;
            c->pos++;
            for (idx = 0;; idx++) {
                jsonSkipWs(c);
                if (c->pos >= c->len) return POKI_EPARSE;
                if (c->s[c->pos] == ']') return POKI_ENOTFOUND;
                if (idx == parts_path[i].index) break;
                {
                    int rc = jsonSkipValue(c, 0);
                    if (rc != POKI_OK) return rc;
                }
                jsonSkipWs(c);
                if (c->pos >= c->len) return POKI_EPARSE;
                if (c->s[c->pos] == ',') {
                    c->pos++;
                    continue;
                }
                if (c->s[c->pos] == ']') return POKI_ENOTFOUND;
                return POKI_EPARSE;
            }
        } else {
            if (c->s[c->pos] != '{') return POKI_ENOTFOUND;
            c->pos++;
            jsonSkipWs(c);
            if (c->pos < c->len && c->s[c->pos] == '}') return POKI_ENOTFOUND;
            for (;;) {
                char key[64];
                size_t key_len = 0;
                int rc = 0;
                jsonSkipWs(c);
                rc = jsonParseString(c, key, sizeof(key), &key_len);
                if (rc != POKI_OK) return rc;
                jsonSkipWs(c);
                if (c->pos >= c->len || c->s[c->pos] != ':') return POKI_EPARSE;
                c->pos++;
                jsonSkipWs(c);
                if (strcmp(key, parts_path[i].key) == 0) break;
                rc = jsonSkipValue(c, 0);
                if (rc != POKI_OK) return rc;
                jsonSkipWs(c);
                if (c->pos >= c->len) return POKI_EPARSE;
                if (c->s[c->pos] == ',') {
                    c->pos++;
                    continue;
                }
                if (c->s[c->pos] == '}') return POKI_ENOTFOUND;
                return POKI_EPARSE;
            }
        }
    }

    jsonSkipWs(c);
    if (c->pos >= c->len || c->s[c->pos] != '[') return POKI_ENOTFOUND;
    c->pos++;
    for (;;) {
        int is_thought = 0;
        int has_text = 0;
        size_t part_len = 0;
        int rc = 0;

        jsonSkipWs(c);
        if (c->pos >= c->len) return POKI_EPARSE;
        if (c->s[c->pos] == ']') return POKI_ENOTFOUND;
        if (c->s[c->pos] == '{') {
            c->pos++;
            rc = jsonReadGeminiPart(c, &is_thought, &has_text, out, out_size, &part_len);
            if (rc != POKI_OK) return rc;
            if (!is_thought && has_text && part_len > 0) {
                if (out_len != NULL) *out_len = part_len;
                return POKI_OK;
            }
            if (out != NULL && out_size > 0) out[0] = '\0';
        } else {
            rc = jsonSkipValue(c, 0);
            if (rc != POKI_OK) return rc;
        }
        jsonSkipWs(c);
        if (c->pos >= c->len) return POKI_EPARSE;
        if (c->s[c->pos] == ',') {
            c->pos++;
            continue;
        }
        if (c->s[c->pos] == ']') return POKI_ENOTFOUND;
        return POKI_EPARSE;
    }
}

int pokiLlmParseReply(int format, const char *body, size_t body_len, char *out, size_t out_size) {
    static const jsonStep openai_path[] = {
        {0, "choices", 0}, {1, NULL, 0}, {0, "message", 0}, {0, "content", 0}};
    static const jsonStep anthropic_path[] = {{0, "content", 0}, {1, NULL, 0}, {0, "text", 0}};
    const jsonStep *path = NULL;
    size_t steps = 0;
    size_t out_len = 0;
    jsonCursor validate;
    jsonCursor walk;
    int rc = POKI_OK;

    if (out == NULL || out_size == 0) return POKI_EINVAL;
    out[0] = '\0';
    if (body == NULL || body_len == 0) return POKI_EINVAL;

    validate.s = body;
    validate.len = body_len;
    validate.pos = 0;
    rc = jsonSkipValue(&validate, 0);
    if (rc != POKI_OK) return POKI_EPARSE;
    jsonSkipWs(&validate);
    if (validate.pos != validate.len) return POKI_EPARSE;

    walk.s = body;
    walk.len = body_len;
    walk.pos = 0;
    if (format == POKI_LLM_FORMAT_OPENAI) {
        path = openai_path;
        steps = sizeof(openai_path) / sizeof(openai_path[0]);
        rc = jsonWalk(&walk, path, steps, 0, out, out_size, &out_len);
    } else if (format == POKI_LLM_FORMAT_ANTHROPIC) {
        path = anthropic_path;
        steps = sizeof(anthropic_path) / sizeof(anthropic_path[0]);
        rc = jsonWalk(&walk, path, steps, 0, out, out_size, &out_len);
    } else if (format == POKI_LLM_FORMAT_GEMINI) {
        rc = jsonFindGeminiReply(&walk, out, out_size, &out_len);
    } else {
        return POKI_EINVAL;
    }

    if (rc == POKI_ENOTFOUND) {
        out[0] = '\0';
        return POKI_EPARSE;
    }
    if (rc != POKI_OK) {
        out[0] = '\0';
        return rc;
    }
    if (out_len == 0) {
        out[0] = '\0';
        return POKI_EPARSE;
    }
    return POKI_OK;
}

/* =============================================================================
 * HTTP transport
 * ==========================================================================*/

#if defined(POKI_WITH_CURL) && POKI_WITH_CURL

#define POKI_LLM_REQUEST_BODY_MAX 32768u  /* Escaped request cap, heap allocated. */
#define POKI_LLM_RESPONSE_BODY_MAX 65536u /* Raw provider JSON cap, heap allocated. */
#define POKI_LLM_CONNECT_TIMEOUT_MS 5000L /* Bound connect phase. */
#define POKI_LLM_HEADER_MAX 768u          /* Auth header line buffer. */

int pokiLlmAvailable(void) {
    return 1;
}

/* Progress callback: abort the transfer when the owner sets *cancel. */
static int onCurlProgress(void *clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal,
                          curl_off_t ulnow) {
    const _Atomic int *cancel = (const _Atomic int *)clientp;
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    if (cancel == NULL) return 0;
    return atomic_load_explicit(cancel, memory_order_relaxed) != 0 ? 1 : 0;
}

/* Write callback: append response bytes up to cap - 1 or abort transfer. */
static size_t onCurlWrite(char *ptr, size_t size, size_t nmemb, void *userdata) {
    struct curlBuffer {
        char *data;
        size_t len;
        size_t cap;
    } *buf = (struct curlBuffer *)userdata;
    size_t total = 0;

    if (buf == NULL || buf->data == NULL) return 0;
    if (nmemb != 0 && size > (size_t)-1 / nmemb) return 0;
    total = size * nmemb;
    if (total == 0) return 0;
    if (total >= buf->cap - buf->len) return 0; /* Signals CURLE_WRITE_ERROR. */
    memcpy(buf->data + buf->len, ptr, total);
    buf->len += total;
    buf->data[buf->len] = '\0';
    return total;
}

/* Build the endpoint URL from base, format, and model. */
static int buildEndpoint(int format, const char *base, const char *model, char *out,
                         size_t out_size) {
    size_t blen = strlen(base);
    int n = 0;

    while (blen > 0 && base[blen - 1u] == '/')
        blen--;
    if (format == POKI_LLM_FORMAT_GEMINI) {
        if (blen >= out_size) return POKI_EFULL;
        memcpy(out, base, blen);
        n = snprintf(out + blen, out_size - blen, "/models/%s:generateContent", model);
    } else if (format == POKI_LLM_FORMAT_ANTHROPIC) {
        n = snprintf(out, out_size, "%.*s/messages", (int)blen, base);
    } else {
        n = snprintf(out, out_size, "%.*s/chat/completions", (int)blen, base);
    }
    if (n < 0 || (size_t)n >= out_size - (format == POKI_LLM_FORMAT_GEMINI ? blen : 0u))
        return POKI_EFULL;
    return POKI_OK;
}

/* Append one header line to a curl_slist if non-empty. */
static int addHeader(struct curl_slist **list, const char *line) {
    struct curl_slist *next = NULL;

    if (line == NULL || line[0] == '\0') return POKI_OK;
    next = curl_slist_append(*list, line);
    if (next == NULL) return POKI_ENOMEM;
    *list = next;
    return POKI_OK;
}

int pokiLlmComplete(const pokiLlmRequest *req, char *reply, size_t reply_size) {
    const pokiProvider *provider = NULL;
    pokiAuthStore *store = NULL;
    pokiProviderAuth auth;
    char creds_path[512];
    char auth_hdr[POKI_LLM_HEADER_MAX];
    char extra_hdr[256];
    char url[1024];
    char *req_body = NULL;
    char *resp_body = NULL;
    char raw_reply[POKI_LLM_REPLY_MAX];
    char clean_reply[POKI_LLM_REPLY_MAX];
    struct curl_slist *headers = NULL;
    struct {
        char *data;
        size_t len;
        size_t cap;
    } buf;
    CURL *curl = NULL;
    CURLcode crc = CURLE_OK;
    long http_status = 0;
    int format = 0;
    int rc = POKI_OK;
    int curl_global = 0;
    const char *base = NULL;

    if (reply != NULL && reply_size > 0) reply[0] = '\0';
    if (req == NULL || reply == NULL || reply_size == 0 || req->provider == NULL ||
        req->model == NULL || req->prompt == NULL)
        return POKI_EINVAL;
    if (req->max_tokens < POKI_LLM_MIN_MAX_TOKENS || req->max_tokens > POKI_LLM_MAX_MAX_TOKENS ||
        req->timeout_ms < POKI_LLM_MIN_TIMEOUT_MS || req->timeout_ms > POKI_LLM_MAX_TIMEOUT_MS)
        return POKI_EINVAL;

    provider = pokiProviderFind(req->provider);
    if (provider == NULL) return POKI_EINVAL;
    format = pokiLlmFormatForProvider(provider->id);
    if (format <= 0) return POKI_EINVAL;
    base = (req->base_url != NULL && req->base_url[0] != '\0') ? req->base_url : provider->base_url;
    if (!pokiLlmUrlAllowed(base)) return POKI_EINVAL;
    if (buildEndpoint(format, base, req->model, url, sizeof(url)) != POKI_OK) return POKI_EINVAL;

    memset(&auth, 0, sizeof(auth));
    auth_hdr[0] = '\0';
    extra_hdr[0] = '\0';
    creds_path[0] = '\0';

    store = pokiAuthCreate();
    if (store == NULL) {
        rc = POKI_ENOMEM;
        goto cleanup;
    }
    if (pokiAuthDefaultPath(creds_path, sizeof(creds_path)) == NULL) {
        rc = POKI_EINVAL;
        goto cleanup;
    }
    rc = pokiAuthLoad(store, creds_path);
    if (rc == POKI_ENOTFOUND) rc = POKI_OK;
    if (rc != POKI_OK) {
        pokiLogWarn("llm", "cannot load credentials: %s", pokiStrError(rc));
        goto cleanup;
    }
    rc = pokiProviderResolveAuth(store, provider, &auth);
    if (rc != POKI_OK) goto cleanup;
    if (provider->key_required && auth.scheme == POKI_PROVIDER_SCHEME_NONE) {
        rc = POKI_EPERM;
        goto cleanup;
    }
    rc = pokiProviderBuildAuthHeader(&auth, auth_hdr, sizeof(auth_hdr));
    if (rc != POKI_OK) goto cleanup;
    rc = pokiProviderBuildExtraHeader(provider, extra_hdr, sizeof(extra_hdr));
    if (rc != POKI_OK) goto cleanup;

    req_body = (char *)pokiMalloc(POKI_LLM_REQUEST_BODY_MAX);
    if (req_body == NULL) {
        rc = POKI_ENOMEM;
        goto cleanup;
    }
    rc = pokiLlmBuildRequest(format, req->model, req->system_prompt, req->prompt, req->max_tokens,
                             req_body, POKI_LLM_REQUEST_BODY_MAX);
    if (rc != POKI_OK) goto cleanup;

    resp_body = (char *)pokiMalloc(POKI_LLM_RESPONSE_BODY_MAX);
    if (resp_body == NULL) {
        rc = POKI_ENOMEM;
        goto cleanup;
    }
    resp_body[0] = '\0';
    buf.data = resp_body;
    buf.len = 0;
    buf.cap = POKI_LLM_RESPONSE_BODY_MAX;

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        rc = POKI_EIO;
        goto cleanup;
    }
    curl_global = 1;
    curl = curl_easy_init();
    if (curl == NULL) {
        rc = POKI_EIO;
        goto cleanup;
    }

    rc = addHeader(&headers, "Content-Type: application/json");
    if (rc == POKI_OK) rc = addHeader(&headers, "Accept: application/json");
    if (rc == POKI_OK) rc = addHeader(&headers, auth_hdr);
    if (rc == POKI_OK) rc = addHeader(&headers, extra_hdr);
    if (rc != POKI_OK) goto cleanup;

    /* Configure a bounded single-shot POST. Redirects are disabled so auth
     * headers cannot be forwarded to another host; TLS verification stays on. */
    if (curl_easy_setopt(curl, CURLOPT_URL, url) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_POST, 1L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req_body) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(req_body)) !=
            CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, onCurlWrite) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, POKI_LLM_CONNECT_TIMEOUT_MS) !=
            CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)req->timeout_ms) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "poki/" POKI_VERSION_STRING) != CURLE_OK) {
        rc = POKI_EIO;
        goto cleanup;
    }
    if (req->cancel != NULL) {
        if (curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L) != CURLE_OK ||
            curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, onCurlProgress) != CURLE_OK ||
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void *)req->cancel) != CURLE_OK) {
            rc = POKI_EIO;
            goto cleanup;
        }
    }
#if LIBCURL_VERSION_NUM >= 0x075500
    if (curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https") != CURLE_OK) {
        rc = POKI_EIO;
        goto cleanup;
    }
#else
    if (curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS)) !=
        CURLE_OK) {
        rc = POKI_EIO;
        goto cleanup;
    }
#endif

    crc = curl_easy_perform(curl);
    if (crc != CURLE_OK) {
        if (crc == CURLE_ABORTED_BY_CALLBACK) {
            rc = POKI_ETIMEOUT;
            goto cleanup;
        }
        pokiLogWarn("llm", "request to provider '%s' failed: %s", provider->id,
                    curl_easy_strerror(crc));
        rc = (crc == CURLE_OPERATION_TIMEDOUT) ? POKI_ETIMEOUT : POKI_EIO;
        goto cleanup;
    }
    if (curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status) != CURLE_OK) {
        rc = POKI_EIO;
        goto cleanup;
    }
    if (http_status != 200) {
        pokiLogWarn("llm", "provider '%s' returned HTTP %ld", provider->id, http_status);
        rc = POKI_EIO;
        goto cleanup;
    }

    rc = pokiLlmParseReply(format, resp_body, buf.len, raw_reply, sizeof(raw_reply));
    if (rc != POKI_OK) {
        pokiLogWarn("llm", "provider '%s' response was not valid JSON reply", provider->id);
        goto cleanup;
    }
    rc = pokiTextSanitize(raw_reply, strlen(raw_reply), clean_reply, sizeof(clean_reply), 0);
    if (rc != POKI_OK) goto cleanup;
    if (clean_reply[0] == '\0') {
        rc = POKI_EPARSE;
        goto cleanup;
    }
    snprintf(reply, reply_size, "%s", clean_reply);
    rc = POKI_OK;

cleanup:
    if (headers != NULL) curl_slist_free_all(headers);
    if (curl != NULL) curl_easy_cleanup(curl);
    if (curl_global) curl_global_cleanup();
    pokiZeroSecure(auth_hdr, sizeof(auth_hdr));
    pokiZeroSecure(extra_hdr, sizeof(extra_hdr));
    pokiProviderAuthClear(&auth);
    if (req_body != NULL) {
        pokiZeroSecure(req_body, POKI_LLM_REQUEST_BODY_MAX);
        pokiFree(req_body);
        req_body = NULL;
    }
    if (resp_body != NULL) {
        pokiZeroSecure(resp_body, POKI_LLM_RESPONSE_BODY_MAX);
        pokiFree(resp_body);
        resp_body = NULL;
    }
    pokiZeroSecure(raw_reply, sizeof(raw_reply));
    pokiZeroSecure(clean_reply, sizeof(clean_reply));
    if (store != NULL) pokiAuthFree(store);
    if (rc != POKI_OK && reply != NULL && reply_size > 0) reply[0] = '\0';
    return rc;
}

#else /* !POKI_WITH_CURL */

int pokiLlmAvailable(void) {
    return 0;
}

int pokiLlmComplete(const pokiLlmRequest *req, char *reply, size_t reply_size) {
    if (reply != NULL && reply_size > 0) reply[0] = '\0';
    if (req == NULL || reply == NULL || reply_size == 0) return POKI_EINVAL;
    return POKI_EPERM;
}

#endif /* POKI_WITH_CURL */
