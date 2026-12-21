/* poki_test_provider.c - Unit tests for provider metadata and auth headers. */
#include "poki_test.h"

#include "poki_auth.h"
#include "poki_mem.h"
#include "poki_provider.h"

#include <stdlib.h>
#include <string.h>

/* Unset every provider env var so tests are isolated from the host. */
static void clearProviderEnv(void) {
    size_t i = 0;

    for (i = 0; i < pokiProviderCount(); i++) {
        const pokiProvider *p = pokiProviderAt(i);
        if (p != NULL && p->env_var != NULL) unsetenv(p->env_var);
    }
}

static int test_registry(void) {
    const pokiProvider *p = NULL;

    ASSERT_EQ(pokiProviderCount(), 6);
    p = pokiProviderFind("openai");
    ASSERT_NOT_NULL(p);
    ASSERT_STR_EQ(p->id, "openai");
    ASSERT_EQ(p->key_required, 1);
    ASSERT_EQ(p->scheme, POKI_PROVIDER_SCHEME_BEARER);
    ASSERT_STR_EQ(pokiProviderFind("CLAUDE")->id, "anthropic");
    ASSERT_STR_EQ(pokiProviderFind("anthropic")->id, "anthropic");
    ASSERT_STR_EQ(pokiProviderFind("gemini")->id, "gemini");
    ASSERT_STR_EQ(pokiProviderFind("deepseek")->id, "deepseek");
    ASSERT_STR_EQ(pokiProviderFind("grok")->id, "xai");
    ASSERT_STR_EQ(pokiProviderFind("xai")->id, "xai");
    p = pokiProviderFind("local");
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(p->key_required, 0);
    ASSERT_NULL(pokiProviderFind("unknown"));
    ASSERT_NULL(pokiProviderFind(""));
    ASSERT_NULL(pokiProviderFind(NULL));
    ASSERT_NULL(pokiProviderAt(pokiProviderCount()));
    ASSERT_STR_EQ(pokiProviderSchemeName(POKI_PROVIDER_SCHEME_BEARER), "bearer");
    ASSERT_STR_EQ(pokiProviderSchemeName(POKI_PROVIDER_SCHEME_HEADER), "header");
    ASSERT_STR_EQ(pokiProviderSchemeName(POKI_PROVIDER_SCHEME_NONE), "none");
    ASSERT_STR_EQ(pokiProviderSourceName(POKI_PROVIDER_SOURCE_FILE), "file");
    ASSERT_STR_EQ(pokiProviderSourceName(POKI_PROVIDER_SOURCE_ENV), "env");
    ASSERT_STR_EQ(pokiProviderSourceName(POKI_PROVIDER_SOURCE_NONE), "none");
    return 0;
}

static int test_resolve_precedence_and_local(void) {
    pokiAuthStore *store = pokiAuthCreate();
    const pokiProvider *openai = pokiProviderFind("openai");
    const pokiProvider *local = pokiProviderFind("local");
    pokiProviderAuth auth;
    char header[700];

    ASSERT_NOT_NULL(store);
    ASSERT_NOT_NULL(openai);
    ASSERT_NOT_NULL(local);
    clearProviderEnv();

    /* No key anywhere. */
    ASSERT_EQ(pokiProviderResolveAuth(store, openai, &auth), POKI_OK);
    ASSERT_EQ(auth.scheme, POKI_PROVIDER_SCHEME_NONE);
    ASSERT_EQ(auth.source, POKI_PROVIDER_SOURCE_NONE);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "");
    pokiProviderAuthClear(&auth);

    /* Environment fallback. */
    ASSERT_TRUE(setenv("OPENAI_API_KEY", "env-key-1234", 1) == 0);
    ASSERT_EQ(pokiProviderResolveAuth(NULL, openai, &auth), POKI_OK);
    ASSERT_EQ(auth.source, POKI_PROVIDER_SOURCE_ENV);
    ASSERT_EQ(auth.scheme, POKI_PROVIDER_SCHEME_BEARER);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "Authorization: Bearer env-key-1234");
    pokiProviderAuthClear(&auth);

    /* Credentials file wins over environment. */
    ASSERT_EQ(pokiAuthSet(store, "openai", "file-key-5678"), POKI_OK);
    ASSERT_EQ(pokiProviderResolveAuth(store, openai, &auth), POKI_OK);
    ASSERT_EQ(auth.source, POKI_PROVIDER_SOURCE_FILE);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "Authorization: Bearer file-key-5678");
    /* Too-small output fails closed and clears the buffer. */
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, 8), POKI_EFULL);
    ASSERT_STR_EQ(header, "");
    pokiProviderAuthClear(&auth);

    /* Local provider works without a key; optional key switches to bearer. */
    ASSERT_EQ(pokiProviderResolveAuth(store, local, &auth), POKI_OK);
    ASSERT_EQ(auth.scheme, POKI_PROVIDER_SCHEME_NONE);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "");
    pokiProviderAuthClear(&auth);
    ASSERT_TRUE(setenv("POKI_LOCAL_API_KEY", "local-token", 1) == 0);
    ASSERT_EQ(pokiProviderResolveAuth(store, local, &auth), POKI_OK);
    ASSERT_EQ(auth.scheme, POKI_PROVIDER_SCHEME_BEARER);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "Authorization: Bearer local-token");
    pokiProviderAuthClear(&auth);

    /* Invalid environment secret is rejected. */
    ASSERT_TRUE(setenv("OPENAI_API_KEY", "bad key", 1) == 0);
    ASSERT_EQ(pokiProviderResolveAuth(NULL, openai, &auth), POKI_EPARSE);
    ASSERT_EQ(auth.source, POKI_PROVIDER_SOURCE_NONE);
    ASSERT_STR_EQ(auth.secret, "");

    clearProviderEnv();
    pokiAuthFree(store);
    return 0;
}

