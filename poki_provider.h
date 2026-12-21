/* poki_provider.h - Cloud/local LLM provider metadata and auth resolution.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This module is the single source of truth for how poki authenticates to
 * each supported provider. It does not perform network I/O yet; it resolves
 * the credential (file first, then environment), describes the HTTP auth
 * header that an opt-in provider client must send, and keeps default base
 * URLs and local-provider settings in one auditable table.
 *
 * Supported providers:
 *
 *   id         alias      auth scheme                    env fallback
 *   openai     -          Authorization: Bearer <key>    OPENAI_API_KEY
 *   anthropic  claude     x-api-key: <key>               ANTHROPIC_API_KEY
 *                         anthropic-version: 2023-06-01
 *   gemini     -          x-goog-api-key: <key>          GEMINI_API_KEY
 *   deepseek   -          Authorization: Bearer <key>    DEEPSEEK_API_KEY
 *   xai        grok       Authorization: Bearer <key>    XAI_API_KEY
 *   local      -          optional Authorization Bearer  POKI_LOCAL_API_KEY
 *
 * Gemini keys are sent in a header, never in a URL query string, so they do
 * not leak into proxy logs or browser history.
 */
#ifndef POKI_PROVIDER_H
#define POKI_PROVIDER_H

#include "poki_auth.h"
#include "poki_common.h"

#include <stddef.h>

/* =============================================================================
 * Provider descriptors
 * ==========================================================================*/

/* Authentication scheme used by a provider. */
enum pokiProviderScheme {
    POKI_PROVIDER_SCHEME_NONE = 0, /* No key required / no key resolved. */
    POKI_PROVIDER_SCHEME_BEARER = 1,
    POKI_PROVIDER_SCHEME_HEADER = 2 /* Provider-specific API key header. */
};

/* Static description of one provider. All strings are static storage. */
typedef struct pokiProvider {
    const char *id;           /* Canonical id stored in credentials. */
    const char *display_name; /* Human-readable name for CLI output. */
    const char *alias;        /* Alternate accepted name, or NULL. */
    const char *env_var;      /* Environment fallback variable name. */
    const char *base_url;     /* Default API base URL (documentation/future). */
    int key_required;         /* 1 if a missing key is an auth failure. */
    int scheme;               /* enum pokiProviderScheme when a key exists. */
    const char *header;       /* Header name for BEARER/HEADER schemes. */
    const char *prefix;       /* Value prefix ("Bearer " or ""). */
    const char *extra_header; /* Extra static header name, or NULL. */
    const char *extra_value;  /* Extra static header value, or NULL. */
} pokiProvider;

/* Source of a resolved credential. */
enum pokiProviderAuthSource {
    POKI_PROVIDER_SOURCE_NONE = 0, /* No credential found. */
    POKI_PROVIDER_SOURCE_FILE = 1, /* From the 0600 credentials file. */
    POKI_PROVIDER_SOURCE_ENV = 2   /* From the provider environment variable. */
};

/* Resolved authentication material. Contains the secret in a fixed buffer,
 * so callers must wipe it with pokiProviderAuthClear() when done. */
typedef struct pokiProviderAuth {
    int scheme;                        /* enum pokiProviderScheme. */
    int source;                        /* enum pokiProviderAuthSource. */
    const char *header;                /* Borrowed static header name, or NULL. */
    const char *prefix;                /* Borrowed static value prefix, or NULL. */
    char secret[POKI_AUTH_SECRET_MAX]; /* Resolved key, wiped on clear. */
} pokiProviderAuth;

/* Return the number of built-in providers in the registry. */
POKI_API size_t pokiProviderCount(void);

/* Return the provider at `index`, or NULL when out of range. */
POKI_API const pokiProvider *pokiProviderAt(size_t index);

/* Look up a provider by canonical id or alias (case-insensitive).
 * Returns NULL when unknown or when `name` is NULL. */
POKI_API const pokiProvider *pokiProviderFind(const char *name);

/* Resolve credentials for `provider`.
 *
 * The 0600 credentials file wins over the environment variable. A local
 * provider without a key resolves to scheme NONE successfully; callers check
 * `out->scheme` (or `key_required`).
 *
 * Arguments:  store may be NULL (then only environment fallback is used);
 *             provider is from the registry; out receives the result.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EPARSE (invalid env secret), or
 *             POKI_EFULL (oversized env secret).
 * Ownership:  out embeds a copy of the secret; wipe with
 *             pokiProviderAuthClear(). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiProviderResolveAuth(const pokiAuthStore *store,
                                                             const pokiProvider *provider,
                                                             pokiProviderAuth *out);

/* Wipe secret material from `auth` and reset fields. NULL is safe. */
POKI_API void pokiProviderAuthClear(pokiProviderAuth *auth);

/* Format the main auth header line (`Name: value`) into `out`.
 *
 * For scheme NONE, writes an empty string and returns POKI_OK. The output
 * buffer only holds the header for immediate use; callers should wipe it after
 * sending if it may linger in memory.
 *
 * Returns: POKI_OK, POKI_EINVAL, or POKI_EFULL. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiProviderBuildAuthHeader(const pokiProviderAuth *auth,
                                                                 char *out, size_t out_size);

/* Format a provider's static extra header (for example anthropic-version),
 * or an empty string when the provider has none. Returns POKI_OK / EINVAL /
 * EFULL. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiProviderBuildExtraHeader(const pokiProvider *provider,
                                                                  char *out, size_t out_size);

/* Stable lowercase name for an auth scheme ("none", "bearer", "header"). */
POKI_API const char *pokiProviderSchemeName(int scheme);

/* Stable lowercase name for a credential source ("none", "file", "env"). */
POKI_API const char *pokiProviderSourceName(int source);

#endif /* POKI_PROVIDER_H */
