/* poki_auth.c - Dedicated 0600 credential store.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Stores provider API keys in a small fixed table and persists them in a
 * line-oriented file under the user's config directory. The file format and
 * security contract are documented in poki_auth.h.
 *
 * Layout of one entry and the file on disk:
 *
 *   in memory:  provider[32]  secret[512]
 *   on disk:    provider <name> api_key <secret>\n
 *
 * Security notes:
 *   - The file is opened with O_NOFOLLOW and verified with fstat before any
 *     byte is parsed.
 *   - Group/world permission bits are rejected instead of silently fixed.
 *   - Writes go to a 0600 mkstemp sibling, are fsynced, then renamed.
 *   - Every secret copy is wiped with pokiZeroSecure() before free/removal.
 */

#include "poki_auth.h"

#include "poki_mem.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Hard cap on the credentials file. 16 providers * ~560 bytes plus comments
 * fits comfortably under 64 KiB; anything larger is rejected before reading. */
#define POKI_AUTH_FILE_MAX_BYTES (64u * 1024u)

/* Buffer length for constructing "<path>.tmp.XXXXXX" temporary names. */
#define POKI_AUTH_TMP_SUFFIX ".tmp.XXXXXX"

/* One provider key pair. `provider` is always NUL-terminated. */
struct pokiAuthEntry {
    char provider[POKI_AUTH_NAME_MAX]; /* Canonical provider id. */
    char secret[POKI_AUTH_SECRET_MAX]; /* Secret value, wiped when removed. */
};

/* In-memory credentials table. */
struct pokiAuthStore {
    struct pokiAuthEntry entries[POKI_AUTH_MAX_PROVIDERS]; /* Dense array. */
    size_t count;                                          /* Entries used. */
};

/* =============================================================================
 * Validation and lookup helpers
 * ==========================================================================*/

/* Return 1 when `name` is a valid provider identifier: lowercase ASCII
 * letters, digits, '_' or '-', length 1..POKI_AUTH_NAME_MAX-1. */
static int validProviderName(const char *name) {
    size_t i = 0;
    size_t len = 0;

    if (name == NULL) return 0;
    len = strlen(name);
    if (len == 0 || len >= POKI_AUTH_NAME_MAX) return 0;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') continue;
        return 0;
    }
    return 1;
}

/* Find entry index by canonical provider name, or -1 when absent. */
static int findEntry(const pokiAuthStore *store, const char *provider) {
    size_t i = 0;

    if (store == NULL || provider == NULL) return -1;
    for (i = 0; i < store->count; i++) {
        if (strcmp(store->entries[i].provider, provider) == 0) return (int)i;
    }
    return -1;
}

/* Validate a printable, whitespace-free API key. */
int pokiAuthValidateSecret(const char *secret) {
    size_t i = 0;
    size_t len = 0;

    if (secret == NULL) return 0;
    len = strlen(secret);
    if (len == 0 || len >= POKI_AUTH_SECRET_MAX) return 0;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)secret[i];
        if (c < 0x21 || c > 0x7e) return 0;
    }
    return 1;
}

/* Wipe and clear all entries, keeping the allocation. */
static void storeClear(pokiAuthStore *store) {
    if (store == NULL) return;
    pokiZeroSecure(store->entries, sizeof(store->entries));
    store->count = 0;
}

/* =============================================================================
 * Path and lifecycle
 * ==========================================================================*/

char *pokiAuthDefaultPath(char *buf, size_t buf_size) {
    const char *xdg = NULL;
    const char *home = NULL;

    if (buf == NULL || buf_size == 0) return NULL;
    xdg = getenv("XDG_CONFIG_HOME");
    if (xdg != NULL && xdg[0] != '\0') {
        if (snprintf(buf, buf_size, "%s/poki/credentials", xdg) >= (int)buf_size) {
            buf[0] = '\0';
            return NULL;
        }
        return buf;
    }
    home = getenv("HOME");
    if (home != NULL && home[0] != '\0') {
        if (snprintf(buf, buf_size, "%s/.config/poki/credentials", home) >= (int)buf_size) {
            buf[0] = '\0';
            return NULL;
        }
        return buf;
    }
    if (snprintf(buf, buf_size, ".config/poki/credentials") >= (int)buf_size) {
        buf[0] = '\0';
        return NULL;
    }
    return buf;
}

