/* poki_config.c - Configuration loading and typed access.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Parses a redis.conf-style config file. Supported syntax:
 *
 *   # comment
 *   key value
 *   provider <name> <key> <value>
 *
 * Multi-word keys for provider lines are normalized to:
 *   provider.<name>.<key>
 *
 * Security:
 * - If any secret-bearing key is present (key/token/password/secret), the
 *   config file must not be group/world-readable. This reduces accidental
 *   secret exposure via filesystem permissions.
 */

#include "poki_config.h"

#include "poki_mem.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* =============================================================================
 * String and key-classification helpers
 * ==========================================================================*/

/* Strip leading and trailing ASCII whitespace from `s` in place.
 *
 * Arguments:  s is a mutable NUL-terminated string (must not be NULL). */
static void trim(char *s) {
    char *start = s;
    char *end = NULL;
    size_t len = 0;
    while (*start && isspace((unsigned char)*start))
        start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
    len = strlen(s);
    if (len == 0) return;
    end = s + len - 1;
    while (end >= s && isspace((unsigned char)*end)) {
        *end = '\0';
        end--;
    }
}

/* Return 1 if `key` appears to reference a credential or secret value.
 *
 * Uses substring matching on "secret", "token", "password", and "key" so
 * newly added provider options fail closed under the 0600 permission check.
 *
 * Arguments:  key is canonical key name (NULL returns 0).
 * Returns:    1 if secret-bearing, 0 otherwise. */
static int isSecretName(const char *key) {
    if (key == NULL) return 0;
    return (strstr(key, "secret") != NULL || strstr(key, "token") != NULL ||
            strstr(key, "password") != NULL || strstr(key, "key") != NULL);
}

/* Public wrapper around isSecretName().
 *
 * Arguments:  key is canonical key name (NULL returns 0).
 * Returns:    1 if secret-bearing, 0 otherwise. */
int pokiConfigKeyIsSecret(const char *key) {
    return isSecretName(key);
}

/* =============================================================================
 * Lifecycle and entry insertion
 * ==========================================================================*/

/* Zero-initialize `cfg` to an empty configuration table.
 *
 * Arguments:  cfg is caller-owned storage (NULL is a safe no-op). */
void pokiConfigInit(pokiConfig *cfg) {
    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
}

/* Append one validated key/value pair into `cfg->entries`.
 *
 * Arguments:  cfg is target config; key and value are NUL-terminated strings;
 *             line is 1-based source line number.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EFULL, or POKI_EPARSE (too long). */
static int addEntry(pokiConfig *cfg, const char *key, const char *value, int line) {
    pokiConfigEntry *e = NULL;
    if (cfg == NULL || key == NULL || value == NULL) return POKI_EINVAL;
    if (cfg->count >= POKI_CONFIG_MAX_ENTRIES) return POKI_EFULL;
    if (strlen(key) >= POKI_CONFIG_MAX_KEY) return POKI_EPARSE;
    if (strlen(value) >= POKI_CONFIG_MAX_VALUE) return POKI_EPARSE;
    e = &cfg->entries[cfg->count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->key, sizeof(e->key), "%s", key);
    snprintf(e->value, sizeof(e->value), "%s", value);
    e->line = line;
    return POKI_OK;
}

/* =============================================================================
 * Line and document parsing
 * ==========================================================================*/

/* Parse a single mutable config line and add it to `cfg`.
 *
 * Supports blank lines, `#` comments, `key value`, and
 * `provider <name> <key> <value>` (stored as `provider.<name>.<key>`).
 * Emits a file:line diagnostic with a fix hint on syntax errors.
 *
 * Arguments:  cfg receives the entry; line is mutable NUL-terminated line;
 *             line_no is 1-based line number; name is label for error output.
 * Returns:    POKI_OK, POKI_EPARSE, POKI_EFULL, or POKI_EINVAL. */
