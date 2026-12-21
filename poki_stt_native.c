/* poki_stt_native.c - From-scratch offline speech feature extractor and MLP.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * This engine is intentionally self-contained: no external ML library, no
 * vendored math, no network. It turns canonical 16 kHz mono S16LE PCM into
 * utterance-level features and runs a small multilayer perceptron loaded from
 * a validated little-endian model file (see docs/STT.md for the format).
 *
 * Signal path for one utterance:
 *
 *   PCM (int16) --+--> frame energy (all frames, used for voice gating)
 *                 |
 *                 +--> per frame: pre-emphasis 0.97, Hann window, 512-pt FFT
 *                              | power spectrum (257 bins)
 *                              v
 *                     26 triangular mel filters (0..8 kHz)
 *                              | log
 *                              v
 *                     13 MFCCs via orthonormal DCT-II
 *                              |
 *                              v
 *               voiced-frame selection (-20 dB below peak)
 *                              |
 *                              v
 *             mean + std of 13 MFCCs = 26 input features
 *                              |
 *                              v
 *             MLP (linear/ReLU layers, softmax output)
 *                              |
 *                              v
 *                 best label + confidence percent
 *
 * Memory layout: every buffer and every table is allocated or embedded in
 * sttNative at open time. pokiSttTranscribe() performs no allocation, no
 * I/O, and no locking. Threading: one owner thread (see poki_stt.h).
 */

#include "poki_stt_internal.h"

#include "poki_mem.h"

#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* =============================================================================
 * Constants and model format
 * ==========================================================================*/

#define POKI_STT_FRAME_LEN 400u /* 25 ms at 16 kHz. */
#define POKI_STT_HOP_LEN 160u   /* 10 ms at 16 kHz. */
#define POKI_STT_FFT_LEN 512u   /* Next power of two >= 400. */
#define POKI_STT_FFT_BINS (POKI_STT_FFT_LEN / 2u + 1u)
#define POKI_STT_MEL_BINS 26u   /* Standard small-vocab front end. */
#define POKI_STT_MFCC_COUNT 13u /* Cepstral coefficients kept. */
#define POKI_STT_FEATURE_DIM (POKI_STT_MFCC_COUNT * 2u)
#define POKI_STT_MAX_FRAMES (1u + (POKI_STT_MAX_SAMPLES - POKI_STT_FRAME_LEN) / POKI_STT_HOP_LEN)
#define POKI_STT_PREEMPHASIS 0.97f
#define POKI_STT_PI 3.14159265358979323846

/* Log floor keeps logf() away from -inf for digital silence. */
#define POKI_STT_LOG_FLOOR 1e-10f

/* Model file limits. Every limit is checked before any size is used. */
#define POKI_STT_MODEL_MAGIC "POKISTT1" /* 8 bytes, no NUL. */
#define POKI_STT_MODEL_MAGIC_LEN 8u
#define POKI_STT_MODEL_VERSION 1u
#define POKI_STT_MODEL_MAX_BYTES (16u * 1024u * 1024u)
#define POKI_STT_MODEL_MAX_LAYERS 8u
#define POKI_STT_MODEL_MAX_LABELS 128u
#define POKI_STT_MODEL_LABEL_MAX 128u /* Including NUL. */
#define POKI_STT_MODEL_MAX_DIM 2048u

/* Replacement-character acceptance: 0 = linear, 1 = ReLU, 2 = softmax. */
enum pokiSttActivation { POKI_STT_ACT_LINEAR = 0, POKI_STT_ACT_RELU = 1, POKI_STT_ACT_SOFTMAX = 2 };

/* One fully connected layer. Weights are row-major [out_dim][in_dim]. */
typedef struct sttLayer {
    uint32_t in_dim;     /* Input activations. */
    uint32_t out_dim;    /* Output neurons. */
    uint32_t activation; /* enum pokiSttActivation. */
    float *weights;      /* out_dim * in_dim floats, owned. */
    float *biases;       /* out_dim floats, owned. */
} sttLayer;

