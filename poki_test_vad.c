/* poki_test_vad.c - Tests for energy-based VAD. */
#include "poki_test.h"
#include "poki_vad.h"

#include <math.h>

/* Fill `n` samples with a square wave of +/- amplitude. A square wave has a
 * known RMS level, which keeps level assertions independent of phase. */
static void fillSquare(int16_t *out, size_t n, int amplitude) {
    size_t i = 0;

    for (i = 0; i < n; i++)
        out[i] = (int16_t)((i % 2u == 0u) ? amplitude : -amplitude);
}

static int test_level_db(void) {
    int16_t frame[POKI_VAD_FRAME_SAMPLES];
    int16_t full[POKI_VAD_FRAME_SAMPLES];
    int db = 0;
    size_t i = 0;

    for (i = 0; i < POKI_VAD_FRAME_SAMPLES; i++) {
        frame[i] = 0;
        full[i] = (i % 2u == 0u) ? 32767 : -32768;
    }
    ASSERT_EQ(pokiVadLevelDb(frame, POKI_VAD_FRAME_SAMPLES), -120);
    ASSERT_EQ(pokiVadLevelDb(NULL, POKI_VAD_FRAME_SAMPLES), -120);
    ASSERT_EQ(pokiVadLevelDb(frame, 0), -120);
    ASSERT_EQ(pokiVadLevelDb(full, POKI_VAD_FRAME_SAMPLES), 0);

    fillSquare(frame, POKI_VAD_FRAME_SAMPLES, 16384);
    /* 16384 / 32768 = 0.5 full scale = -6 dBFS. */
    db = pokiVadLevelDb(frame, POKI_VAD_FRAME_SAMPLES);
    ASSERT_TRUE(db >= -7 && db <= -5);
    return 0;
}

static int test_defaults_and_clamping(void) {
    pokiVadConfig cfg;
    pokiVad v;

    pokiVadConfigInit(NULL);
    pokiVadConfigInit(&cfg);
    ASSERT_EQ(cfg.threshold_db, 8);
    ASSERT_EQ(cfg.min_db, -50);
    ASSERT_EQ(cfg.hangover_frames, 15);
    ASSERT_EQ(cfg.min_speech_frames, 2);
    ASSERT_EQ(cfg.calibration_frames, 5);
    ASSERT_EQ(cfg.adapt_noise, 1);

    cfg.threshold_db = 999;
    cfg.min_db = -999;
    cfg.hangover_frames = -5;
    cfg.min_speech_frames = 0;
    cfg.calibration_frames = -1;
    cfg.adapt_noise = 7;
    pokiVadInit(&v, &cfg);
    ASSERT_EQ(v.cfg.threshold_db, 60);
    ASSERT_EQ(v.cfg.min_db, -120);
    ASSERT_EQ(v.cfg.hangover_frames, 0);
    ASSERT_EQ(v.cfg.min_speech_frames, 1);
    ASSERT_EQ(v.cfg.calibration_frames, 0);
    ASSERT_EQ(v.cfg.adapt_noise, 1);

    pokiVadInit(&v, NULL);
    ASSERT_EQ(v.cfg.threshold_db, 8);
    ASSERT_EQ(pokiVadIsSpeech(&v), 0);
    ASSERT_STR_EQ(pokiVadStateName(POKI_VAD_SILENCE), "silence");
    ASSERT_STR_EQ(pokiVadStateName(POKI_VAD_SPEECH), "speech");
    ASSERT_STR_EQ(pokiVadStateName(42), "unknown");
    pokiVadInit(NULL, NULL);
    pokiVadReset(NULL);
    ASSERT_EQ(pokiVadIsSpeech(NULL), 0);
    return 0;
}