static int parseLine(pokiConfig *cfg, char *line, int line_no, const char *name) {
    char *p = line;
    char *key = NULL;
    char *value = NULL;
    char keybuf[POKI_CONFIG_MAX_KEY];
    (void)name;
    trim(p);
    if (*p == '\0' || *p == '#') return POKI_OK;

    key = p;
    while (*p && !isspace((unsigned char)*p))
        p++;
    if (*p == '\0') {
        fprintf(stderr, "%s:%d: missing value for key '%s' (hint: use 'key value')\n",
                name ? name : "(config)", line_no, key);
        return POKI_EPARSE;
    }
    *p++ = '\0';
    while (*p && isspace((unsigned char)*p))
        p++;
    value = p;
    trim(value);
    if (*value == '\0') {
        fprintf(stderr, "%s:%d: missing value for key '%s' (hint: use 'key value')\n",
                name ? name : "(config)", line_no, key);
        return POKI_EPARSE;
    }

    if (strcmp(key, "provider") == 0) {
        /* provider <name> <key> <value> */
        char *prov = value;
        char *pkey = NULL;
        char *pval = NULL;
        char *q = prov;
        while (*q && !isspace((unsigned char)*q))
            q++;
        if (*q == '\0') {
            fprintf(
                stderr,
                "%s:%d: provider line missing key/value (hint: provider <name> <key> <value>)\n",
                name ? name : "(config)", line_no);
            return POKI_EPARSE;
        }
        *q++ = '\0';
        while (*q && isspace((unsigned char)*q))
            q++;
        pkey = q;
        while (*q && !isspace((unsigned char)*q))
            q++;
        if (*q == '\0') {
            fprintf(stderr,
                    "%s:%d: provider line missing value (hint: provider <name> <key> <value>)\n",
                    name ? name : "(config)", line_no);
            return POKI_EPARSE;
        }
        *q++ = '\0';
        while (*q && isspace((unsigned char)*q))
            q++;
        pval = q;
        trim(pval);
        if (*prov == '\0' || *pkey == '\0' || *pval == '\0') {
            fprintf(stderr, "%s:%d: invalid provider line (hint: provider <name> <key> <value>)\n",
                    name ? name : "(config)", line_no);
            return POKI_EPARSE;
        }
        snprintf(keybuf, sizeof(keybuf), "provider.%s.%s", prov, pkey);
        return addEntry(cfg, keybuf, pval, line_no);
    }

    return addEntry(cfg, key, value, line_no);
}

/* Parse configuration text from an in-memory NUL-terminated string.
 *
 * Duplicates `text` because strtok_r()/trim() mutate lines in place, then
 * releases the copy before returning.
 *
 * Arguments:  cfg receives entries; text is raw config string; name is error
 *             label (may be NULL).
 * Returns:    POKI_OK, POKI_EINVAL, POKI_ENOMEM, POKI_EPARSE, or POKI_EFULL. */
