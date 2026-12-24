/* poki_action.h - Safe execution of deterministic voice intents.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Actions receive only parsed, typed pokiIntent values, never raw transcript
 * text. Commands are executed without a shell: external helpers are resolved
 * by an allowlisted tool name in fixed system directories and spawned with an
 * argv array, a scrubbed environment, and stdio redirected to /dev/null.
 *
 * The initial action set is LOW risk only (volume, media transport, time,
 * date). Higher-risk system actions must not be added here without spoken
 * confirmation and the policy layer described in AGENTS.md.
 */
#ifndef POKI_ACTION_H
#define POKI_ACTION_H

#include "poki_common.h"
#include "poki_intent.h"

#include <stddef.h>

/* =============================================================================
 * Execution hooks
 * ==========================================================================*/

/* Test/dry-run hook replacing the real posix_spawn() runner.
 *
 * Arguments:  user is the opaque context pointer; argv is a NULL-terminated
 *             array whose argv[0] is the allowlisted tool id (not a path).
 * Returns:    POKI_OK on success or a negative status to simulate failure. */
typedef int (*pokiActionSpawnFn)(void *user, const char *const argv[]);

/* Execution context. Zero-initialize for real execution. */
typedef struct pokiActionContext {
    int dry_run;             /* 1: never touch the real system. */
    pokiActionSpawnFn spawn; /* Optional hook; called even in dry-run tests. */
    void *user;              /* Forwarded to spawn(). */
} pokiActionContext;

/* =============================================================================
 * Action API
 * ==========================================================================*/

/* Execute one parsed intent and produce a short reply for the UI.
 *
 * Arguments:  intent is a parsed deterministic intent (kind != NONE);
 *             ctx may be NULL for real execution, or supply dry-run/hooks;
 *             reply has `reply_size` bytes and receives a user-facing message
 *             even when an error is returned.
 * Returns:    POKI_OK on success, POKI_EINVAL on bad arguments/unsupported
 *             intent, POKI_ENOTFOUND when a required helper is unavailable, or
 *             POKI_EIO when the helper failed or the clock could not be read.
 * Ownership:  reply is caller-owned; never contains raw transcript text.
 * Threading:  main thread only; may block briefly while a helper exits. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiActionExecute(const pokiIntent *intent,
                                                       const pokiActionContext *ctx, char *reply,
                                                       size_t reply_size);

/* Resolve an allowlisted helper name to an absolute executable path.
 *
 * Arguments:  name is a simple tool name such as "wpctl" (no '/');
 *             out has `out_size` bytes.
 * Returns:    POKI_OK and absolute path in out, or POKI_ENOTFOUND when no
 *             non-writable executable exists in the fixed system directories.
 * Ownership:  out is caller-owned. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiActionResolveTool(const char *name, char *out,
                                                           size_t out_size);

#endif /* POKI_ACTION_H */