static int test_all_headers(void) {
    pokiAuthStore *store = pokiAuthCreate();
    pokiProviderAuth auth;
    char header[700];
    char extra[200];

    ASSERT_NOT_NULL(store);
    clearProviderEnv();
    ASSERT_EQ(pokiAuthSet(store, "openai", "sk-openai"), POKI_OK);
    ASSERT_EQ(pokiAuthSet(store, "anthropic", "sk-ant"), POKI_OK);
    ASSERT_EQ(pokiAuthSet(store, "gemini", "gem-key"), POKI_OK);
    ASSERT_EQ(pokiAuthSet(store, "deepseek", "sk-deep"), POKI_OK);
    ASSERT_EQ(pokiAuthSet(store, "xai", "xai-key"), POKI_OK);

    ASSERT_EQ(pokiProviderResolveAuth(store, pokiProviderFind("openai"), &auth), POKI_OK);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "Authorization: Bearer sk-openai");
    ASSERT_EQ(pokiProviderBuildExtraHeader(pokiProviderFind("openai"), extra, sizeof(extra)),
              POKI_OK);
    ASSERT_STR_EQ(extra, "");
    pokiProviderAuthClear(&auth);

    ASSERT_EQ(pokiProviderResolveAuth(store, pokiProviderFind("claude"), &auth), POKI_OK);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "x-api-key: sk-ant");
    ASSERT_EQ(pokiProviderBuildExtraHeader(pokiProviderFind("claude"), extra, sizeof(extra)),
              POKI_OK);
    ASSERT_STR_EQ(extra, "anthropic-version: 2023-06-01");
    pokiProviderAuthClear(&auth);

    ASSERT_EQ(pokiProviderResolveAuth(store, pokiProviderFind("gemini"), &auth), POKI_OK);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "x-goog-api-key: gem-key");
    pokiProviderAuthClear(&auth);

    ASSERT_EQ(pokiProviderResolveAuth(store, pokiProviderFind("deepseek"), &auth), POKI_OK);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "Authorization: Bearer sk-deep");
    pokiProviderAuthClear(&auth);

    ASSERT_EQ(pokiProviderResolveAuth(store, pokiProviderFind("grok"), &auth), POKI_OK);
    ASSERT_EQ(pokiProviderBuildAuthHeader(&auth, header, sizeof(header)), POKI_OK);
    ASSERT_STR_EQ(header, "Authorization: Bearer xai-key");
    pokiProviderAuthClear(&auth);

    /* Extra header with tiny buffer and invalid args. */
    ASSERT_EQ(pokiProviderBuildExtraHeader(pokiProviderFind("anthropic"), extra, 4), POKI_EFULL);
    ASSERT_STR_EQ(extra, "");
    ASSERT_EQ(pokiProviderBuildExtraHeader(NULL, extra, sizeof(extra)), POKI_EINVAL);
    ASSERT_EQ(pokiProviderBuildAuthHeader(NULL, header, sizeof(header)), POKI_EINVAL);

    clearProviderEnv();
    pokiAuthFree(store);
    return 0;
}

int main(void) {
    TEST(test_registry);
    TEST(test_resolve_precedence_and_local);
    TEST(test_all_headers);
    TEST_SUMMARY();
}
