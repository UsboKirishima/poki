/* poki_llm.h - Opt-in LLM request building, response parsing, and transport.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Voice transcripts are untrusted data. The LLM client never places them in
 * URLs or headers: it JSON-escapes them into the request body, sends provider
 * credentials only in provider-specific headers (never query strings), refuses
 * redirects, caps response size, and returns a sanitized reply buffer for the
 * GUI.
 *
 * Layout:
 *
 *   prompt (sanitized) --> pokiLlmBuildRequest() --> JSON body
 *                                                        |
 *                              libcurl POST (WITH_CURL=1) v
 *                                              provider endpoint
 *                                                        |
 *   GUI reply <-- sanitize <-- pokiLlmParseReply() <-- JSON body
 *
 * With no compiled transport the build/parse functions still work for tests and
 * pokiLlmComplete() returns POKI_ENOTFOUND.
 */
#ifndef POKI_LLM_H
#define POKI_LLM_H

#include "poki_common.h"

#include <stdatomic.h>
#include <stddef.h>

/* =============================================================================
 * Limits and formats
 * ==========================================================================*/

#define POKI_LLM_REPLY_MAX 2048u   /* Reply bytes including NUL. */
#define POKI_LLM_MODEL_MAX 128u    /* Model id bytes including NUL. */
#define POKI_LLM_PROMPT_MAX 2048u  /* Sanitized user prompt bytes including NUL. */
#define POKI_LLM_SYSTEM_MAX 1024u  /* System prompt bytes including NUL. */
#define POKI_LLM_BASE_URL_MAX 512u /* Base URL bytes including NUL. */
#define POKI_LLM_DEFAULT_MAX_TOKENS 512
#define POKI_LLM_MIN_MAX_TOKENS 16
#define POKI_LLM_MAX_MAX_TOKENS 4096
#define POKI_LLM_DEFAULT_TIMEOUT_MS 15000
#define POKI_LLM_MIN_TIMEOUT_MS 1000
#define POKI_LLM_MAX_TIMEOUT_MS 60000

/* Supported wire formats. Values are stable for tests/logging. */
enum pokiLlmFormat {
    POKI_LLM_FORMAT_NONE = 0,
    POKI_LLM_FORMAT_OPENAI = 1,    /* /chat/completions */
    POKI_LLM_FORMAT_ANTHROPIC = 2, /* /messages */
    POKI_LLM_FORMAT_GEMINI = 3     /* /models/<id>:generateContent */
};

/* One completion request assembled from daemon config and a transcript. */
typedef struct pokiLlmRequest {
    const char *provider;      /* Provider id/alias, e.g. "gemini" or "local". */
    const char *model;         /* Model id (letters, digits, . _ - :). */
    const char *base_url;      /* Optional endpoint override; NULL = provider default. */
    const char *system_prompt; /* Optional system prompt; NULL/empty = built-in. */
    const char *prompt;        /* Untrusted user transcript; escaped as JSON data. */
    int max_tokens;            /* 16..4096 output tokens. */
    int timeout_ms;            /* 1000..60000 total request timeout. */
    const _Atomic int *cancel; /* Optional flag; non-zero aborts the transfer. */
} pokiLlmRequest;

/* =============================================================================
 * Pure request/response helpers
 * ==========================================================================*/

/* Return 1 when `model` is a non-empty id matching [A-Za-z0-9._:-]{1,127},
 * 0 otherwise. Model ids are placed into JSON and URL paths, never shell
 * arguments, but the closed character set keeps both contexts unambiguous. */
POKI_API int pokiLlmModelValid(const char *model);

/* Return the wire format for a provider id/alias, or POKI_EINVAL if unknown. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiLlmFormatForProvider(const char *provider);

/* Return stable lowercase format name ("openai", "anthropic", "gemini",
 * "none"). Never NULL. */
POKI_API const char *pokiLlmFormatName(int format);

/* Return 1 when a base URL is safe to send credentials to: HTTPS anywhere, or
 * plain HTTP only to loopback hosts (127.0.0.1, localhost, [::1]). URLs with
 * userinfo, query strings, fragments, or control/space bytes are rejected. */
POKI_API int pokiLlmUrlAllowed(const char *url);

/* Build the provider JSON request body into `out`.
 *
 * Arguments:  format is a POKI_LLM_FORMAT_* value; model must match
 *             [A-Za-z0-9._:-]{1,127}; system_prompt may be NULL/empty for the
 *             built-in prompt; prompt is the user text (untrusted); max_tokens
 *             is 16..4096; out has out_size bytes.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EFULL when the escaped body does
 *             not fit (out is left empty).
 * Ownership:  out is caller-owned and NUL-terminated on success. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiLlmBuildRequest(int format, const char *model,
                                                         const char *system_prompt,
                                                         const char *prompt, int max_tokens,
                                                         char *out, size_t out_size);

/* Extract the assistant's text from a provider JSON response.
 *
 * Validates the whole JSON document (bounded nesting) with a small strict
 * parser, decodes JSON string escapes (including surrogate pairs and \uXXXX)
 * into UTF-8, and truncates at a code-point boundary if the text is longer
 * than out_size - 1. The result is not yet display-sanitized; callers pass it
 * through pokiTextSanitize().
 *
 * Arguments:  format selects the response path; body/body_len are raw bytes;
 *             out has out_size bytes (>= 1).
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EPARSE for malformed/missing text.
 * Ownership:  out is caller-owned and NUL-terminated on success. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiLlmParseReply(int format, const char *body,
                                                       size_t body_len, char *out, size_t out_size);

/* =============================================================================
 * Optional HTTP transport (built with WITH_CURL=1)
 * ==========================================================================*/

/* Return 1 when libcurl transport was compiled in, 0 otherwise. */
POKI_API int pokiLlmAvailable(void);

/* Resolve provider credentials and send one completion request.
 *
 * Sends a single POST with no redirect following, TLS verification enabled,
 * a bounded response buffer, and a total timeout. Credentials come from the
 * default 0600 store (falling back to the provider environment variable) and
 * are wiped before returning. The reply is parsed and then sanitized into
 * `reply` with pokiTextSanitize().
 *
 * Arguments:  req is a fully validated request; reply has reply_size bytes
 *             (>= 1) and is set to an empty string on failure.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPERM (missing credential or build
 *             without CURL), POKI_ETIMEOUT, POKI_EPARSE, POKI_EFULL,
 *             POKI_ENOMEM, or POKI_EIO.
 * Ownership:  reply is caller-owned. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiLlmComplete(const pokiLlmRequest *req, char *reply,
                                                     size_t reply_size);

#endif /* POKI_LLM_H */
