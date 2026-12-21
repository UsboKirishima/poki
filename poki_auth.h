/* poki_auth.h - Encrypted-at-rest credential store for cloud providers.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * API keys live in a dedicated credentials file, never in poki.conf:
 *
 *   $XDG_CONFIG_HOME/poki/credentials   (fallback ~/.config/poki/credentials)
 *
 * The file is mode 0600, owned by the current user, and written atomically
 * (mkstemp in the same directory, fsync, rename). Load refuses symlinks,
 * non-regular files, wrong owners, and group/world-readable files. All
 * secrets are wiped with pokiZeroSecure() when removed, replaced, or freed.
 *
 * Format (one provider per line, tokens may not contain whitespace):
 *
 *   # poki credentials v1
 *   provider openai api_key sk-...
 *   provider anthropic api_key sk-ant-...
 *
 * Precedence when resolving a provider credential is implemented in
 * poki_provider.c: credential file first, then the provider environment
 * variable. The file is never printed or logged by this module.
 *
 * Threading: a store is owned by one thread. Creation/load/save perform I/O
 * and allocation; they must not be called from the audio thread.
 */
#ifndef POKI_AUTH_H
#define POKI_AUTH_H

#include "poki_common.h"

#include <stddef.h>

/* =============================================================================
 * Limits
 * ==========================================================================*/

#define POKI_AUTH_MAX_PROVIDERS 16 /* Fixed table size; enough for all targets. */
#define POKI_AUTH_NAME_MAX 32      /* Provider id buffer including NUL. */
#define POKI_AUTH_SECRET_MAX 512   /* Secret buffer including NUL. */

/* =============================================================================
 * Store lifecycle
 * ==========================================================================*/

/* Opaque in-memory credential store. Owns only fixed-size arrays. */
typedef struct pokiAuthStore pokiAuthStore;

/* Write the default credentials path into `buf`.
 *
 * Uses $XDG_CONFIG_HOME/poki/credentials, then $HOME/.config/poki/credentials,
 * then the relative fallback `.config/poki/credentials`.
 *
 * Arguments:  buf is caller-owned with `buf_size` bytes.
 * Returns:    `buf` on success, or NULL if buf is NULL or buf_size == 0. */
POKI_API char *pokiAuthDefaultPath(char *buf, size_t buf_size);

/* Allocate an empty store. Returns NULL on OOM.
 * Ownership: release with pokiAuthFree(). */
POKI_API pokiAuthStore *pokiAuthCreate(void);

/* Wipe and free `store`. NULL is safe. */
POKI_API void pokiAuthFree(pokiAuthStore *store);

/* Load credentials from `path`, replacing the current contents.
 *
 * Arguments:  store is non-NULL; path is a regular file path.
 * Returns:    POKI_OK, POKI_ENOTFOUND (missing file, store becomes empty),
 *             POKI_EPERM (wrong owner or group/world-readable), POKI_EINVAL
 *             (symlink/non-regular/too large/invalid line), POKI_EPARSE,
 *             POKI_EFULL, POKI_ENOMEM, or POKI_EIO.
 * On failure the store is left empty so no partial secret state remains. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAuthLoad(pokiAuthStore *store, const char *path);

/* Save all entries to `path` atomically with mode 0600.
 *
 * Missing parent directories are created with mode 0700. An existing file is
 * replaced via rename only after the temporary file has been flushed.
 *
 * Arguments:  store is non-NULL; path is the target credentials path.
 * Returns:    POKI_OK, POKI_EINVAL, POKI_ENOMEM, or POKI_EIO.
 * Ownership:  `path` is borrowed. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAuthSave(const pokiAuthStore *store, const char *path);

/* =============================================================================
 * Entry access
 * ==========================================================================*/

/* Return 1 if `secret` is acceptable as a credential value.
 *
 * Secrets must be 1..POKI_AUTH_SECRET_MAX-1 bytes of printable non-space
 * ASCII (0x21..0x7e), so the line-oriented file format cannot be injected
 * into or truncated by whitespace/newlines. */
POKI_API int pokiAuthValidateSecret(const char *secret);

/* Store or replace the secret for canonical `provider`.
 *
 * Arguments:  store is non-NULL; provider matches [a-z0-9_-]{1,31}; secret
 *             passes pokiAuthValidateSecret().
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_EFULL.
 * Ownership:  secret is copied; caller may wipe its buffer afterwards. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAuthSet(pokiAuthStore *store, const char *provider,
                                                 const char *secret);

/* Remove `provider`. Returns POKI_OK, POKI_EINVAL, or POKI_ENOTFOUND.
 * The removed secret bytes are wiped before the entry is compacted. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAuthRemove(pokiAuthStore *store, const char *provider);

/* Borrow the secret for `provider` (valid until the next mutation or free).
 *
 * Returns:    POKI_OK, POKI_EINVAL, or POKI_ENOTFOUND.
 * Ownership:  *secret_out points inside the store; never log or free it. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiAuthGet(const pokiAuthStore *store, const char *provider,
                                                 const char **secret_out);

/* Format a display mask for logs/lists: `****` plus the last four characters
 * for secrets at least 12 characters long, or just `****` for shorter ones.
 * Returns POKI_OK, POKI_EINVAL, POKI_ENOTFOUND, or POKI_EFULL. */
POKI_API POKI_WARN_UNUSED_RESULT int
pokiAuthGetMasked(const pokiAuthStore *store, const char *provider, char *out, size_t out_size);

/* Return the number of stored providers (0 if store is NULL). */
POKI_API size_t pokiAuthCount(const pokiAuthStore *store);

/* Return the provider name at `index`, or NULL when out of range.
 * The returned pointer is borrowed and invalidated by mutations. */
POKI_API const char *pokiAuthProviderAt(const pokiAuthStore *store, size_t index);

#endif /* POKI_AUTH_H */
