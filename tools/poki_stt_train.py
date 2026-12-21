#!/usr/bin/env python3
"""Train a small native poki STT model from labeled WAV recordings.

SPDX-License-Identifier: <LICENSE>

This tool is intentionally dependency-free (Python 3 standard library only)
and mirrors the C front end in poki_stt_native.c: 25 ms / 10 ms frames,
pre-emphasis 0.97, Hann window, 512-point FFT, 26 mel filters, log, 13
orthonormal DCT-II MFCCs, voice-frame gating (-20 dB below peak), then mean
and standard deviation of each MFCC (26 features).

Dataset layout:

    data/
      yes/ sample1.wav sample2.wav ...
      no/  sample1.wav ...

Each subdirectory name is a label. Audio files must be mono, 16 kHz,
signed 16-bit PCM WAV. Output is a version 1 model file understood by the
native engine (see docs/STT.md). Training is deterministic for a given
--seed and dataset order.

The first layer is trained on standardized features; before saving, the
standardization is folded into that layer's weights and biases so the C
inference path needs no extra state.
"""

import argparse
import array
import cmath
import math
import os
import random
import struct
import sys
import wave

SAMPLE_RATE = 16000
FRAME_LEN = 400
HOP_LEN = 160
FFT_LEN = 512
FFT_BINS = FFT_LEN // 2 + 1
MEL_BINS = 26
MFCC_COUNT = 13
FEATURE_DIM = MFCC_COUNT * 2
MAX_SAMPLES = 60 * SAMPLE_RATE
MAX_LABELS = 128
LABEL_MAX = 128
MAX_LAYERS = 8
MAX_DIM = 2048
LOG_FLOOR = 1e-10
MAGIC = b"POKISTT1"


def hz_to_mel(hz):
    return 2595.0 * math.log10(1.0 + hz / 700.0)


def mel_to_hz(mel):
    return 700.0 * (10.0 ** (mel / 2595.0) - 1.0)


