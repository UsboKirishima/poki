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

enum pokiState {
    POKI_STATE_IDLE = 0,
    POKI_STATE_MUTED = 1
};

enum pokiStateEvent {
    POKI_EVENT_MUTE = 0,
    POKI_EVENT_UNMUTE = 1,
    POKI_EVENT_SHUTDOWN = 2
};

/* Return stable state name. */
POKI_API const char *pokiStateName(int state);

/* Apply state transition.
 * Returns POKI_OK and updates *state/running. */
POKI_API POKI_WARN_UNUSED_RESULT int pokiStateTransition(int *state, int *running, int event);

#endif /* POKI_STATE_H */