static int test_start_and_end(void) {
    pokiVadConfig cfg;
    pokiVad v;
    int16_t speech[POKI_VAD_FRAME_SAMPLES];
    int16_t silence[POKI_VAD_FRAME_SAMPLES];
    int ev = 99;
    int i = 0;

    pokiVadConfigInit(&cfg);
    cfg.calibration_frames = 0;
    cfg.adapt_noise = 0;
    cfg.min_speech_frames = 2;
    cfg.hangover_frames = 3;
    pokiVadInit(&v, &cfg);
    fillSquare(speech, POKI_VAD_FRAME_SAMPLES, 4000);
    fillSquare(silence, POKI_VAD_FRAME_SAMPLES, 0);

    /* First candidate frame is not enough to start. */
    ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    ASSERT_EQ(pokiVadIsSpeech(&v), 0);

    /* Second consecutive candidate starts the utterance. */
    ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_SPEECH_START);
    ASSERT_EQ(pokiVadIsSpeech(&v), 1);
    ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);

    /* Three silent frames are tolerated by hangover; the third ends speech. */
    ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    ASSERT_EQ(pokiVadIsSpeech(&v), 1);
    ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    ASSERT_EQ(pokiVadIsSpeech(&v), 1);
    ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_SPEECH_END);
    ASSERT_EQ(pokiVadIsSpeech(&v), 0);

    /* Further silence does not emit repeated end events. */
    for (i = 0; i < 4; i++) {
        ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
        ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    }
    ASSERT_EQ(v.speech_starts, 1);
    ASSERT_EQ(v.speech_ends, 1);
    ASSERT_EQ(v.frames, 10);
    return 0;
}

static int test_hangover_bridges_pauses(void) {
    pokiVadConfig cfg;
    pokiVad v;
    int16_t speech[POKI_VAD_FRAME_SAMPLES];
    int16_t silence[POKI_VAD_FRAME_SAMPLES];
    int ev = POKI_VAD_EVENT_NONE;
    int i = 0;

    pokiVadConfigInit(&cfg);
    cfg.calibration_frames = 0;
    cfg.adapt_noise = 0;
    cfg.min_speech_frames = 1;
    cfg.hangover_frames = 5;
    pokiVadInit(&v, &cfg);
    fillSquare(speech, POKI_VAD_FRAME_SAMPLES, 4000);
    fillSquare(silence, POKI_VAD_FRAME_SAMPLES, 0);

    ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_SPEECH_START);

    /* A short pause must not split the utterance. */
    for (i = 0; i < 4; i++) {
        ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
        ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
        ASSERT_EQ(pokiVadIsSpeech(&v), 1);
    }
    ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    ASSERT_EQ(pokiVadIsSpeech(&v), 1);

    /* After the refresh, another full hangover is tolerated. */
    for (i = 0; i < 5; i++) {
        ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
        if (i < 4) ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
        else ASSERT_EQ(ev, POKI_VAD_EVENT_SPEECH_END);
    }
    ASSERT_EQ(v.speech_starts, 1);
    ASSERT_EQ(v.speech_ends, 1);
    return 0;
}

static int test_click_rejected_and_onset_bridges_dip(void) {
    pokiVadConfig cfg;
    pokiVad v;
    int16_t speech[POKI_VAD_FRAME_SAMPLES];
    int16_t silence[POKI_VAD_FRAME_SAMPLES];
    int ev = POKI_VAD_EVENT_SPEECH_START;
    int i = 0;

    pokiVadConfigInit(&cfg);
    cfg.calibration_frames = 0;
    cfg.adapt_noise = 0;
    cfg.min_speech_frames = 3;
    pokiVadInit(&v, &cfg);
    fillSquare(speech, POKI_VAD_FRAME_SAMPLES, 4000);
    fillSquare(silence, POKI_VAD_FRAME_SAMPLES, 0);

    /* An isolated click must never start speech, even with onset tolerance. */
    ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    for (i = 0; i < (int)POKI_VAD_ONSET_GAP_FRAMES + 1; i++) {
        ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
        ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    }
    ASSERT_EQ(pokiVadIsSpeech(&v), 0);
    ASSERT_EQ(v.speech_starts, 0);

    /* A brief gap inside a real onset is bridged instead of resetting it. */
    for (i = 0; i < 2; i++) {
        ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
        ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    }
    ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_SPEECH_START);
    ASSERT_EQ(v.speech_starts, 1);
    return 0;
}

