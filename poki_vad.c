/* poki_vad.c - Energy-based voice activity detection with hangover.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * Each frame is classified with two gates:
 *
 *   +----------------------+        +---------------------------+
 *   | level >= min_db      |   AND  | level >= floor + thresh   |
 *   +----------------------+        +---------------------------+
 *              |                               |
 *              +---------------+---------------+
 *                              v
 *                    candidate speech frame
 *
 * The effective gate is therefore max(min_db, floor + threshold_db).
 * min_db is an absolute silence gate (below it no frame is speech), NOT a
 * lower clamp on the noise floor: clamping the floor to min_db used to raise
 * the effective gate to min_db + threshold_db even in a silent room, causing
 * short, quiet wake words to be rejected. The floor is instead initialized
 * from the quietest calibration frame (a single loud startup transient must
 * not poison it) and adapted with an exponential moving average, bounded only
 * by POKI_VAD_MIN_DBFS.
 *
 * State transitions:
 *
 *   SILENCE --(min_speech_frames candidates, bridging short dips)--> SPEECH
 *   SPEECH  --(hangover_frames non-candidates)--> SILENCE
 *
 * The hangover counter is refreshed by every candidate frame, so brief pauses
 * between words do not split an utterance. During onset, up to
 * POKI_VAD_ONSET_GAP_FRAMES non-candidate frames are tolerated without
 * resetting the candidate count, so a syllable gap cannot prevent a short
 * wake word from starting.
 */

#include "poki_vad.h"

#include <math.h>

/* Slow adaptation while speech is active: a short utterance should not drag
 * the noise floor up to speech level. */
#define POKI_VAD_ALPHA_SPEECH 0.005

/* Faster adaptation in silence so ambient changes are tracked within about a
 * second (20 ms frames). */
#define POKI_VAD_ALPHA_SILENCE 0.05

/* Lowest level reported by pokiVadLevelDb(), in dBFS. Also used for the
 * "silence" sentinel in struct fields. */
#define POKI_VAD_MIN_DBFS -120