pokiAuthStore *pokiAuthCreate(void) {
    return (pokiAuthStore *)pokiCalloc(1, sizeof(pokiAuthStore));
}

void pokiAuthFree(pokiAuthStore *store) {
    if (store == NULL) return;
    pokiZeroSecure(store, sizeof(*store));
    pokiFree(store);
}

/* =============================================================================
 * Parsing and loading
 * ==========================================================================*/

/* Trim leading and trailing ASCII whitespace in place and return the start. */
static char *trimLine(char *s) {
    char *start = s;
    char *end = NULL;

    while (*start != '\0' && isspace((unsigned char)*start))
        start++;
    end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1]))
        end--;
    *end = '\0';
    return start;
}

/* Return the next whitespace-delimited token from `*cursor`, advancing the
 * cursor. Returns NULL when no token remains. */
static char *nextToken(char **cursor) {
    char *p = *cursor;
    char *tok = NULL;

    while (*p != '\0' && isspace((unsigned char)*p))
        p++;
    if (*p == '\0') {
        *cursor = p;
        return NULL;
    }
    tok = p;
    while (*p != '\0' && !isspace((unsigned char)*p))
        p++;
    if (*p != '\0') {
        *p = '\0';
        p++;
    }
    *cursor = p;
    return tok;
}

/* Parse one NUL-terminated credential line into `store`. Returns POKI_OK for
 * blank/comment lines, or an error with the offending line left uncommitted. */
static int parseCredentialLine(pokiAuthStore *store, char *line) {
    char *p = trimLine(line);
    char *cursor = p;
    char *kw = NULL;
    char *provider = NULL;
    char *field = NULL;
    char *secret = NULL;
    char *extra = NULL;
    int idx = -1;
    int rc = POKI_OK;

    if (*p == '\0' || *p == '#') return POKI_OK;
    kw = nextToken(&cursor);
    provider = nextToken(&cursor);
    field = nextToken(&cursor);
    secret = nextToken(&cursor);
    extra = nextToken(&cursor);
    if (kw == NULL || provider == NULL || field == NULL || secret == NULL || extra != NULL)
        return POKI_EPARSE;
    if (strcmp(kw, "provider") != 0 || strcmp(field, "api_key") != 0) return POKI_EPARSE;
    if (!validProviderName(provider)) return POKI_EPARSE;
    if (!pokiAuthValidateSecret(secret)) return POKI_EPARSE;
    if (findEntry(store, provider) >= 0) return POKI_EPARSE;
    if (store->count >= POKI_AUTH_MAX_PROVIDERS) return POKI_EFULL;
    idx = (int)store->count;
    snprintf(store->entries[idx].provider, sizeof(store->entries[idx].provider), "%s", provider);
    snprintf(store->entries[idx].secret, sizeof(store->entries[idx].secret), "%s", secret);
    store->count++;
    rc = POKI_OK;
    return rc;
}

/* Parse the NUL-terminated credential file contents into `store`. */
static int parseCredentialText(pokiAuthStore *store, char *text) {
    char *line = text;
    int rc = POKI_OK;

    while (line != NULL) {
        char *nl = strchr(line, '\n');
        if (nl != NULL) *nl = '\0';
        rc = parseCredentialLine(store, line);
        if (rc != POKI_OK) return rc;
        line = nl != NULL ? nl + 1 : NULL;
    }
    return POKI_OK;
}