static int test_calibration_suppresses_events(void) {
    pokiVadConfig cfg;
    pokiVad v;
    int16_t loud[POKI_VAD_FRAME_SAMPLES];
    int16_t tone[POKI_VAD_FRAME_SAMPLES];
    int ev = POKI_VAD_EVENT_SPEECH_START;
    int i = 0;

    pokiVadConfigInit(&cfg);
    cfg.calibration_frames = 3;
    cfg.adapt_noise = 0;
    cfg.min_speech_frames = 1;
    pokiVadInit(&v, &cfg);
    fillSquare(loud, POKI_VAD_FRAME_SAMPLES, 4000); /* About -18 dBFS. */
    fillSquare(tone, POKI_VAD_FRAME_SAMPLES, 4000);

    for (i = 0; i < 3; i++) {
        ASSERT_EQ(pokiVadProcessFrame(&v, loud, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
        ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
        ASSERT_EQ(pokiVadIsSpeech(&v), 0);
    }
    /* Floor is now ~-18 dB, so the same level is no longer 8 dB above it. */
    ASSERT_EQ(pokiVadProcessFrame(&v, tone, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    ASSERT_EQ(v.speech_starts, 0);

    /* A clearly louder frame crosses floor + 8 dB. */
    fillSquare(tone, POKI_VAD_FRAME_SAMPLES, 16000); /* About -6 dBFS. */
    ASSERT_EQ(pokiVadProcessFrame(&v, tone, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_SPEECH_START);
    return 0;
}

static int test_adaptive_noise_floor(void) {
    pokiVadConfig adaptive;
    pokiVadConfig frozen;
    pokiVad va;
    pokiVad vf;
    int16_t quiet[POKI_VAD_FRAME_SAMPLES];
    double start_floor = 0.0;
    int ev = POKI_VAD_EVENT_NONE;
    int i = 0;

    pokiVadConfigInit(&adaptive);
    adaptive.calibration_frames = 0;
    adaptive.adapt_noise = 1;
    adaptive.min_db = -70;
    adaptive.threshold_db = 6;
    frozen = adaptive;
    frozen.adapt_noise = 0;

    pokiVadInit(&va, &adaptive);
    pokiVadInit(&vf, &frozen);
    /* About -72 dBFS: below the absolute gate (-70), so a non-speech frame
     * that should raise the adaptive floor. */
    fillSquare(quiet, POKI_VAD_FRAME_SAMPLES, 8);
    start_floor = va.noise_db;

    for (i = 0; i < 60; i++) {
        ASSERT_EQ(pokiVadProcessFrame(&va, quiet, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
        ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
        ASSERT_EQ(pokiVadProcessFrame(&vf, quiet, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
        ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    }
    ASSERT_TRUE(va.noise_db > start_floor + 2.0);
    ASSERT_TRUE(va.noise_db < -70.0 && va.noise_db > -76.0);
    ASSERT_TRUE(fabs(vf.noise_db - start_floor) < 1e-9);

    /* Digital silence must not drag the floor below the dBFS limit. */
    fillSquare(quiet, POKI_VAD_FRAME_SAMPLES, 0);
    for (i = 0; i < 200; i++)
        ASSERT_EQ(pokiVadProcessFrame(&va, quiet, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_TRUE(va.noise_db >= -120.0);
    return 0;
}

/* Regression: a quiet room with strict user settings (12 dB above floor,
 * -40 dBFS absolute gate, 200 ms minimum speech, 200 ms calibration) used to
 * pin the floor at min_db, requiring -28 dBFS absolute and dropping a short,
 * quiet "Poki" wake word completely. */
static int test_quiet_room_strict_config(void) {
    pokiVadConfig cfg;
    pokiVad v;
    int16_t silence[POKI_VAD_FRAME_SAMPLES];
    int16_t speech[POKI_VAD_FRAME_SAMPLES];
    int16_t burst[POKI_VAD_FRAME_SAMPLES];
    int ev = POKI_VAD_EVENT_NONE;
    int i = 0;

    cfg.threshold_db = 12;
    cfg.min_db = -40;
    cfg.hangover_frames = 50;
    cfg.min_speech_frames = 10;
    cfg.calibration_frames = 10;
    cfg.adapt_noise = 1;
    pokiVadInit(&v, &cfg);
    fillSquare(silence, POKI_VAD_FRAME_SAMPLES, 0);
    fillSquare(speech, POKI_VAD_FRAME_SAMPLES, 583);  /* About -35 dBFS. */
    fillSquare(burst, POKI_VAD_FRAME_SAMPLES, 16000); /* About -6 dBFS. */

    /* A transient sound during calibration must not poison the floor. */
    for (i = 0; i < 10; i++) {
        ASSERT_EQ(pokiVadProcessFrame(&v, i == 4 ? burst : silence, POKI_VAD_FRAME_SAMPLES, &ev),
                  POKI_OK);
        ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    }
    ASSERT_TRUE(v.noise_db < -110.0);

    for (i = 0; i < 10; i++) {
        ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
        if (i < 9) ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
        else ASSERT_EQ(ev, POKI_VAD_EVENT_SPEECH_START);
    }
    ASSERT_EQ(v.speech_starts, 1);

    /* Regression: live capture of "Poki" through ALSA/PipeWire often shows
     * nine speech frames, a four-frame syllable dip, then five more speech
     * frames. Strict consecutive counting never reaches ten and times out. */
    pokiVadReset(&v);
    for (i = 0; i < 10; i++)
        ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    for (i = 0; i < 9; i++)
        ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    for (i = 0; i < 4; i++)
        ASSERT_EQ(pokiVadProcessFrame(&v, silence, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_NONE);
    ASSERT_EQ(pokiVadProcessFrame(&v, speech, POKI_VAD_FRAME_SAMPLES, &ev), POKI_OK);
    ASSERT_EQ(ev, POKI_VAD_EVENT_SPEECH_START);
    return 0;
}

static int test_invalid_and_reset(void) {
    pokiVadConfig cfg;
    pokiVad v;
    int16_t frame[POKI_VAD_FRAME_SAMPLES];
    int ev = 7;

    pokiVadConfigInit(&cfg);
    cfg.calibration_frames = 0;
    pokiVadInit(&v, &cfg);
    fillSquare(frame, POKI_VAD_FRAME_SAMPLES, 4000);

    ASSERT_EQ(pokiVadProcessFrame(NULL, frame, POKI_VAD_FRAME_SAMPLES, &ev), POKI_EINVAL);
    ASSERT_EQ(pokiVadProcessFrame(&v, NULL, POKI_VAD_FRAME_SAMPLES, &ev), POKI_EINVAL);
    ASSERT_EQ(pokiVadProcessFrame(&v, frame, 0, &ev), POKI_EINVAL);
    ASSERT_EQ(pokiVadProcessFrame(&v, frame, POKI_VAD_FRAME_SAMPLES, NULL), POKI_OK);

    v.state = 99;
    ASSERT_EQ(pokiVadProcessFrame(&v, frame, POKI_VAD_FRAME_SAMPLES, &ev), POKI_ESTATE);
    pokiVadReset(&v);
    ASSERT_EQ(v.state, POKI_VAD_SILENCE);
    ASSERT_EQ(v.frames, 0);
    ASSERT_EQ(v.calib_left, 0);
    return 0;
}

int main(void) {
    TEST(test_level_db);
    TEST(test_defaults_and_clamping);
    TEST(test_start_and_end);
    TEST(test_hangover_bridges_pauses);
    TEST(test_click_rejected_and_onset_bridges_dip);
    TEST(test_calibration_suppresses_events);
    TEST(test_adaptive_noise_floor);
    TEST(test_quiet_room_strict_config);
    TEST(test_invalid_and_reset);
    TEST_SUMMARY();
}