/* Engine-private state for the "native" backend. */
typedef struct sttNative {
    uint32_t n_features; /* Must equal POKI_STT_FEATURE_DIM. */
    uint32_t n_labels;   /* 1..POKI_STT_MODEL_MAX_LABELS. */
    uint32_t n_layers;   /* 1..POKI_STT_MODEL_MAX_LAYERS. */
    char labels[POKI_STT_MODEL_MAX_LABELS][POKI_STT_MODEL_LABEL_MAX];
    sttLayer layers[POKI_STT_MODEL_MAX_LAYERS];

    /* Inference ping-pong buffers sized to the widest layer. */
    float *buf_a;     /* max_dim floats, owned. */
    float *buf_b;     /* max_dim floats, owned. */
    uint32_t max_dim; /* Max in_dim/out_dim across layers. */

    /* Front-end scratch, sized for the maximum utterance. */
    double frame_energy[POKI_STT_MAX_FRAMES]; /* Sum of squares per frame. */
    float fft_re[POKI_STT_FFT_LEN];           /* FFT real part. */
    float fft_im[POKI_STT_FFT_LEN];           /* FFT imaginary part. */
    float power[POKI_STT_FFT_BINS];           /* Power spectrum. */

    /* Precomputed tables (immutable after open). */
    uint32_t fft_rev[POKI_STT_FFT_LEN];                /* Bit-reversal permutation. */
    float fft_cos[POKI_STT_FFT_LEN / 2u];              /* cos(2*pi*k/N). */
    float fft_sin[POKI_STT_FFT_LEN / 2u];              /* sin(2*pi*k/N). */
    float hann[POKI_STT_FRAME_LEN];                    /* Hann window. */
    float mel[POKI_STT_MEL_BINS][POKI_STT_FFT_BINS];   /* Triangular filters. */
    float dct[POKI_STT_MFCC_COUNT][POKI_STT_MEL_BINS]; /* Orthonormal DCT-II. */
    float features[POKI_STT_FEATURE_DIM];              /* Last extracted features. */
} sttNative;

/* =============================================================================
 * Little-endian model decoding
 * ==========================================================================*/

_Static_assert(sizeof(float) == 4, "STT model format requires 32-bit float");

