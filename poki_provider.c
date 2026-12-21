/* poki_provider.c - Built-in provider registry and auth resolution.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * The table below is deliberately boring: every provider's header scheme,
 * environment fallback, and endpoint lives in one place that can be audited
 * without reading future HTTP client code. See poki_provider.h for the table
 * of supported providers and the security rationale.
 */

#include "poki_provider.h"

#include "poki_mem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* =============================================================================
 * Provider table
 * ==========================================================================*/

/* Ordered for CLI display. Ends with a NULL terminator row. */
static const pokiProvider provider_registry[] = {
    {"openai", "OpenAI", NULL, "OPENAI_API_KEY", "https://api.openai.com/v1", 1,
     POKI_PROVIDER_SCHEME_BEARER, "Authorization", "Bearer ", NULL, NULL},
    {"anthropic", "Claude (Anthropic)", "claude", "ANTHROPIC_API_KEY",
     "https://api.anthropic.com/v1", 1, POKI_PROVIDER_SCHEME_HEADER, "x-api-key", "",
     "anthropic-version", "2023-06-01"},
    {"gemini", "Gemini (Google)", NULL, "GEMINI_API_KEY",
     "https://generativelanguage.googleapis.com/v1beta", 1, POKI_PROVIDER_SCHEME_HEADER,
     "x-goog-api-key", "", NULL, NULL},
    {"deepseek", "DeepSeek", NULL, "DEEPSEEK_API_KEY", "https://api.deepseek.com", 1,
     POKI_PROVIDER_SCHEME_BEARER, "Authorization", "Bearer ", NULL, NULL},
    {"xai", "Grok (xAI)", "grok", "XAI_API_KEY", "https://api.x.ai/v1", 1,
     POKI_PROVIDER_SCHEME_BEARER, "Authorization", "Bearer ", NULL, NULL},
    {"local", "Local LLM (OpenAI-compatible)", NULL, "POKI_LOCAL_API_KEY",
     "http://127.0.0.1:11434/v1", 0, POKI_PROVIDER_SCHEME_BEARER, "Authorization", "Bearer ", NULL,
     NULL},
    {NULL, NULL, NULL, NULL, NULL, 0, 0, NULL, NULL, NULL, NULL} /* Terminator. */
};

/* Case-insensitive string equality that treats NULL as never equal. */
static int nameEq(const char *a, const char *b) {
    if (a == NULL || b == NULL) return 0;
    return strcasecmp(a, b) == 0;
}

/* =============================================================================
 * Registry access
 * ==========================================================================*/

size_t pokiProviderCount(void) {
    return sizeof(provider_registry) / sizeof(provider_registry[0]) - 1u;
}

const pokiProvider *pokiProviderAt(size_t index) {
    if (index >= pokiProviderCount()) return NULL;
    return &provider_registry[index];
}

const pokiProvider *pokiProviderFind(const char *name) {
    size_t i = 0;

    if (name == NULL || name[0] == '\0') return NULL;
    for (i = 0; pokiProviderAt(i) != NULL; i++) {
        const pokiProvider *p = pokiProviderAt(i);
        if (nameEq(name, p->id) || nameEq(name, p->alias)) return p;
    }
    return NULL;
}

/* =============================================================================
 * Auth resolution and header formatting
 * ==========================================================================*/

/* Copy `src` into `dst` after validating it as an API key. Returns POKI_OK or
 * POKI_EPARSE. */
static int copyValidatedSecret(char *dst, const char *src) {
    if (!pokiAuthValidateSecret(src)) return POKI_EPARSE;
    snprintf(dst, POKI_AUTH_SECRET_MAX, "%s", src);
    return POKI_OK;
}

int pokiProviderResolveAuth(const pokiAuthStore *store, const pokiProvider *provider,
                            pokiProviderAuth *out) {
    const char *file_secret = NULL;
    const char *env = NULL;
    int rc = POKI_OK;

    if (provider == NULL || out == NULL) return POKI_EINVAL;
    memset(out, 0, sizeof(*out));
    out->scheme = POKI_PROVIDER_SCHEME_NONE;
    out->source = POKI_PROVIDER_SOURCE_NONE;

    if (store != NULL && pokiAuthGet(store, provider->id, &file_secret) == POKI_OK &&
        file_secret != NULL && file_secret[0] != '\0') {
        rc = copyValidatedSecret(out->secret, file_secret);
        if (rc != POKI_OK) {
            pokiProviderAuthClear(out);
            return rc;
        }
        out->source = POKI_PROVIDER_SOURCE_FILE;
    } else {
        env = getenv(provider->env_var);
        if (env != NULL && env[0] != '\0') {
            if (strlen(env) >= POKI_AUTH_SECRET_MAX) {
                pokiProviderAuthClear(out);
                return POKI_EFULL;
            }
            rc = copyValidatedSecret(out->secret, env);
            if (rc != POKI_OK) {
                pokiProviderAuthClear(out);
                return rc;
            }
            out->source = POKI_PROVIDER_SOURCE_ENV;
        }
    }

    if (out->source != POKI_PROVIDER_SOURCE_NONE) {
        out->scheme = provider->scheme;
        out->header = provider->header;
        out->prefix = provider->prefix;
    }
    return POKI_OK;
}

void pokiProviderAuthClear(pokiProviderAuth *auth) {
    if (auth == NULL) return;
    pokiZeroSecure(auth, sizeof(*auth));
}

int pokiProviderBuildAuthHeader(const pokiProviderAuth *auth, char *out, size_t out_size) {
    int n = 0;

    if (auth == NULL || out == NULL || out_size == 0) return POKI_EINVAL;
    out[0] = '\0';
    if (auth->scheme == POKI_PROVIDER_SCHEME_NONE || auth->secret[0] == '\0') return POKI_OK;
    if (auth->header == NULL) return POKI_EINVAL;
    n = snprintf(out, out_size, "%s: %s%s", auth->header, auth->prefix ? auth->prefix : "",
                 auth->secret);
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return POKI_EFULL;
    }
    return POKI_OK;
}

int pokiProviderBuildExtraHeader(const pokiProvider *provider, char *out, size_t out_size) {
    int n = 0;

    if (provider == NULL || out == NULL || out_size == 0) return POKI_EINVAL;
    out[0] = '\0';
    if (provider->extra_header == NULL) return POKI_OK;
    n = snprintf(out, out_size, "%s: %s", provider->extra_header,
                 provider->extra_value ? provider->extra_value : "");
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return POKI_EFULL;
    }
    return POKI_OK;
}

const char *pokiProviderSchemeName(int scheme) {
    if (scheme == POKI_PROVIDER_SCHEME_BEARER) return "bearer";
    if (scheme == POKI_PROVIDER_SCHEME_HEADER) return "header";
    return "none";
}

const char *pokiProviderSourceName(int source) {
    if (source == POKI_PROVIDER_SOURCE_FILE) return "file";
    if (source == POKI_PROVIDER_SOURCE_ENV) return "env";
    return "none";
}