/* Clamp an integer to [lo, hi]. */
static int clampInt(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

void pokiVadConfigInit(pokiVadConfig *cfg) {
    if (cfg == NULL) return;
    cfg->threshold_db = 8;
    cfg->min_db = -50;
    cfg->hangover_frames = 15;   /* 300 ms at 20 ms/frame. */
    cfg->min_speech_frames = 2;  /* 40 ms. */
    cfg->calibration_frames = 5; /* 100 ms. */
    cfg->adapt_noise = 1;
}

void pokiVadReset(pokiVad *v) {
    if (v == NULL) return;
    v->state = POKI_VAD_SILENCE;
    v->hangover_left = 0;
    v->speech_run = 0;
    v->onset_gap_left = 0;
    v->last_db = POKI_VAD_MIN_DBFS;
    v->last_speech = 0;
    v->calib_left = v->cfg.calibration_frames;
    v->calib_count = 0;
    v->calib_min = 0.0;
    v->noise_db = POKI_VAD_MIN_DBFS;
    v->frames = 0;
    v->speech_frames = 0;
    v->speech_starts = 0;
    v->speech_ends = 0;
}

void pokiVadInit(pokiVad *v, const pokiVadConfig *cfg) {
    pokiVadConfig defaults;

    if (v == NULL) return;
    if (cfg == NULL) {
        pokiVadConfigInit(&defaults);
        cfg = &defaults;
    }
    v->cfg = *cfg;
    /* Clamp tunables so a malformed config cannot cause negative loops or
     * unbounded hangover. Ranges are generous for voice but finite. */
    v->cfg.threshold_db = clampInt(v->cfg.threshold_db, 0, 60);
    v->cfg.min_db = clampInt(v->cfg.min_db, POKI_VAD_MIN_DBFS, 0);
    v->cfg.hangover_frames = clampInt(v->cfg.hangover_frames, 0, 3000);
    v->cfg.min_speech_frames = clampInt(v->cfg.min_speech_frames, 1, 1000);
    v->cfg.calibration_frames = clampInt(v->cfg.calibration_frames, 0, 1000);
    v->cfg.adapt_noise = v->cfg.adapt_noise ? 1 : 0;
    pokiVadReset(v);
}

int pokiVadLevelDb(const int16_t *samples, size_t count) {
    double sum = 0.0;
    double mean = 0.0;
    double rms = 0.0;
    double db = 0.0;
    size_t i = 0;

    if (samples == NULL || count == 0) return POKI_VAD_MIN_DBFS;
    for (i = 0; i < count; i++) {
        double s = (double)samples[i];
        sum += s * s;
    }
    mean = sum / (double)count;
    rms = sqrt(mean);
    if (rms <= 0.0) return POKI_VAD_MIN_DBFS;
    db = 20.0 * log10(rms / 32768.0);
    if (db < (double)POKI_VAD_MIN_DBFS) db = (double)POKI_VAD_MIN_DBFS;
    if (db > 0.0) db = 0.0;
    return (int)lrint(db);
}

int pokiVadProcessFrame(pokiVad *v, const int16_t *samples, size_t count, int *event_out) {
    int level = 0;
    int event = POKI_VAD_EVENT_NONE;
    int is_speech = 0;

    if (v == NULL || samples == NULL || count == 0) return POKI_EINVAL;
    if (v->state != POKI_VAD_SILENCE && v->state != POKI_VAD_SPEECH) return POKI_ESTATE;
    level = pokiVadLevelDb(samples, count);
    v->frames++;
    v->last_db = level;

    /* Calibration frames only feed the noise-floor estimate. Suppressing
     * transitions here avoids firing on startup transients while the floor is
     * still unknown. */
    if (v->calib_left > 0) {
        /* Minimum statistics: use the quietest frame, not the average, so a
         * door slam or the tail of a previous utterance during calibration
         * cannot lift the floor and suppress the next command. */
        if (v->calib_count == 0 || (double)level < v->calib_min) v->calib_min = (double)level;
        v->calib_count++;
        v->calib_left--;
        v->noise_db = v->calib_min;
        v->last_speech = 0;
        v->speech_run = 0;
        v->onset_gap_left = 0;
        if (event_out != NULL) *event_out = POKI_VAD_EVENT_NONE;
        return POKI_OK;
    }

    is_speech =
        (level >= v->cfg.min_db) && ((double)level >= v->noise_db + (double)v->cfg.threshold_db);
    v->last_speech = is_speech ? 1 : 0;
    if (is_speech) v->speech_frames++;

    if (v->state == POKI_VAD_SILENCE) {
        if (is_speech) {
            v->speech_run++;
            v->onset_gap_left = (int)POKI_VAD_ONSET_GAP_FRAMES;
            if (v->speech_run >= v->cfg.min_speech_frames) {
                v->state = POKI_VAD_SPEECH;
                v->speech_starts++;
                v->hangover_left = v->cfg.hangover_frames;
                v->onset_gap_left = 0;
                event = POKI_VAD_EVENT_SPEECH_START;
            }
        } else if (v->speech_run > 0) {
            if (v->onset_gap_left > 0) v->onset_gap_left--;
            else v->speech_run = 0;
        }
    } else if (v->state == POKI_VAD_SPEECH) {
        if (is_speech) {
            v->hangover_left = v->cfg.hangover_frames;
        } else {
            if (v->hangover_left > 0) v->hangover_left--;
            if (v->hangover_left <= 0) {
                v->state = POKI_VAD_SILENCE;
                v->speech_ends++;
                v->speech_run = 0;
                v->onset_gap_left = 0;
                event = POKI_VAD_EVENT_SPEECH_END;
            }
        }
    } else {
        return POKI_ESTATE;
    }

    /* Adapt after the decision so the current frame is compared against the
     * floor it helped estimate, not a floor already pulled toward itself. */
    if (v->cfg.adapt_noise) {
        double alpha = is_speech ? POKI_VAD_ALPHA_SPEECH : POKI_VAD_ALPHA_SILENCE;
        double next = v->noise_db * (1.0 - alpha) + (double)level * alpha;
        if (next < (double)POKI_VAD_MIN_DBFS) next = (double)POKI_VAD_MIN_DBFS;
        v->noise_db = next;
    }

    if (event_out != NULL) *event_out = event;
    return POKI_OK;
}

int pokiVadIsSpeech(const pokiVad *v) {
    if (v == NULL) return 0;
    return v->state == POKI_VAD_SPEECH;
}

const char *pokiVadStateName(int state) {
    switch (state) {
        case POKI_VAD_SILENCE:
            return "silence";
        case POKI_VAD_SPEECH:
            return "speech";
        default:
            return "unknown";
    }
}
