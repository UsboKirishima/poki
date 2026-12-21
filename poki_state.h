/* poki_state.h - Daemon state machine.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Minimal state machine for Phase 1: only IDLE and MUTED. Transitions are
 * implemented in one function (pokiStateTransition).
 */
#ifndef POKI_STATE_H
#define POKI_STATE_H

#include "poki_common.h"

/* =============================================================================
 * States and events
 * ==========================================================================*/

/* Phase 1 state transition diagram (expanded in later phases):
 *
 *               MUTE
 *   +------+ ---------> +-------+
 *   | IDLE |            | MUTED |
 *   +------+ <--------- +-------+
 *      |        UNMUTE     |
 *      +---- SHUTDOWN -----+--> running = 0
 */

/* Runtime states of the pokid daemon (Phase 1 subset). */
enum pokiState {
    POKI_STATE_IDLE = 0, /* Ready and accepting commands (listening enabled). */
    POKI_STATE_MUTED = 1 /* Capture/listening disabled until unmuted. */
};

/* Events accepted by pokiStateTransition(). */
enum pokiStateEvent {
    POKI_EVENT_MUTE = 0,    /* Enter MUTED from any state. */
    POKI_EVENT_UNMUTE = 1,  /* Return to IDLE from MUTED (no-op in IDLE). */
    POKI_EVENT_SHUTDOWN = 2 /* Request clean daemon stop (*running = 0). */
};

/* =============================================================================
 * State machine API
 * ==========================================================================*/

/* Return a stable uppercase name for a pokiState value.
 *
 * Arguments:  state is a POKI_STATE_* value.
 * Returns:    "IDLE", "MUTED", or "UNKNOWN".
 * Ownership:  static read-only string; must not be freed. */
POKI_API const char *pokiStateName(int state);

/* Apply one event to the daemon state machine (single transition choke point).
 *
 * Logs actual state changes at DEBUG level. Leaves *state and *running
 * untouched on error.
 *
 * Arguments:  state points to current POKI_STATE_* (non-NULL).
 *             running points to daemon running flag (non-NULL).
 *             event is a POKI_EVENT_* value.
 * Returns:    POKI_OK, POKI_EINVAL (NULL ptr or unknown event), or
 *             POKI_ESTATE (corrupt/unknown *state). */
POKI_API POKI_WARN_UNUSED_RESULT int pokiStateTransition(int *state, int *running, int event);

#endif /* POKI_STATE_H */