/* Read a little-endian 16-bit integer. */
static uint16_t readU16Le(const unsigned char *p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

/* Read a little-endian 32-bit integer. */
static uint32_t readU32Le(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Decode a little-endian IEEE-754 float via memcpy (no aliasing UB). */
static float readF32Le(const unsigned char *p) {
    uint32_t bits = readU32Le(p);
    float value = 0.0f;

    memcpy(&value, &bits, sizeof(value));
    return value;
}

/* =============================================================================
 * Label validation and model loading
 * ==========================================================================*/

/* Validate one model label: non-empty valid UTF-8 with no control code
 * points. Labels are printed as transcript text and appear in IPC replies, so
 * newlines or terminal controls would be a log/IPC injection vector. */
static int validLabel(const unsigned char *s, size_t len) {
    size_t i = 0;

    if (len == 0 || len >= POKI_STT_MODEL_LABEL_MAX) return 0;
    while (i < len) {
        uint32_t cp = 0;
        unsigned char c = s[i];
        if (c < 0x80) {
            cp = c;
            i += 1u;
        } else if ((c & 0xe0u) == 0xc0u) {
            if (i + 1u >= len || (s[i + 1u] & 0xc0u) != 0x80u) return 0;
            cp = ((uint32_t)(c & 0x1fu) << 6) | (uint32_t)(s[i + 1u] & 0x3fu);
            if (cp < 0x80u) return 0;
            i += 2u;
        } else if ((c & 0xf0u) == 0xe0u) {
            if (i + 2u >= len || (s[i + 1u] & 0xc0u) != 0x80u || (s[i + 2u] & 0xc0u) != 0x80u)
                return 0;
            cp = ((uint32_t)(c & 0x0fu) << 12) | ((uint32_t)(s[i + 1u] & 0x3fu) << 6) |
                 (uint32_t)(s[i + 2u] & 0x3fu);
            if (cp < 0x800u || (cp >= 0xd800u && cp <= 0xdfffu)) return 0;
            i += 3u;
        } else if ((c & 0xf8u) == 0xf0u) {
            if (i + 3u >= len || (s[i + 1u] & 0xc0u) != 0x80u || (s[i + 2u] & 0xc0u) != 0x80u ||
                (s[i + 3u] & 0xc0u) != 0x80u)
                return 0;
            cp = ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(s[i + 1u] & 0x3fu) << 12) |
                 ((uint32_t)(s[i + 2u] & 0x3fu) << 6) | (uint32_t)(s[i + 3u] & 0x3fu);
            if (cp < 0x10000u || cp > 0x10ffffu) return 0;
            i += 4u;
        } else {
            return 0;
        }
        if (cp < 0x20u || cp == 0x7fu || (cp >= 0x80u && cp < 0xa0u)) return 0;
    }
    return 1;
}

/* Free every allocation owned by `n`. Safe on partially initialized state. */
static void nativeStateFree(sttNative *n) {
    uint32_t i = 0;

    if (n == NULL) return;
    for (i = 0; i < POKI_STT_MODEL_MAX_LAYERS; i++) {
        pokiFree(n->layers[i].weights);
        pokiFree(n->layers[i].biases);
        n->layers[i].weights = NULL;
        n->layers[i].biases = NULL;
    }
    pokiFree(n->buf_a);
    pokiFree(n->buf_b);
    n->buf_a = NULL;
    n->buf_b = NULL;
}

/* Decode a validated in-memory model file into `n`. Returns POKI_OK or a
 * negative POKI_E* code; on failure the caller frees partial state. */
static int parseModel(sttNative *n, const unsigned char *buf, size_t len) {
    size_t pos = 0;
    uint32_t layer = 0;
    uint32_t i = 0;
    uint32_t prev_dim = POKI_STT_FEATURE_DIM;

    if (len < POKI_STT_MODEL_MAGIC_LEN + 16u) return POKI_EPARSE;
    if (memcmp(buf, POKI_STT_MODEL_MAGIC, POKI_STT_MODEL_MAGIC_LEN) != 0) return POKI_EPARSE;
    pos = POKI_STT_MODEL_MAGIC_LEN;
    if (readU32Le(buf + pos) != POKI_STT_MODEL_VERSION) return POKI_EPARSE;
    pos += 4u;
    n->n_features = readU32Le(buf + pos);
    pos += 4u;
    n->n_labels = readU32Le(buf + pos);
    pos += 4u;
    n->n_layers = readU32Le(buf + pos);
    pos += 4u;

    if (n->n_features != POKI_STT_FEATURE_DIM) return POKI_EPARSE;
    if (n->n_labels == 0 || n->n_labels > POKI_STT_MODEL_MAX_LABELS) return POKI_EPARSE;
    if (n->n_layers == 0 || n->n_layers > POKI_STT_MODEL_MAX_LAYERS) return POKI_EPARSE;

    /* Layer descriptors must form a valid chain ending in a softmax head. */
    for (layer = 0; layer < n->n_layers; layer++) {
        sttLayer *ly = &n->layers[layer];
        if (pos + 12u > len) return POKI_EPARSE;
        ly->in_dim = readU32Le(buf + pos);
        pos += 4u;
        ly->out_dim = readU32Le(buf + pos);
        pos += 4u;
        ly->activation = readU32Le(buf + pos);
        pos += 4u;
        if (ly->in_dim == 0 || ly->in_dim > POKI_STT_MODEL_MAX_DIM) return POKI_EPARSE;
        if (ly->out_dim == 0 || ly->out_dim > POKI_STT_MODEL_MAX_DIM) return POKI_EPARSE;
        if (ly->in_dim != prev_dim) return POKI_EPARSE;
        if (ly->activation > POKI_STT_ACT_SOFTMAX) return POKI_EPARSE;
        if (layer + 1u < n->n_layers && ly->activation == POKI_STT_ACT_SOFTMAX) return POKI_EPARSE;
        if (layer + 1u == n->n_layers) {
            if (ly->activation != POKI_STT_ACT_SOFTMAX) return POKI_EPARSE;
            if (ly->out_dim != n->n_labels) return POKI_EPARSE;
        }
        if (ly->in_dim > n->max_dim) n->max_dim = ly->in_dim;
        if (ly->out_dim > n->max_dim) n->max_dim = ly->out_dim;
        prev_dim = ly->out_dim;
    }

    /* Labels are length-prefixed UTF-8 strings. */
    for (i = 0; i < n->n_labels; i++) {
        uint16_t llen = 0;
        if (pos + 2u > len) return POKI_EPARSE;
        llen = readU16Le(buf + pos);
        pos += 2u;
        if ((size_t)llen >= POKI_STT_MODEL_LABEL_MAX || pos + (size_t)llen > len)
            return POKI_EPARSE;
        if (!validLabel(buf + pos, (size_t)llen)) return POKI_EPARSE;
        memcpy(n->labels[i], buf + pos, (size_t)llen);
        n->labels[i][llen] = '\0';
        pos += (size_t)llen;
    }

    /* Weights and biases: per layer, biases first, then row-major weights. */
    for (layer = 0; layer < n->n_layers; layer++) {
        sttLayer *ly = &n->layers[layer];
        size_t n_weights = 0;
        size_t n_bias = (size_t)ly->out_dim;
        size_t bytes = 0;
        size_t k = 0;

        if (pokiMulSize((size_t)ly->out_dim, (size_t)ly->in_dim, &n_weights) != POKI_OK)
            return POKI_EPARSE;
        if (pokiMulSize(n_bias, sizeof(float), &bytes) != POKI_OK) return POKI_EPARSE;
        if (bytes > len - pos) return POKI_EPARSE;
        ly->biases = (float *)pokiMalloc(bytes);
        if (ly->biases == NULL) return POKI_ENOMEM;
        for (k = 0; k < n_bias; k++) {
            ly->biases[k] = readF32Le(buf + pos);
            pos += 4u;
            if (!isfinite(ly->biases[k])) return POKI_EPARSE;
        }
        if (pokiMulSize(n_weights, sizeof(float), &bytes) != POKI_OK) return POKI_EPARSE;
        if (bytes > len - pos) return POKI_EPARSE;
        ly->weights = (float *)pokiMalloc(bytes);
        if (ly->weights == NULL) return POKI_ENOMEM;
        for (k = 0; k < n_weights; k++) {
            ly->weights[k] = readF32Le(buf + pos);
            pos += 4u;
            if (!isfinite(ly->weights[k])) return POKI_EPARSE;
        }
    }
    if (pos != len) return POKI_EPARSE;

    n->buf_a = (float *)pokiMalloc((size_t)n->max_dim * sizeof(float));
    n->buf_b = (float *)pokiMalloc((size_t)n->max_dim * sizeof(float));
    if (n->buf_a == NULL || n->buf_b == NULL) return POKI_ENOMEM;
    return POKI_OK;
}

/* =============================================================================
 * Front-end tables
 * ==========================================================================*/

/* Convert frequency in Hz to the mel scale (O'Shaughnessy formula). */
static double hzToMel(double hz) {
    return 2595.0 * log10(1.0 + hz / 700.0);
}

/* Convert mel back to Hz. */
static double melToHz(double mel) {
    return 700.0 * (pow(10.0, mel / 2595.0) - 1.0);
}

/* Precompute FFT twiddles/bit reversal, Hann window, mel filters, and DCT
 * matrix once at open time. All values are deterministic functions of the
 * fixed front-end geometry, never of model data. */
static void initTables(sttNative *n) {
    uint32_t i = 0;
    uint32_t k = 0;
    double low_mel = hzToMel(0.0);
    double high_mel = hzToMel((double)POKI_STT_SAMPLE_RATE_HZ / 2.0);
    double centers[POKI_STT_MEL_BINS + 2u];

    memset(n->mel, 0, sizeof(n->mel));

    for (i = 0; i < POKI_STT_FFT_LEN; i++) {
        uint32_t x = i;
        uint32_t rev = 0;
        for (k = 0; k < 9u; k++) {
            rev = (rev << 1) | (x & 1u);
            x >>= 1;
        }
        n->fft_rev[i] = rev;
    }
    for (k = 0; k < POKI_STT_FFT_LEN / 2u; k++) {
        double angle = 2.0 * POKI_STT_PI * (double)k / (double)POKI_STT_FFT_LEN;
        n->fft_cos[k] = (float)cos(angle);
        n->fft_sin[k] = (float)sin(angle);
    }
    for (i = 0; i < POKI_STT_FRAME_LEN; i++) {
        double angle = 2.0 * POKI_STT_PI * (double)i / (double)(POKI_STT_FRAME_LEN - 1u);
        n->hann[i] = (float)(0.5 * (1.0 - cos(angle)));
    }

    for (i = 0; i < POKI_STT_MEL_BINS + 2u; i++) {
        double mel = low_mel + (high_mel - low_mel) * (double)i / (double)(POKI_STT_MEL_BINS + 1u);
        centers[i] = melToHz(mel);
    }
    for (k = 0; k < POKI_STT_MEL_BINS; k++) {
        double left = centers[k];
        double center = centers[k + 1u];
        double right = centers[k + 2u];
        for (i = 0; i < POKI_STT_FFT_BINS; i++) {
            double freq = (double)i * ((double)POKI_STT_SAMPLE_RATE_HZ / 2.0) /
                          (double)(POKI_STT_FFT_BINS - 1u);
            double w = 0.0;
            if (freq > left && freq <= center) {
                w = (freq - left) / (center - left);
            } else if (freq > center && freq < right) {
                w = (right - freq) / (right - center);
            }
            n->mel[k][i] = (float)w;
        }
    }

    for (i = 0; i < POKI_STT_MFCC_COUNT; i++) {
        double alpha =
            i == 0 ? sqrt(1.0 / (double)POKI_STT_MEL_BINS) : sqrt(2.0 / (double)POKI_STT_MEL_BINS);
        for (k = 0; k < POKI_STT_MEL_BINS; k++) {
            double angle = POKI_STT_PI * (double)i * ((double)k + 0.5) / (double)POKI_STT_MEL_BINS;
            n->dct[i][k] = (float)(alpha * cos(angle));
        }
    }
}

/* =============================================================================
 * MFCC extraction
 * ==========================================================================*/

/* Number of frames for `sample_count` samples (at least one zero-padded). */
static uint32_t frameCount(size_t sample_count) {
    if (sample_count <= POKI_STT_FRAME_LEN) return 1u;
    return 1u + (uint32_t)((sample_count - POKI_STT_FRAME_LEN) / POKI_STT_HOP_LEN);
}

/* Sum of squared raw samples in frame `frame` (zero-padded at the end). */
static double frameEnergy(const int16_t *pcm, size_t sample_count, uint32_t frame) {
    size_t start = (size_t)frame * POKI_STT_HOP_LEN;
    double e = 0.0;
    uint32_t j = 0;

    for (j = 0; j < POKI_STT_FRAME_LEN; j++) {
        size_t idx = start + j;
        double x = idx < sample_count ? (double)pcm[idx] : 0.0;
        e += x * x;
    }
    return e;
}

/* In-place radix-2 forward FFT of n->fft_re / n->fft_im (length 512). */
static void fftForward(sttNative *n) {
    uint32_t len = 2;
    uint32_t i = 0;
    uint32_t j = 0;

    for (i = 0; i < POKI_STT_FFT_LEN; i++) {
        uint32_t r = n->fft_rev[i];
        if (i < r) {
            float tr = n->fft_re[i];
            float ti = n->fft_im[i];
            n->fft_re[i] = n->fft_re[r];
            n->fft_im[i] = n->fft_im[r];
            n->fft_re[r] = tr;
            n->fft_im[r] = ti;
        }
    }
    for (len = 2; len <= POKI_STT_FFT_LEN; len <<= 1) {
        uint32_t half = len >> 1;
        uint32_t step = POKI_STT_FFT_LEN / len;
        for (i = 0; i < POKI_STT_FFT_LEN; i += len) {
            for (j = 0; j < half; j++) {
                uint32_t tw = j * step;
                float wr = n->fft_cos[tw];
                float wi = n->fft_sin[tw];
                float ar = n->fft_re[i + j + half];
                float ai = n->fft_im[i + j + half];
                float tr = ar * wr + ai * wi;
                float ti = ai * wr - ar * wi;
                uint32_t u = i + j;
                float ur = n->fft_re[u];
                float ui = n->fft_im[u];
                n->fft_re[u] = ur + tr;
                n->fft_im[u] = ui + ti;
                n->fft_re[i + j + half] = ur - tr;
                n->fft_im[i + j + half] = ui - ti;
            }
        }
    }
}

/* Compute the 13 MFCCs of one frame into `out`. */
static void computeFrameMfcc(sttNative *n, const int16_t *pcm, size_t sample_count, uint32_t frame,
                             float out[POKI_STT_MFCC_COUNT]) {
    size_t start = (size_t)frame * POKI_STT_HOP_LEN;
    float log_mel[POKI_STT_MEL_BINS];
    uint32_t i = 0;
    uint32_t k = 0;

    memset(n->fft_re, 0, sizeof(n->fft_re));
    memset(n->fft_im, 0, sizeof(n->fft_im));
    for (i = 0; i < POKI_STT_FRAME_LEN; i++) {
        size_t idx = start + i;
        float cur = idx < sample_count ? (float)pcm[idx] : 0.0f;
        float prev = (idx > 0 && idx - 1u < sample_count) ? (float)pcm[idx - 1u] : 0.0f;
        n->fft_re[i] = (cur - POKI_STT_PREEMPHASIS * prev) * n->hann[i];
    }
    fftForward(n);
    for (i = 0; i < POKI_STT_FFT_BINS; i++) {
        n->power[i] = n->fft_re[i] * n->fft_re[i] + n->fft_im[i] * n->fft_im[i];
    }
    for (k = 0; k < POKI_STT_MEL_BINS; k++) {
        float sum = 0.0f;
        for (i = 0; i < POKI_STT_FFT_BINS; i++) {
            sum += n->mel[k][i] * n->power[i];
        }
        log_mel[k] = logf(sum + POKI_STT_LOG_FLOOR);
    }
    for (i = 0; i < POKI_STT_MFCC_COUNT; i++) {
        float c = 0.0f;
        for (k = 0; k < POKI_STT_MEL_BINS; k++) {
            c += n->dct[i][k] * log_mel[k];
        }
        out[i] = c;
    }
}

/* Fill n->features with mean and standard deviation of MFCCs over voiced
 * frames. Returns 1 when audio contained usable energy, 0 for near-silence. */
static int extractFeatures(sttNative *n, const int16_t *pcm, size_t sample_count) {
    uint32_t frames = frameCount(sample_count);
    double max_energy = 0.0;
    double threshold = 0.0;
    uint32_t voiced = 0;
    uint32_t frame = 0;
    uint32_t i = 0;
    double sum[POKI_STT_MFCC_COUNT];
    double sumsq[POKI_STT_MFCC_COUNT];
    double used = 0.0;

    if (frames > POKI_STT_MAX_FRAMES) frames = POKI_STT_MAX_FRAMES;
    for (frame = 0; frame < frames; frame++) {
        double e = frameEnergy(pcm, sample_count, frame);
        n->frame_energy[frame] = e;
        if (e > max_energy) max_energy = e;
    }
    /* Fewer than one LSB of average energy is digital silence. */
    if (max_energy < (double)POKI_STT_FRAME_LEN) {
        memset(n->features, 0, sizeof(n->features));
        return 0;
    }
    threshold = max_energy * 0.01; /* -20 dB relative to the loudest frame. */
    if (threshold < (double)POKI_STT_FRAME_LEN) threshold = (double)POKI_STT_FRAME_LEN;
    for (frame = 0; frame < frames; frame++) {
        if (n->frame_energy[frame] >= threshold) voiced++;
    }
    if (voiced == 0) {
        threshold = 0.0;
        voiced = frames;
    }

    memset(sum, 0, sizeof(sum));
    memset(sumsq, 0, sizeof(sumsq));
    for (frame = 0; frame < frames; frame++) {
        float c[POKI_STT_MFCC_COUNT];
        if (n->frame_energy[frame] < threshold) continue;
        computeFrameMfcc(n, pcm, sample_count, frame, c);
        for (i = 0; i < POKI_STT_MFCC_COUNT; i++) {
            double v = (double)c[i];
            sum[i] += v;
            sumsq[i] += v * v;
        }
        used += 1.0;
    }
    if (used <= 0.0) {
        memset(n->features, 0, sizeof(n->features));
        return 0;
    }
    for (i = 0; i < POKI_STT_MFCC_COUNT; i++) {
        double mean = sum[i] / used;
        double var = sumsq[i] / used - mean * mean;
        if (var < 0.0) var = 0.0;
        n->features[i] = (float)mean;
        n->features[POKI_STT_MFCC_COUNT + i] = (float)sqrt(var);
    }
    return 1;
}

/* =============================================================================
 * MLP inference
 * ==========================================================================*/

/* In-place numerically stable softmax over `len` logits. */
static void softmax(float *v, uint32_t len) {
    uint32_t i = 0;
    float max_v = v[0];
    double sum = 0.0;

    for (i = 1; i < len; i++) {
        if (v[i] > max_v) max_v = v[i];
    }
    for (i = 0; i < len; i++) {
        double e = (double)expf(v[i] - max_v);
        v[i] = (float)e; /* Temporary storage; normalized below. */
        sum += e;
    }
    if (sum <= 0.0) {
        for (i = 0; i < len; i++)
            v[i] = 1.0f / (float)len;
        return;
    }
    for (i = 0; i < len; i++) {
        v[i] = (float)((double)v[i] / sum);
    }
}

/* Run the full network on n->features into n->buf_a, returning argmax index
 * and writing the winning probability to *prob_out. */
static uint32_t infer(sttNative *n, float *prob_out) {
    float *in = n->buf_a;
    float *out = n->buf_b;
    uint32_t layer = 0;
    uint32_t best = 0;
    uint32_t i = 0;
    float best_p = 0.0f;

    memcpy(in, n->features, sizeof(n->features));
    for (layer = 0; layer < n->n_layers; layer++) {
        const sttLayer *ly = &n->layers[layer];
        uint32_t j = 0;
        for (j = 0; j < ly->out_dim; j++) {
            float acc = ly->biases[j];
            const float *row = ly->weights + (size_t)j * (size_t)ly->in_dim;
            for (i = 0; i < ly->in_dim; i++) {
                acc += row[i] * in[i];
            }
            if (ly->activation == POKI_STT_ACT_RELU && acc < 0.0f) acc = 0.0f;
            out[j] = acc;
        }
        if (ly->activation == POKI_STT_ACT_SOFTMAX) softmax(out, ly->out_dim);
        {
            float *tmp = in;
            in = out;
            out = tmp;
        }
    }
    best = 0;
    best_p = in[0];
    for (i = 1; i < n->n_labels; i++) {
        if (in[i] > best_p) {
            best_p = in[i];
            best = i;
        }
    }
    *prob_out = best_p;
    return best;
}

/* =============================================================================
 * Engine vtable implementation
 * ==========================================================================*/

/* Open the native engine: read, validate, and decode the model file. */
static int nativeOpen(pokiStt *stt, const char *model_path, const pokiSttConfig *cfg) {
    sttNative *n = NULL;
    int fd = -1;
    struct stat st;
    unsigned char *buf = NULL;
    size_t size = 0;
    size_t off = 0;
    int rc = POKI_OK;

    (void)cfg;
    if (stt == NULL || model_path == NULL || model_path[0] == '\0') return POKI_EINVAL;
    n = (sttNative *)pokiCalloc(1, sizeof(*n));
    if (n == NULL) return POKI_ENOMEM;
    stt->impl = n;

    fd = open(model_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) return POKI_ENOTFOUND;
        return errno == ELOOP ? POKI_EINVAL : POKI_EIO;
    }
    if (fstat(fd, &st) != 0) {
        rc = POKI_EIO;
        goto cleanup;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size > POKI_STT_MODEL_MAX_BYTES) {
        rc = POKI_EPARSE;
        goto cleanup;
    }
    size = (size_t)st.st_size;
    if (size == 0) {
        rc = POKI_EPARSE;
        goto cleanup;
    }
    buf = (unsigned char *)pokiMalloc(size);
    if (buf == NULL) {
        rc = POKI_ENOMEM;
        goto cleanup;
    }
    while (off < size) {
        ssize_t got = read(fd, buf + off, size - off);
        if (got < 0) {
            if (errno == EINTR) continue;
            rc = POKI_EIO;
            goto cleanup;
        }
        if (got == 0) {
            rc = POKI_EIO;
            goto cleanup;
        }
        off += (size_t)got;
    }
    rc = parseModel(n, buf, size);
    if (rc == POKI_OK) initTables(n);

cleanup:
    pokiFree(buf);
    if (fd >= 0) close(fd);
    return rc;
}

