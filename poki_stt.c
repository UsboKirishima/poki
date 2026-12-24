/* poki_stt.c - Speech-to-text engine registry and public wrapper.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Delegates every public call to the selected engine vtable. The registry is
 * static and terminated by NULL so adding an engine changes exactly one row
 * and the engine's own source file. When the optional Whisper engine is
 * compiled in it sits first, so engine "auto" prefers real open-vocabulary
 * transcription and falls back to the small native classifier when the model
 * turns out to be in the native format.
 */

#include "poki_stt.h"

#include "poki_mem.h"
#include "poki_stt_internal.h"

#include <string.h>

/* =============================================================================
 * Registry
 * ==========================================================================*/

/* Compiled STT engines in default-preference order. A model in the wrong
 * format returns POKI_EPARSE, letting "auto" try the next row. */
static const pokiSttEngineOps *const stt_registry[] = {
#ifdef POKI_WITH_WHISPER
    &pokiSttWhisperOps,
#endif
    &pokiSttNativeOps, NULL /* Terminator. */
};

/* Look up an engine by explicit name. NULL and "auto" are not names. */
static const pokiSttEngineOps *findEngine(const char *name) {
    size_t i = 0;

    if (name == NULL || strcmp(name, "auto") == 0) return NULL;
    for (i = 0; stt_registry[i] != NULL; i++) {
        if (strcmp(stt_registry[i]->name, name) == 0) return stt_registry[i];
    }
    return NULL;
}

int pokiSttLanguageValid(const char *language) {
    if (language == NULL) return 0;
    if (strcmp(language, "auto") == 0) return 1;
    if (language[0] < 'a' || language[0] > 'z') return 0;
    if (language[1] < 'a' || language[1] > 'z') return 0;
    return language[2] == '\0';
}

/* Create and open one engine. Clamps the configuration and cleans up on
 * failure. Leaves *out NULL on every error. */
static int createWithOps(const pokiSttEngineOps *ops, const char *model_path,
                         const pokiSttConfig *cfg, pokiStt **out) {
    pokiStt *stt = NULL;
    int rc = POKI_OK;

    stt = (pokiStt *)pokiCalloc(1, sizeof(*stt));
    if (stt == NULL) return POKI_ENOMEM;
    stt->ops = ops;
    pokiSttConfigInit(&stt->cfg);
    if (cfg != NULL) stt->cfg = *cfg;
    stt->cfg.language[POKI_STT_LANGUAGE_MAX - 1u] = '\0';
    if (stt->cfg.language[0] == '\0') memcpy(stt->cfg.language, "auto", 5u);
    if (!pokiSttLanguageValid(stt->cfg.language)) {
        pokiFree(stt);
        return POKI_EINVAL;
    }
    if (stt->cfg.min_confidence < 0) stt->cfg.min_confidence = 0;
    if (stt->cfg.min_confidence > 100) stt->cfg.min_confidence = 100;
    rc = ops->open(stt, model_path, &stt->cfg);
    if (rc != POKI_OK) {
        if (ops->close != NULL) ops->close(stt);
        pokiFree(stt);
        return rc;
    }
    *out = stt;
    return POKI_OK;
}

/* =============================================================================
 * Public API
 * ==========================================================================*/

void pokiSttConfigInit(pokiSttConfig *cfg) {
    const char *language = "auto";
    size_t len = strlen(language) + 1u;

    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->min_confidence = POKI_STT_MIN_CONFIDENCE_DEFAULT;
    memcpy(cfg->language, language, len);
}

int pokiSttEngineAvailable(const char *engine) {
    if (engine == NULL) return 0;
    if (strcmp(engine, "auto") == 0) return stt_registry[0] != NULL;
    return findEngine(engine) != NULL;
}

int pokiSttCreate(const char *engine, const char *model_path, const pokiSttConfig *cfg,
                  pokiStt **out) {
    const pokiSttEngineOps *ops = NULL;
    size_t i = 0;
    int rc = POKI_OK;
    int auto_select = engine == NULL || strcmp(engine, "auto") == 0;

    if (out == NULL) return POKI_EINVAL;
    *out = NULL;
    if (!auto_select) {
        ops = findEngine(engine);
        if (ops == NULL) return POKI_ENOTFOUND;
        return createWithOps(ops, model_path, cfg, out);
    }

    for (i = 0; stt_registry[i] != NULL; i++) {
        rc = createWithOps(stt_registry[i], model_path, cfg, out);
        if (rc != POKI_EPARSE) return rc;
    }
    return rc != POKI_OK ? rc : POKI_ENOTFOUND;
}

void pokiSttFree(pokiStt *stt) {
    if (stt == NULL) return;
    if (stt->ops != NULL && stt->ops->close != NULL) stt->ops->close(stt);
    pokiFree(stt);
}

int pokiSttTranscribe(pokiStt *stt, const int16_t *pcm, size_t sample_count, char *text_out,
                      size_t text_size, int *confidence_out) {
    if (stt == NULL || stt->ops == NULL || stt->ops->transcribe == NULL) return POKI_EINVAL;
    return stt->ops->transcribe(stt, pcm, sample_count, text_out, text_size, confidence_out);
}

const char *pokiSttEngineName(const pokiStt *stt) {
    if (stt == NULL || stt->ops == NULL || stt->ops->name == NULL) return "none";
    return stt->ops->name;
}
