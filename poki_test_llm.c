/* poki_test_llm.c - Tests for LLM request construction and JSON reply parsing. */
#include "poki_test.h"
#include "poki_llm.h"

#include <string.h>

static int test_formats_and_urls(void) {
    ASSERT_TRUE(pokiLlmModelValid("gemini-2.5-flash"));
    ASSERT_TRUE(pokiLlmModelValid("llama3.2:latest"));
    ASSERT_TRUE(!pokiLlmModelValid(""));
    ASSERT_TRUE(!pokiLlmModelValid(NULL));
    ASSERT_TRUE(!pokiLlmModelValid("bad/model"));
    ASSERT_TRUE(!pokiLlmModelValid("bad model"));
    ASSERT_EQ(pokiLlmFormatForProvider("openai"), POKI_LLM_FORMAT_OPENAI);
    ASSERT_EQ(pokiLlmFormatForProvider("deepseek"), POKI_LLM_FORMAT_OPENAI);
    ASSERT_EQ(pokiLlmFormatForProvider("xai"), POKI_LLM_FORMAT_OPENAI);
    ASSERT_EQ(pokiLlmFormatForProvider("local"), POKI_LLM_FORMAT_OPENAI);
    ASSERT_EQ(pokiLlmFormatForProvider("anthropic"), POKI_LLM_FORMAT_ANTHROPIC);
    ASSERT_EQ(pokiLlmFormatForProvider("claude"), POKI_LLM_FORMAT_ANTHROPIC);
    ASSERT_EQ(pokiLlmFormatForProvider("gemini"), POKI_LLM_FORMAT_GEMINI);
    ASSERT_EQ(pokiLlmFormatForProvider("bogus"), POKI_EINVAL);
    ASSERT_STR_EQ(pokiLlmFormatName(POKI_LLM_FORMAT_OPENAI), "openai");
    ASSERT_STR_EQ(pokiLlmFormatName(POKI_LLM_FORMAT_ANTHROPIC), "anthropic");
    ASSERT_STR_EQ(pokiLlmFormatName(POKI_LLM_FORMAT_GEMINI), "gemini");
    ASSERT_STR_EQ(pokiLlmFormatName(0), "none");

    ASSERT_TRUE(pokiLlmUrlAllowed("https://api.openai.com/v1"));
    ASSERT_TRUE(pokiLlmUrlAllowed("http://127.0.0.1:11434/v1"));
    ASSERT_TRUE(pokiLlmUrlAllowed("http://localhost:8080/v1"));
    ASSERT_TRUE(pokiLlmUrlAllowed("http://[::1]:8080/v1"));
    ASSERT_TRUE(!pokiLlmUrlAllowed("http://example.com/v1"));
    ASSERT_TRUE(!pokiLlmUrlAllowed("http://127.0.0.1.evil.com/v1"));
    ASSERT_TRUE(!pokiLlmUrlAllowed("https://user:pass@example.com/v1"));
    ASSERT_TRUE(!pokiLlmUrlAllowed("https://example.com/v1?key=secret"));
    ASSERT_TRUE(!pokiLlmUrlAllowed("https://example.com/v1#frag"));
    ASSERT_TRUE(!pokiLlmUrlAllowed("ftp://example.com/v1"));
    ASSERT_TRUE(!pokiLlmUrlAllowed(""));
    ASSERT_TRUE(!pokiLlmUrlAllowed(NULL));
    return 0;
}

static int test_build_requests(void) {
    char out[4096];

    ASSERT_EQ(pokiLlmBuildRequest(POKI_LLM_FORMAT_OPENAI, "gpt-4o-mini", NULL,
                                  "ciao \"mondo\"\\\nnuova riga", 128, out, sizeof(out)),
              POKI_OK);
    ASSERT_TRUE(strstr(out, "\"model\":\"gpt-4o-mini\"") != NULL);
    ASSERT_TRUE(strstr(out, "\"max_tokens\":128") != NULL);
    ASSERT_TRUE(strstr(out, "ciao \\\"mondo\\\"\\\\ nuova riga") != NULL);
    ASSERT_TRUE(strstr(out, "\\n") == NULL); /* newline folded before escaping */
    ASSERT_TRUE(strstr(out, "stream\":false") != NULL);

    ASSERT_EQ(pokiLlmBuildRequest(POKI_LLM_FORMAT_ANTHROPIC, "claude-3-5-sonnet", "Sistema",
                                  "Domanda", 64, out, sizeof(out)),
              POKI_OK);
    ASSERT_TRUE(strstr(out, "\"system\":\"Sistema\"") != NULL);
    ASSERT_TRUE(strstr(out, "\"messages\":[{\"role\":\"user\",\"content\":\"Domanda\"}]") != NULL);

    ASSERT_EQ(pokiLlmBuildRequest(POKI_LLM_FORMAT_GEMINI, "gemini-2.5-flash", NULL, "Domanda", 99,
                                  out, sizeof(out)),
              POKI_OK);
    ASSERT_TRUE(strstr(out, ":generateContent") == NULL);
    ASSERT_TRUE(strstr(out, "\"systemInstruction\":{\"parts\":[{\"text\":") != NULL);
    ASSERT_TRUE(
        strstr(out, "\"contents\":[{\"role\":\"user\",\"parts\":[{\"text\":\"Domanda\"}]}]") !=
        NULL);
    ASSERT_TRUE(strstr(out, "\"maxOutputTokens\":99") != NULL);

    ASSERT_EQ(
        pokiLlmBuildRequest(POKI_LLM_FORMAT_OPENAI, "bad/model", NULL, "x", 10, out, sizeof(out)),
        POKI_EINVAL);
    ASSERT_EQ(pokiLlmBuildRequest(POKI_LLM_FORMAT_OPENAI, "m", NULL, "x", 1, out, sizeof(out)),
              POKI_EINVAL);
    ASSERT_EQ(pokiLlmBuildRequest(POKI_LLM_FORMAT_OPENAI, "m", NULL, "", 10, out, sizeof(out)),
              POKI_EINVAL);
    ASSERT_EQ(pokiLlmBuildRequest(POKI_LLM_FORMAT_OPENAI, "m", NULL, "x", 16, out, 8), POKI_EFULL);
    ASSERT_STR_EQ(out, "");
    ASSERT_EQ(pokiLlmBuildRequest(99, "m", NULL, "x", 10, out, sizeof(out)), POKI_EINVAL);
    return 0;
}

