/* poki_config.h - Configuration loading and typed access.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * poki_config parses a redis.conf-style plain text configuration file:
 *
 *   key value
 *   provider <name> <key> <value>
 *   # comment
 *
 * The parser stores key/value pairs and exposes typed getters with range
 * validation. Parse errors include file:line and a fix hint. The loader can
 * refuse configs that are group/world-readable when they contain secret
 * references (section 7.3 / safe defaults).
 */
#ifndef POKI_CONFIG_H
#define POKI_CONFIG_H

#include "poki_common.h"

#include <stddef.h>

/* Maximum number of config entries (simple fixed-cap table for now). */
#define POKI_CONFIG_MAX_ENTRIES 128

/* Maximum key/value lengths in bytes (including NUL). */
#define POKI_CONFIG_MAX_KEY 128
#define POKI_CONFIG_MAX_VALUE 512

/* One parsed config entry. */
typedef struct pokiConfigEntry {
    char key[POKI_CONFIG_MAX_KEY];     /* Canonical key (e.g. "provider.openai.model"). */
    char value[POKI_CONFIG_MAX_VALUE]; /* Raw value string. */
    int line;                          /* Source line number (1-based). */
} pokiConfigEntry;

/* Config object. Owns no heap memory; fixed-size for simplicity. */
typedef struct pokiConfig {
    pokiConfigEntry entries[POKI_CONFIG_MAX_ENTRIES];
    size_t count;
    char path[512]; /* Source path, for diagnostics. */
} pokiConfig;

/* Initialize config to empty state. */
POKI_API void pokiConfigInit(pokiConfig *cfg);

/* Load config file from path.
 * Returns POKI_OK or POKI_E* (POKI_EIO/PARSE/PERM/INVAL). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigLoad(pokiConfig *cfg, const char *path);

/* Parse config from an in-memory string (used by tests/fuzz). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigParseString(pokiConfig *cfg,
                                                           const char *text,
                                                           const char *name);

/* Get raw string value. Returns POKI_OK or POKI_ENOTFOUND. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigGetString(const pokiConfig *cfg,
                                                         const char *key,
                                                         const char **out);

/* Get integer with range validation [min, max]. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigGetInt(const pokiConfig *cfg,
                                                      const char *key,
                                                      int min,
                                                      int max,
                                                      int *out);

/* Get boolean (yes/no/true/false/1/0/on/off). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigGetBool(const pokiConfig *cfg,
                                                       const char *key,
                                                       int *out);

/* Return 1 if key looks secret-bearing (token/key/password/secret). */
POKI_API int pokiConfigKeyIsSecret(const char *key);

/* Return number of loaded entries. */
POKI_API size_t pokiConfigCount(const pokiConfig *cfg);

#endif /* POKI_CONFIG_H */