def build_tables():
    """Build the same deterministic tables as initTables() in C."""
    hann = [
        0.5 * (1.0 - math.cos(2.0 * math.pi * i / (FRAME_LEN - 1)))
        for i in range(FRAME_LEN)
    ]
    roots = [
        cmath.exp(-2j * math.pi * k / FFT_LEN) for k in range(FFT_LEN // 2)
    ]
    low_mel = hz_to_mel(0.0)
    high_mel = hz_to_mel(SAMPLE_RATE / 2.0)
    centers = [
        mel_to_hz(low_mel + (high_mel - low_mel) * i / (MEL_BINS + 1))
        for i in range(MEL_BINS + 2)
    ]
    mel = []
    for k in range(MEL_BINS):
        left, center, right = centers[k], centers[k + 1], centers[k + 2]
        filt = []
        for b in range(FFT_BINS):
            freq = b * (SAMPLE_RATE / 2.0) / (FFT_BINS - 1)
            w = 0.0
            if left < freq <= center:
                w = (freq - left) / (center - left)
            elif center < freq < right:
                w = (right - freq) / (right - center)
            if w != 0.0:
                filt.append((b, w))
        mel.append(filt)
    dct = []
    for i in range(MFCC_COUNT):
        alpha = math.sqrt(1.0 / MEL_BINS if i == 0 else 2.0 / MEL_BINS)
        dct.append([
            alpha * math.cos(math.pi * i * (k + 0.5) / MEL_BINS)
            for k in range(MEL_BINS)
        ])
    return hann, roots, mel, dct


TABLES = build_tables()
HANN, ROOTS, MEL, DCT = TABLES


def fft_forward(values):
    """Iterative radix-2 forward FFT (list of complex, length 512)."""
    n = FFT_LEN
    data = list(values)
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while j & bit:
            j ^= bit
            bit >>= 1
        j ^= bit
        if i < j:
            data[i], data[j] = data[j], data[i]
    length = 2
    while length <= n:
        half = length >> 1
        step = n // length
        for start in range(0, n, length):
            for k in range(half):
                w = ROOTS[k * step]
                a = data[start + k]
                b = data[start + k + half] * w
                data[start + k] = a + b
                data[start + k + half] = a - b
        length <<= 1
    return data


def frame_energy(samples, frame):
    start = frame * HOP_LEN
    total = 0.0
    end = min(start + FRAME_LEN, len(samples))
    for i in range(start, end):
        x = float(samples[i])
        total += x * x
    return total


def frame_mfcc(samples, frame):
    start = frame * HOP_LEN
    n = len(samples)
    buf = [0j] * FFT_LEN
    for i in range(FRAME_LEN):
        idx = start + i
        cur = float(samples[idx]) if idx < n else 0.0
        prev = float(samples[idx - 1]) if 0 < idx <= n else 0.0
        buf[i] = complex((cur - 0.97 * prev) * HANN[i], 0.0)
    spec = fft_forward(buf)
    power = [(spec[b].real * spec[b].real + spec[b].imag * spec[b].imag)
             for b in range(FFT_BINS)]
    log_mel = []
    for filt in MEL:
        total = 0.0
        for b, w in filt:
            total += w * power[b]
        log_mel.append(math.log(total + LOG_FLOOR))
    out = []
    for row in DCT:
        out.append(sum(row[k] * log_mel[k] for k in range(MEL_BINS)))
    return out


def extract_features(samples):
    """Return the 26-dim feature vector for one utterance."""
    if len(samples) <= FRAME_LEN:
        frames = 1
    else:
        frames = 1 + (len(samples) - FRAME_LEN) // HOP_LEN
    energies = [frame_energy(samples, f) for f in range(frames)]
    max_energy = max(energies)
    if max_energy < float(FRAME_LEN):
        return [0.0] * FEATURE_DIM
    threshold = max(max_energy * 0.01, float(FRAME_LEN))
    voiced = sum(1 for e in energies if e >= threshold)
    if voiced == 0:
        threshold = 0.0
    sums = [0.0] * MFCC_COUNT
    sumsq = [0.0] * MFCC_COUNT
    used = 0.0
    for frame in range(frames):
        if energies[frame] < threshold:
            continue
        c = frame_mfcc(samples, frame)
        for i in range(MFCC_COUNT):
            sums[i] += c[i]
            sumsq[i] += c[i] * c[i]
        used += 1.0
    if used <= 0.0:
        return [0.0] * FEATURE_DIM
    feats = []
    for i in range(MFCC_COUNT):
        mean = sums[i] / used
        feats.append(mean)
    for i in range(MFCC_COUNT):
        mean = sums[i] / used
        var = sumsq[i] / used - mean * mean
        feats.append(math.sqrt(var if var > 0.0 else 0.0))
    return feats


def read_wav(path):
    """Read a canonical mono 16 kHz S16LE WAV; returns list[int]."""
    try:
        with wave.open(path, "rb") as w:
            channels = w.getnchannels()
            width = w.getsampwidth()
            rate = w.getframerate()
            count = w.getnframes()
            raw = w.readframes(count)
    except (wave.Error, OSError) as exc:
        raise SystemExit(f"cannot read {path}: {exc}")
    if channels != 1 or width != 2 or rate != SAMPLE_RATE:
        raise SystemExit(
            f"{path}: expected mono 16 kHz S16LE WAV, got {channels} ch, "
            f"{width * 8}-bit, {rate} Hz"
        )
    expected = count * 2
    if len(raw) != expected:
        raise SystemExit(f"{path}: truncated WAV data")
    samples = array.array("h")
    samples.frombytes(raw)
    if sys.byteorder != "little":
        samples.byteswap()
    if count < 1 or count > MAX_SAMPLES:
        raise SystemExit(f"{path}: sample count {count} outside 1..{MAX_SAMPLES}")
    return list(samples)


def valid_label(label):
    encoded = label.encode("utf-8")
    if not encoded or len(encoded) >= LABEL_MAX:
        return None
    for ch in label:
        cp = ord(ch)
        if cp < 0x20 or cp == 0x7F or 0x80 <= cp < 0xA0:
            return None
    return encoded


def load_dataset(root):
    """Load label subdirectories and their WAV features."""
    if not os.path.isdir(root):
        raise SystemExit(f"dataset directory not found: {root}")
    labels = []
    items = []  # (label_index, features)
    for name in sorted(os.listdir(root)):
        path = os.path.join(root, name)
        if not os.path.isdir(path):
            continue
        if valid_label(name) is None:
            raise SystemExit(f"invalid label directory name: {name!r}")
        wavs = sorted(f for f in os.listdir(path) if f.lower().endswith(".wav"))
        if not wavs:
            raise SystemExit(f"label directory has no WAV files: {path}")
        idx = len(labels)
        labels.append(name)
        if len(labels) > MAX_LABELS:
            raise SystemExit(f"too many labels (max {MAX_LABELS})")
        for wav in wavs:
            full = os.path.join(path, wav)
            print(f"features: {full}", file=sys.stderr)
            items.append((idx, extract_features(read_wav(full))))
    if not labels:
        raise SystemExit(f"no label subdirectories found in {root}")
    return labels, items


def standardize_stats(items):
    n = len(items)
    mean = [0.0] * FEATURE_DIM
    for _, feats in items:
        for i in range(FEATURE_DIM):
            mean[i] += feats[i]
    mean = [v / n for v in mean]
    var = [0.0] * FEATURE_DIM
    for _, feats in items:
        for i in range(FEATURE_DIM):
            d = feats[i] - mean[i]
            var[i] += d * d
    scale = [math.sqrt(v / n) + 1e-6 for v in var]
    return mean, scale


class Model:
    def __init__(self, dims, rng):
        self.dims = dims
        self.weights = []
        self.biases = []
        self.acts = []
        for layer in range(len(dims) - 1):
            fan_in = dims[layer]
            fan_out = dims[layer + 1]
            is_output = layer == len(dims) - 2
            fan = fan_in if is_output else max(1, fan_in)
            std = math.sqrt(1.0 / fan) if is_output else math.sqrt(2.0 / fan_in)
            self.weights.append([
                [rng.gauss(0.0, std) for _ in range(fan_in)]
                for _ in range(fan_out)
            ])
            self.biases.append([0.0] * fan_out)
            self.acts.append(2 if is_output else 1)
        # Momentum buffers.
        self.vw = [[[0.0] * len(row) for row in layer] for layer in self.weights]
        self.vb = [[0.0] * len(layer) for layer in self.biases]

    def forward(self, x):
        activations = [x]
        pre = []
        a = x
        for layer, (w, b, act) in enumerate(zip(self.weights, self.biases, self.acts)):
            z = [b[j] + sum(w[j][i] * a[i] for i in range(len(a)))
                 for j in range(len(b))]
            if act == 1:
                z = [v if v > 0.0 else 0.0 for v in z]
            elif act == 2:
                m = max(z)
                exps = [math.exp(v - m) for v in z]
                total = sum(exps)
                z = [v / total for v in exps]
            pre.append(z)
            activations.append(z)
            a = z
        return activations

    def accumulate(self, x, label, gw, gb):
        acts = self.forward(x)
        probs = acts[-1]
        loss = -math.log(max(probs[label], 1e-12))
        delta = list(probs)
        delta[label] -= 1.0
        correct = 1 if max(range(len(probs)), key=probs.__getitem__) == label else 0
        for layer in range(len(self.weights) - 1, -1, -1):
            a_prev = acts[layer]
            w = self.weights[layer]
            for j in range(len(w)):
                d = delta[j]
                gb[layer][j] += d
                row = gw[layer][j]
                for i in range(len(a_prev)):
                    row[i] += d * a_prev[i]
            if layer > 0:
                prev_delta = [0.0] * len(a_prev)
                for j in range(len(w)):
                    d = delta[j]
                    row = w[j]
                    for i in range(len(a_prev)):
                        prev_delta[i] += d * row[i]
                pre_prev = acts[layer]
                delta = [prev_delta[i] if pre_prev[i] > 0.0 else 0.0
                         for i in range(len(prev_delta))]
        return loss, correct

    def step(self, gw, gb, lr, momentum, batch):
        for layer in range(len(self.weights)):
            for j in range(len(self.weights[layer])):
                g = gw[layer][j]
                v = self.vw[layer][j]
                for i in range(len(g)):
                    v[i] = momentum * v[i] - lr * (g[i] / batch)
                    self.weights[layer][j][i] += v[i]
                gbias = gb[layer][j] / batch
                vb = self.vb[layer][j]
                vb = momentum * vb - lr * gbias
                self.vb[layer][j] = vb
                self.biases[layer][j] += vb


def train(model, items, labels, epochs, lr, seed, batch_size):
    rng = random.Random(seed)
    count = len(items)
    for epoch in range(epochs):
        order = list(range(count))
        rng.shuffle(order)
        total_loss = 0.0
        correct = 0
        for start in range(0, count, batch_size):
            idxs = order[start:start + batch_size]
            gw = [[[0.0] * len(row) for row in layer] for layer in model.weights]
            gb = [[0.0] * len(layer) for layer in model.biases]
            for idx in idxs:
                label, x = items[idx]
                loss, ok = model.accumulate(x, label, gw, gb)
                total_loss += loss
                correct += ok
            model.step(gw, gb, lr, 0.9, len(idxs))
        if epoch == 0 or (epoch + 1) % max(1, epochs // 10) == 0 or epoch == epochs - 1:
            print(
                f"epoch {epoch + 1:4d}/{epochs} loss={total_loss / count:.4f} "
                f"acc={100.0 * correct / count:.1f}% ({len(labels)} labels)",
                file=sys.stderr,
            )


def fold_standardization(model, mean, scale):
    """Fold input standardization into the first affine layer."""
    w = model.weights[0]
    b = model.biases[0]
    for j in range(len(w)):
        shift = 0.0
        for i in range(len(w[j])):
            factor = w[j][i] / scale[i]
            shift += factor * mean[i]
            w[j][i] = factor
        b[j] -= shift


def save_model(path, labels, model):
    parts = [MAGIC, struct.pack("<IIII", 1, FEATURE_DIM, len(labels), len(model.dims) - 1)]
    for layer in range(len(model.dims) - 1):
        parts.append(struct.pack(
            "<III", model.dims[layer], model.dims[layer + 1], model.acts[layer]
        ))
    for label in labels:
        encoded = label.encode("utf-8")
        parts.append(struct.pack("<H", len(encoded)))
        parts.append(encoded)
    for w, b in zip(model.weights, model.biases):
        for value in b:
            if not math.isfinite(value):
                raise SystemExit("non-finite bias after training")
            parts.append(struct.pack("<f", value))
        for row in w:
            for value in row:
                if not math.isfinite(value):
                    raise SystemExit("non-finite weight after training")
                parts.append(struct.pack("<f", value))
    data = b"".join(parts)
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)
    return len(data)


def parse_args(argv):
    p = argparse.ArgumentParser(
        description="Train a native poki STT model from labeled mono 16 kHz WAV files."
    )
    p.add_argument("--data", required=True, help="dataset root with one subdirectory per label")
    p.add_argument("--out", required=True, help="output model file")
    p.add_argument("--hidden", default="64,32", help="comma-separated hidden layer sizes")
    p.add_argument("--epochs", type=int, default=200)
    p.add_argument("--lr", type=float, default=0.05)
    p.add_argument("--batch", type=int, default=16)
    p.add_argument("--seed", type=int, default=1)
    args = p.parse_args(argv)
    if args.epochs < 1 or args.epochs > 100000:
        p.error("--epochs must be in 1..100000")
    if not (0.0 < args.lr <= 10.0):
        p.error("--lr must be in (0, 10]")
    if args.batch < 1:
        p.error("--batch must be >= 1")
    hidden = []
    if args.hidden.strip():
        for part in args.hidden.split(","):
            try:
                dim = int(part)
            except ValueError:
                p.error("--hidden must be comma-separated integers")
            if dim < 1 or dim > MAX_DIM:
                p.error(f"hidden dimensions must be in 1..{MAX_DIM}")
            hidden.append(dim)
    if len(hidden) + 2 > MAX_LAYERS + 1:
        p.error(f"too many layers (max hidden {MAX_LAYERS - 1})")
    args.hidden_dims = hidden
    return args


def main(argv):
    args = parse_args(argv)
    labels, raw_items = load_dataset(args.data)
    mean, scale = standardize_stats(raw_items)
    items = [
        (label, [(feats[i] - mean[i]) / scale[i] for i in range(FEATURE_DIM)])
        for label, feats in raw_items
    ]
    dims = [FEATURE_DIM] + args.hidden_dims + [len(labels)]
    rng = random.Random(args.seed)
    model = Model(dims, rng)
    train(model, items, labels, args.epochs, args.lr, args.seed, args.batch)
    fold_standardization(model, mean, scale)
    parent = os.path.dirname(os.path.abspath(args.out))
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    size = save_model(args.out, labels, model)
    print(f"wrote {args.out} ({size} bytes, {len(labels)} labels, dims={dims})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
