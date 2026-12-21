/* poki_state.c - Daemon state machine.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Single transition function for the daemon runtime state.
 */
#include "poki_state.h"
#include "poki_log.h"

/* =============================================================================
 * State names
 * ==========================================================================*/

/* Map a numeric POKI_STATE_* value to its stable uppercase label.
 *
 * Arguments:  state is a POKI_STATE_* value.
 * Returns:    static string "IDLE", "MUTED", or "UNKNOWN".
 * Ownership:  static read-only storage; must not be freed. */
const char *pokiStateName(int state) {
    switch (state) {
        case POKI_STATE_IDLE:
            return "IDLE";
        case POKI_STATE_MUTED:
            return "MUTED";
        default:
            return "UNKNOWN";
    }
}

/* =============================================================================
 * Transition table
 * ==========================================================================*/

/* Apply one event to the daemon state machine and log actual transitions.
 *
 * Keeping every transition inside this single function guarantees that state
 * invariants and DEBUG logging stay consistent across all callers.
 *
 * Arguments:  state points to current POKI_STATE_* (non-NULL).
 *             running points to daemon running flag (non-NULL).
 *             event is a POKI_EVENT_* value.
 * Returns:    POKI_OK on valid transition, POKI_EINVAL on NULL args or unknown
 *             event, or POKI_ESTATE if *state holds an unknown value.
 * Errors:     leaves *state and *running unchanged on error. */
int pokiStateTransition(int *state, int *running, int event) {
    int next = 0;
    if (state == NULL || running == NULL) return POKI_EINVAL;
    next = *state;
    switch (*state) {
        case POKI_STATE_IDLE:
            switch (event) {
                case POKI_EVENT_MUTE:
                    next = POKI_STATE_MUTED;
                    break;
                case POKI_EVENT_UNMUTE:
                    next = POKI_STATE_IDLE;
                    break;
                case POKI_EVENT_SHUTDOWN:
                    *running = 0;
                    return POKI_OK;
                default:
                    return POKI_EINVAL;
            }
            break;
        case POKI_STATE_MUTED:
            switch (event) {
                case POKI_EVENT_MUTE:
                    next = POKI_STATE_MUTED;
                    break;
                case POKI_EVENT_UNMUTE:
                    next = POKI_STATE_IDLE;
                    break;
                case POKI_EVENT_SHUTDOWN:
                    *running = 0;
                    return POKI_OK;
                default:
                    return POKI_EINVAL;
            }
            break;
        default:
            return POKI_ESTATE;
    }
    if (next != *state) {
        pokiLogDebug("state", "transition %s -> %s", pokiStateName(*state), pokiStateName(next));
        *state = next;
    }
    return POKI_OK;
}
