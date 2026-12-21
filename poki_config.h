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

/* =============================================================================
 * Limits and data structures
 * ==========================================================================*/

/* Maximum number of entries stored in one pokiConfig (fixed table for now). */
#define POKI_CONFIG_MAX_ENTRIES 128

/* Maximum key length in bytes, including trailing NUL terminator. */
#define POKI_CONFIG_MAX_KEY 128

/* Maximum value length in bytes, including trailing NUL terminator. */
#define POKI_CONFIG_MAX_VALUE 512

/* One parsed key/value configuration entry. */
typedef struct pokiConfigEntry {
    char key[POKI_CONFIG_MAX_KEY];     /* Canonical key (e.g. "provider.openai.model"). */
    char value[POKI_CONFIG_MAX_VALUE]; /* Raw value string, trimmed of edge whitespace. */
    int line;                          /* 1-based source line number for diagnostics. */
} pokiConfigEntry;

/* In-memory configuration table. Owns no heap memory; safe on stack or struct. */
typedef struct pokiConfig {
    pokiConfigEntry entries[POKI_CONFIG_MAX_ENTRIES]; /* Parsed entries in file order. */
    size_t count;                                     /* Number of valid entries used. */
    char path[512];                                   /* Source filename/label for errors. */
} pokiConfig;

/* =============================================================================
 * Lifecycle and parsing
 * ==========================================================================*/

/* Reset `cfg` to an empty configuration state (zero entries, empty path).
 *
 * Arguments:  cfg is caller-owned storage (NULL is a safe no-op). */
POKI_API void pokiConfigInit(pokiConfig *cfg);

/* Load and validate a configuration file from `path`.
 *
 * Refuses non-regular files and refuses group/world-accessible files when any
 * parsed key looks secret-bearing (per pokiConfigKeyIsSecret()).
 *
 * Arguments:  cfg receives parsed entries; path is filesystem path.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, POKI_EPARSE, POKI_EFULL, or
 *             POKI_EPERM (insecure file permissions with secret keys).
 * Ownership:  no heap ownership transferred. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigLoad(pokiConfig *cfg, const char *path);

/* Parse configuration text from an in-memory NUL-terminated string.
 *
 * Intended for unit tests and fuzz harnesses; does not perform filesystem
 * permission checks.
 *
 * Arguments:  cfg receives parsed entries; text is input config text; name is
 *             the label printed in parse error messages (may be NULL).
 * Returns:    POKI_OK, POKI_EINVAL, POKI_ENOMEM, POKI_EPARSE, or POKI_EFULL. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigParseString(pokiConfig *cfg, const char *text,
                                                           const char *name);

/* =============================================================================
 * Typed getters and helpers
 * ==========================================================================*/

/* Look up the raw string value for `key`.
 *
 * Arguments:  cfg is a loaded config; key is the canonical key name; out
 *             receives a borrowed pointer into cfg (set to NULL on failure).
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOTFOUND.
 * Ownership:  *out points into `cfg` and stays valid until cfg is reset/freed. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigGetString(const pokiConfig *cfg, const char *key,
                                                         const char **out);

/* Parse `key` as a base-10 signed integer within `[min, max]`.
 *
 * Rejects trailing garbage and out-of-range values.
 *
 * Arguments:  cfg is config; key is key name; min/max are inclusive bounds;
 *             out receives the parsed integer on success.
 * Returns:    POKI_OK, POKI_ENOTFOUND, POKI_EPARSE, or POKI_EINVAL. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigGetInt(const pokiConfig *cfg, const char *key,
                                                      int min, int max, int *out);

/* Parse `key` as a boolean (yes/true/on/1 -> 1, no/false/off/0 -> 0).
 *
 * Arguments:  cfg is config; key is key name; out receives 0 or 1 on success.
 * Returns:    POKI_OK, POKI_ENOTFOUND, POKI_EPARSE, or POKI_EINVAL. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiConfigGetBool(const pokiConfig *cfg, const char *key,
                                                       int *out);

/* Return 1 if `key` contains a secret-bearing substring.
 *
 * Matches "secret", "token", "password", or "key".
 *
 * Arguments:  key is a canonical key name (NULL returns 0).
 * Returns:    1 if secret-bearing, 0 otherwise. */
POKI_API int pokiConfigKeyIsSecret(const char *key);

/* Return the number of entries stored in `cfg` (0 if `cfg` is NULL). */
POKI_API size_t pokiConfigCount(const pokiConfig *cfg);

#endif /* POKI_CONFIG_H */