static int test_parse_openai(void) {
    const char *body = "{\"id\":\"1\",\"choices\":[{\"index\":0,\"message\":{\"role\":"
                       "\"assistant\",\"content\":\"Ciao \\\"mondo\\\" \\u00e8 \\ud83d\\ude00\"},"
                       "\"finish_reason\":\"stop\"}],\"usage\":{\"tokens\":3}}";
    char out[256];

    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, body, strlen(body), out, sizeof(out)),
              POKI_OK);
    ASSERT_STR_EQ(out, "Ciao \"mondo\" \xc3\xa8 \xf0\x9f\x98\x80");

    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, body, strlen(body), out, 8), POKI_OK);
    ASSERT_STR_EQ(out, "Ciao \"m");
    return 0;
}

static int test_parse_anthropic_and_gemini(void) {
    const char *abody =
        "{\"content\":[{\"type\":\"text\",\"text\":\"Risposta\\nbreve\"}],\"stop_reason\":\"end\"}";
    const char *gbody = "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":"
                        "\"Ecco \\u00e0\"}]},\"finishReason\":\"STOP\"}]}";
    const char *gthink =
        "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"thought\":true,"
        "\"text\":\"ragionamento interno\"},{\"text\":\"Risposta finale\"}]},\"finishReason\":"
        "\"STOP\"}]}";
    char out[256];

    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_ANTHROPIC, abody, strlen(abody), out, sizeof(out)),
              POKI_OK);
    ASSERT_STR_EQ(out, "Risposta\nbreve");
    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_GEMINI, gbody, strlen(gbody), out, sizeof(out)),
              POKI_OK);
    ASSERT_STR_EQ(out, "Ecco \xc3\xa0");
    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_GEMINI, gthink, strlen(gthink), out, sizeof(out)),
              POKI_OK);
    ASSERT_STR_EQ(out, "Risposta finale");
    return 0;
}

static int test_parse_errors(void) {
    const char *good = "{\"choices\":[{\"message\":{\"content\":\"ok\"}}]}";
    const char *empty = "{\"choices\":[]}";
    const char *bad_surrogate = "{\"choices\":[{\"message\":{\"content\":\"bad\\ud800\"}}]}";
    const char *trailing = "{\"choices\":[{\"message\":{\"content\":\"ok\"}}]} trailing";
    const char *nul = "{\"choices\":[{\"message\":{\"content\":\"a\\u0000b\"}}]}";
    char out[64];

    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, NULL, 0, out, sizeof(out)), POKI_EINVAL);
    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, good, strlen(good), NULL, 0), POKI_EINVAL);
    ASSERT_EQ(pokiLlmParseReply(0, good, strlen(good), out, sizeof(out)), POKI_EINVAL);
    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, "{}", 2, out, sizeof(out)), POKI_EPARSE);
    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, empty, strlen(empty), out, sizeof(out)),
              POKI_EPARSE);
    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, good, strlen(good) - 1, out, sizeof(out)),
              POKI_EPARSE);
    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, bad_surrogate, strlen(bad_surrogate), out,
                                sizeof(out)),
              POKI_EPARSE);
    ASSERT_EQ(
        pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, trailing, strlen(trailing), out, sizeof(out)),
        POKI_EPARSE);
    ASSERT_EQ(pokiLlmParseReply(POKI_LLM_FORMAT_OPENAI, nul, strlen(nul), out, sizeof(out)),
              POKI_OK);
    ASSERT_STR_EQ(out, "ab");
    return 0;
}

int main(void) {
    TEST(test_formats_and_urls);
    TEST(test_build_requests);
    TEST(test_parse_openai);
    TEST(test_parse_anthropic_and_gemini);
    TEST(test_parse_errors);
    TEST_SUMMARY();
}