/* Read and validate the credentials file at `path`. */
int pokiAuthLoad(pokiAuthStore *store, const char *path) {
    int fd = -1;
    struct stat st;
    char *buf = NULL;
    size_t cap = 0;
    size_t off = 0;
    int rc = POKI_OK;

    if (store == NULL || path == NULL) return POKI_EINVAL;
    storeClear(store);
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) return POKI_ENOTFOUND;
        if (errno == ELOOP) return POKI_EINVAL;
        return POKI_EIO;
    }
    if (fstat(fd, &st) != 0) {
        rc = POKI_EIO;
        goto cleanup;
    }
    if (!S_ISREG(st.st_mode)) {
        rc = POKI_EINVAL;
        goto cleanup;
    }
    if (st.st_uid != geteuid()) {
        rc = POKI_EPERM;
        goto cleanup;
    }
    if ((st.st_mode & 077) != 0) {
        rc = POKI_EPERM;
        goto cleanup;
    }
    if (st.st_size < 0 || (uintmax_t)st.st_size > POKI_AUTH_FILE_MAX_BYTES) {
        rc = POKI_EFULL;
        goto cleanup;
    }
    cap = (size_t)st.st_size + 1u;
    buf = (char *)pokiMalloc(cap);
    if (buf == NULL) {
        rc = POKI_ENOMEM;
        goto cleanup;
    }
    while (off < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + off, (size_t)st.st_size - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            rc = POKI_EIO;
            goto cleanup;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
    if (off != (size_t)st.st_size) {
        rc = POKI_EIO;
        goto cleanup;
    }
    buf[off] = '\0';
    /* Reject embedded NUL bytes: the parser would otherwise stop early and
     * silently ignore attacker-crafted trailing content. */
    if (memchr(buf, '\0', off) != NULL) {
        rc = POKI_EPARSE;
        goto cleanup;
    }
    rc = parseCredentialText(store, buf);
    if (rc != POKI_OK) storeClear(store);

cleanup:
    if (buf != NULL) {
        pokiZeroSecure(buf, cap);
        pokiFree(buf);
    }
    if (fd >= 0) close(fd);
    return rc;
}

/* =============================================================================
 * Saving
 * ==========================================================================*/

/* Create a single directory if missing. Returns POKI_OK on success. */
static int ensureDir(const char *dir) {
    struct stat st;
    char parent[1024];
    const char *slash = NULL;
    size_t len = 0;

    if (stat(dir, &st) == 0) {
        if (!S_ISDIR(st.st_mode)) return POKI_EINVAL;
        return POKI_OK;
    }
    if (errno != ENOENT) return POKI_EIO;
    slash = strrchr(dir, '/');
    if (slash != NULL && slash != dir) {
        len = (size_t)(slash - dir);
        if (len >= sizeof(parent)) return POKI_EINVAL;
        memcpy(parent, dir, len);
        parent[len] = '\0';
        {
            int rc = ensureDir(parent);
            if (rc != POKI_OK) return rc;
        }
    }
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) return POKI_EIO;
    return POKI_OK;
}

/* Ensure the parent directory of `path` exists. */
static int ensureParentDir(const char *path) {
    char dir[1024];
    const char *slash = strrchr(path, '/');

    if (slash == NULL || slash == path) return POKI_OK;
    if ((size_t)(slash - path) >= sizeof(dir)) return POKI_EINVAL;
    memcpy(dir, path, (size_t)(slash - path));
    dir[slash - path] = '\0';
    return ensureDir(dir);
}

/* Write all bytes to `fd`, handling short writes and EINTR. */
static int writeAll(int fd, const char *data, size_t len) {
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return POKI_EIO;
        }
        if (n == 0) return POKI_EIO;
        off += (size_t)n;
    }
    return POKI_OK;
}

/* Serialize the store into a freshly allocated buffer. Returns POKI_OK and
 * sets *out / *out_len; caller wipes and frees the buffer. */
static int serializeStore(const pokiAuthStore *store, char **out, size_t *out_len) {
    size_t cap = 128u + store->count * (POKI_AUTH_NAME_MAX + POKI_AUTH_SECRET_MAX + 32u);
    char *buf = (char *)pokiMalloc(cap);
    size_t off = 0;
    size_t i = 0;

    if (buf == NULL) return POKI_ENOMEM;
    {
        int n = snprintf(buf, cap, "# poki credentials v1 - mode 0600, keep secret\n");
        if (n < 0 || (size_t)n >= cap) {
            pokiZeroSecure(buf, cap);
            pokiFree(buf);
            return POKI_EFULL;
        }
        off = (size_t)n;
    }
    for (i = 0; i < store->count; i++) {
        int n = snprintf(buf + off, cap - off, "provider %s api_key %s\n",
                         store->entries[i].provider, store->entries[i].secret);
        if (n < 0 || (size_t)n >= cap - off) {
            pokiZeroSecure(buf, cap);
            pokiFree(buf);
            return POKI_EFULL;
        }
        off += (size_t)n;
    }
    *out = buf;
    *out_len = off;
    return POKI_OK;
}