/* Close the native engine and free every owned allocation. */
static void nativeClose(pokiStt *stt) {
    sttNative *n = NULL;

    if (stt == NULL || stt->impl == NULL) return;
    n = (sttNative *)stt->impl;
    nativeStateFree(n);
    pokiFree(n);
    stt->impl = NULL;
}

/* Transcribe one canonical PCM utterance. */
static int nativeTranscribe(pokiStt *stt, const int16_t *pcm, size_t sample_count, char *text_out,
                            size_t text_size, int *confidence) {
    sttNative *n = NULL;
    uint32_t idx = 0;
    float prob = 0.0f;
    int conf = 0;

    if (stt == NULL || stt->impl == NULL || pcm == NULL || sample_count == 0 ||
        sample_count > POKI_STT_MAX_SAMPLES || text_out == NULL || text_size == 0)
        return POKI_EINVAL;
    if (confidence != NULL) *confidence = 0;
    text_out[0] = '\0';
    n = (sttNative *)stt->impl;

    if (!extractFeatures(n, pcm, sample_count)) return POKI_OK;
    idx = infer(n, &prob);
    conf = (int)(prob * 100.0f + 0.5f);
    if (conf < 0) conf = 0;
    if (conf > 100) conf = 100;
    if (confidence != NULL) *confidence = conf;
    if (conf < stt->cfg.min_confidence) return POKI_OK;
    if (strlen(n->labels[idx]) + 1u > text_size) return POKI_EFULL;
    snprintf(text_out, text_size, "%s", n->labels[idx]);
    return POKI_OK;
}

/* Native engine vtable exported to the registry in poki_stt.c. */
const pokiSttEngineOps pokiSttNativeOps = {
    "native", /* name */
    nativeOpen,
    nativeClose,
    nativeTranscribe,
};
