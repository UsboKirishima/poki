/* poki_stt.c - Speech-to-text engine registry and public wrapper.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Delegates every public call to the selected engine vtable. The registry is
 * static and terminated by NULL so adding an engine changes exactly one row
 * and the engine's own source file.
 */

#include "poki_stt.h"

#include "poki_mem.h"
#include "poki_stt_internal.h"

#include <string.h>

/* =============================================================================
 * Registry
 * ==========================================================================*/

/* Compiled STT engines in default-preference order. */
static const pokiSttEngineOps *const stt_registry[] = {
    &pokiSttNativeOps, NULL /* Terminator. */
};

/* Look up an engine by name, or the default for NULL/"auto". */
static const pokiSttEngineOps *findEngine(const char *name) {
    size_t i = 0;

    if (name == NULL || strcmp(name, "auto") == 0) return stt_registry[0];
    for (i = 0; stt_registry[i] != NULL; i++) {
        if (strcmp(stt_registry[i]->name, name) == 0) return stt_registry[i];
    }
    return NULL;
}

/* =============================================================================
 * Public API
 * ==========================================================================*/

void pokiSttConfigInit(pokiSttConfig *cfg) {
    if (cfg == NULL) return;
    cfg->min_confidence = POKI_STT_MIN_CONFIDENCE_DEFAULT;
}

int pokiSttEngineAvailable(const char *engine) {
    if (engine == NULL) return 0;
    if (strcmp(engine, "auto") == 0) return stt_registry[0] != NULL;
    return findEngine(engine) != NULL;
}

int pokiSttCreate(const char *engine, const char *model_path, const pokiSttConfig *cfg,
                  pokiStt **out) {
    const pokiSttEngineOps *ops = NULL;
    pokiStt *stt = NULL;
    int rc = POKI_OK;

    if (out == NULL) return POKI_EINVAL;
    *out = NULL;
    ops = findEngine(engine);
    if (ops == NULL) return POKI_ENOTFOUND;
    stt = (pokiStt *)pokiCalloc(1, sizeof(*stt));
    if (stt == NULL) return POKI_ENOMEM;
    stt->ops = ops;
    pokiSttConfigInit(&stt->cfg);
    if (cfg != NULL) stt->cfg = *cfg;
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