int pokiAuthSave(const pokiAuthStore *store, const char *path) {
    char tmp[1024];
    char *data = NULL;
    size_t len = 0;
    int fd = -1;
    int rc = POKI_OK;

    if (store == NULL || path == NULL || path[0] == '\0') return POKI_EINVAL;
    rc = ensureParentDir(path);
    if (rc != POKI_OK) return rc;
    rc = serializeStore(store, &data, &len);
    if (rc != POKI_OK) return rc;
    if (snprintf(tmp, sizeof(tmp), "%s%s", path, POKI_AUTH_TMP_SUFFIX) >= (int)sizeof(tmp)) {
        rc = POKI_EINVAL;
        goto cleanup;
    }
    fd = mkstemp(tmp);
    if (fd < 0) {
        rc = POKI_EIO;
        goto cleanup;
    }
    if (fchmod(fd, 0600) != 0) {
        rc = POKI_EIO;
        goto cleanup;
    }
    rc = writeAll(fd, data, len);
    if (rc != POKI_OK) goto cleanup;
    if (fsync(fd) != 0) {
        rc = POKI_EIO;
        goto cleanup;
    }
    if (close(fd) != 0) {
        fd = -1;
        rc = POKI_EIO;
        goto cleanup;
    }
    fd = -1;
    if (rename(tmp, path) != 0) {
        rc = POKI_EIO;
        goto cleanup;
    }
    tmp[0] = '\0';

cleanup:
    if (fd >= 0) close(fd);
    if (tmp[0] != '\0') unlink(tmp);
    if (data != NULL) {
        pokiZeroSecure(data, len);
        pokiFree(data);
    }
    return rc;
}

/* =============================================================================
 * Entry access
 * ==========================================================================*/

int pokiAuthSet(pokiAuthStore *store, const char *provider, const char *secret) {
    int idx = -1;

    if (store == NULL || !validProviderName(provider)) return POKI_EINVAL;
    if (!pokiAuthValidateSecret(secret)) return POKI_EINVAL;
    idx = findEntry(store, provider);
    if (idx < 0) {
        if (store->count >= POKI_AUTH_MAX_PROVIDERS) return POKI_EFULL;
        idx = (int)store->count;
        store->count++;
        memset(&store->entries[idx], 0, sizeof(store->entries[idx]));
        snprintf(store->entries[idx].provider, sizeof(store->entries[idx].provider), "%s",
                 provider);
    } else {
        pokiZeroSecure(store->entries[idx].secret, sizeof(store->entries[idx].secret));
    }
    snprintf(store->entries[idx].secret, sizeof(store->entries[idx].secret), "%s", secret);
    return POKI_OK;
}

int pokiAuthRemove(pokiAuthStore *store, const char *provider) {
    int idx = -1;
    size_t i = 0;

    if (store == NULL || provider == NULL) return POKI_EINVAL;
    idx = findEntry(store, provider);
    if (idx < 0) return POKI_ENOTFOUND;
    pokiZeroSecure(&store->entries[idx], sizeof(store->entries[idx]));
    for (i = (size_t)idx + 1u; i < store->count; i++) {
        store->entries[i - 1u] = store->entries[i];
    }
    memset(&store->entries[store->count - 1u], 0, sizeof(store->entries[0]));
    store->count--;
    return POKI_OK;
}

int pokiAuthGet(const pokiAuthStore *store, const char *provider, const char **secret_out) {
    int idx = -1;

    if (store == NULL || provider == NULL || secret_out == NULL) return POKI_EINVAL;
    *secret_out = NULL;
    idx = findEntry(store, provider);
    if (idx < 0) return POKI_ENOTFOUND;
    *secret_out = store->entries[idx].secret;
    return POKI_OK;
}

int pokiAuthGetMasked(const pokiAuthStore *store, const char *provider, char *out,
                      size_t out_size) {
    const char *secret = NULL;
    size_t len = 0;
    int n = 0;
    int rc = POKI_OK;

    if (out == NULL || out_size == 0) return POKI_EINVAL;
    out[0] = '\0';
    rc = pokiAuthGet(store, provider, &secret);
    if (rc != POKI_OK) return rc;
    len = strlen(secret);
    if (len >= 12) {
        n = snprintf(out, out_size, "****%s", secret + len - 4u);
    } else {
        n = snprintf(out, out_size, "****");
    }
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return POKI_EFULL;
    }
    return POKI_OK;
}

size_t pokiAuthCount(const pokiAuthStore *store) {
    return store == NULL ? 0 : store->count;
}

const char *pokiAuthProviderAt(const pokiAuthStore *store, size_t index) {
    if (store == NULL || index >= store->count) return NULL;
    return store->entries[index].provider;
}