int pokiConfigParseString(pokiConfig *cfg, const char *text, const char *name) {
    char *copy = NULL;
    char *line = NULL;
    char *save = NULL;
    int line_no = 0;
    int rc = POKI_OK;

    if (cfg == NULL || text == NULL) return POKI_EINVAL;
    pokiConfigInit(cfg);
    if (name != NULL) snprintf(cfg->path, sizeof(cfg->path), "%s", name);
    copy = pokiStrdup(text);
    if (copy == NULL) return POKI_ENOMEM;

    for (line = strtok_r(copy, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
        line_no++;
        rc = parseLine(cfg, line, line_no, name ? name : "(config)");
        if (rc != POKI_OK) {
            pokiFree(copy);
            return rc;
        }
    }
    pokiFree(copy);
    return POKI_OK;
}

/* Return 1 if any entry in `cfg` uses a secret-bearing key name.
 *
 * Arguments:  cfg is non-NULL config table.
 * Returns:    1 if at least one secret-bearing key is present, 0 otherwise. */
static int configHasSecrets(const pokiConfig *cfg) {
    size_t i = 0;
    for (i = 0; i < cfg->count; i++) {
        if (pokiConfigKeyIsSecret(cfg->entries[i].key)) return 1;
    }
    return 0;
}

/* Open, parse, and permission-check a configuration file on disk.
 *
 * Rejects non-regular files and refuses files readable/writable/executable by
 * group or others when any parsed key looks secret-bearing.
 *
 * Arguments:  cfg receives parsed entries; path is filesystem path.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_EIO, POKI_EPARSE, POKI_EFULL, or
 *             POKI_EPERM. */
int pokiConfigLoad(pokiConfig *cfg, const char *path) {
    FILE *fp = NULL;
    struct stat st;
    char buf[1024];
    int line_no = 0;
    int rc = POKI_OK;

    if (cfg == NULL || path == NULL) return POKI_EINVAL;
    pokiConfigInit(cfg);
    snprintf(cfg->path, sizeof(cfg->path), "%s", path);

    if (stat(path, &st) != 0) {
        fprintf(stderr, "%s: cannot stat config: %s (hint: check path exists)\n", path,
                strerror(errno));
        return POKI_EIO;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "%s: config is not a regular file\n", path);
        return POKI_EINVAL;
    }

    fp = fopen(path, "r");
    if (fp == NULL) {
        fprintf(stderr, "%s: cannot open config: %s\n", path, strerror(errno));
        return POKI_EIO;
    }

    while (fgets(buf, sizeof(buf), fp) != NULL) {
        size_t len = strlen(buf);
        line_no++;
        if (len > 0 && buf[len - 1] == '\n') buf[len - 1] = '\0';
        if (len > 0 && buf[len - 1] == '\r') buf[len - 1] = '\0';
        rc = parseLine(cfg, buf, line_no, path);
        if (rc != POKI_OK) {
            fclose(fp);
            return rc;
        }
    }
    fclose(fp);

    if (configHasSecrets(cfg)) {
        if ((st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
            fprintf(
                stderr,
                "%s: config contains secret-bearing keys but is group/world accessible (mode %o). "
                "Fix with: chmod 600 %s\n",
                path, (unsigned int)(st.st_mode & 0777), path);
            return POKI_EPERM;
        }
    }
    return POKI_OK;
}

/* =============================================================================
 * Typed getters
 * ==========================================================================*/

/* Look up the raw string value associated with `key`.
 *
 * Arguments:  cfg is config; key is canonical key; out receives borrowed ptr.
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOTFOUND.
 * Ownership:  *out points into `cfg` (valid until cfg is reinitialized). */
int pokiConfigGetString(const pokiConfig *cfg, const char *key, const char **out) {
    size_t i = 0;
    if (out == NULL) return POKI_EINVAL;
    *out = NULL;
    if (cfg == NULL || key == NULL) return POKI_EINVAL;
    for (i = 0; i < cfg->count; i++) {
        if (strcmp(cfg->entries[i].key, key) == 0) {
            *out = cfg->entries[i].value;
            return POKI_OK;
        }
    }
    return POKI_ENOTFOUND;
}

/* Look up `key` and parse it strictly as a base-10 integer in `[min, max]`.
 *
 * Arguments:  cfg is config; key is key name; min/max are inclusive bounds;
 *             out receives parsed int on success.
 * Returns:    POKI_OK, POKI_ENOTFOUND, POKI_EPARSE (bad syntax/overflow), or
 *             POKI_EINVAL (NULL out or out of range). */
int pokiConfigGetInt(const pokiConfig *cfg, const char *key, int min, int max, int *out) {
    const char *s = NULL;
    char *end = NULL;
    long v = 0;
    int rc = pokiConfigGetString(cfg, key, &s);
    if (rc != POKI_OK) return rc;
    if (out == NULL) return POKI_EINVAL;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return POKI_EPARSE;
    if (v < min || v > max) return POKI_EINVAL;
    *out = (int)v;
    return POKI_OK;
}

/* Look up `key` and parse it as a boolean (`1/yes/true/on`, `0/no/false/off`).
 *
 * Arguments:  cfg is config; key is key name; out receives 0 or 1.
 * Returns:    POKI_OK, POKI_ENOTFOUND, POKI_EINVAL, or POKI_EPARSE. */
int pokiConfigGetBool(const pokiConfig *cfg, const char *key, int *out) {
    const char *s = NULL;
    int rc = pokiConfigGetString(cfg, key, &s);
    if (rc != POKI_OK) return rc;
    if (out == NULL) return POKI_EINVAL;
    if (strcmp(s, "1") == 0 || strcmp(s, "yes") == 0 || strcmp(s, "true") == 0 ||
        strcmp(s, "on") == 0) {
        *out = 1;
        return POKI_OK;
    }
    if (strcmp(s, "0") == 0 || strcmp(s, "no") == 0 || strcmp(s, "false") == 0 ||
        strcmp(s, "off") == 0) {
        *out = 0;
        return POKI_OK;
    }
    return POKI_EPARSE;
}

/* Return the number of entries currently stored in `cfg` (0 if NULL). */
size_t pokiConfigCount(const pokiConfig *cfg) {
    if (cfg == NULL) return 0;
    return cfg->count;
}
