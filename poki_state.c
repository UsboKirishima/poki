/* poki_state.c - Daemon state machine.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Single transition function for the daemon runtime state.
 */
#include "poki_state.h"
#include "poki_log.h"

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
