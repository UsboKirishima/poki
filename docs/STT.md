# Native speech-to-text engine

`poki` ships a dependency-free speech-to-text engine implemented from scratch
in C (`poki_stt_native.c`). It runs fully offline, performs no network I/O,
and uses no external ML or FFT library. This document is the contract for the
engine, the model file format, the front end, and the trainer.

> **Scope of the current engine.** The native backend is a fixed-vocabulary
> utterance classifier: it maps one captured utterance (for example a command
> or short phrase) to one label from a model's label set. It is not a
> dictation/open-vocabulary sequence model and does not emit timestamps. The
> engine API is vtable-based (`poki_stt_internal.h`) so other engines can be
> added later without changing `poki listen` or the daemon.

## Signal path

```text
16 kHz mono S16LE PCM (1..960000 samples)
        |
        |  per 25 ms frame / 10 ms hop
        v
pre-emphasis 0.97 -> Hann window -> 512-pt radix-2 FFT
        |
        v
power spectrum (257 bins) -> 26 triangular mel filters (0..8 kHz)
        |
        v
log -> orthonormal DCT-II -> 13 MFCCs
        |
        |  keep frames within 20 dB of the loudest frame
        v
mean and std of each MFCC -> 26 input features
        |
        v
MLP (linear / ReLU hidden layers, softmax output)
        |
        v
best label + confidence percent
```

### Front-end details

- Frame length: 400 samples (25 ms); hop: 160 samples (10 ms).
- Frames are zero-padded at the end if the utterance is shorter than 25 ms.
- Samples below one LSB average energy (digital silence) produce an empty
  transcript with confidence `0`.
- Voice-frame gating keeps frames whose raw energy is at least 20 dB below
  the loudest frame. If no frame passes, all frames are used.
- The 13 MFCCs are orthonormal DCT-II coefficients of 26 log-mel energies;
  mel spacing uses the O'Shaughnessy formula.
- Features are ordered as `mean(c0..c12)` followed by `std(c0..c12)`, exactly
  26 values.
- The FFT size and mel filterbank are fixed for model format version 1.

## Model file format (version 1)

All multi-byte integers and IEEE-754 floats are little-endian. There is no
padding and no trailing data. The maximum file size is 16 MiB.

```text
offset  size              field
------  ----------------  ----------------------------------------------
0       8                 magic "POKISTT1"
8       4                 version (u32) = 1
12      4                 feature_dim (u32) = 26
16      4                 label_count (u32), 1..128
20      4                 layer_count (u32), 1..8
24      12 * layer_count  layer descriptors, in order:
                            in_dim (u32), 1..2048
                            out_dim (u32), 1..2048
                            activation (u32): 0=linear, 1=ReLU, 2=softmax
...     ...               labels, for each label:
                            byte_len (u16), 1..127
                            UTF-8 bytes (no control code points)
...     ...               for each layer in order:
                            biases[out_dim]        float32 LE
                            weights[out_dim][in_dim] float32 LE, row-major
```

Validation rules enforced by the loader before any inference:

- File opened with `O_NOFOLLOW`; must be a regular file, at most 16 MiB.
- Magic, version, feature dimension, layer/label counts must match.
- Layers must form a contiguous chain: first `in_dim == 26`, each next
  `in_dim` equals the previous `out_dim`, and the final `out_dim` equals
  `label_count`.
- The last layer must be `softmax`; softmax is rejected in hidden layers.
- Labels must be non-empty valid UTF-8 with no ASCII/C1 control characters,
  so a model cannot inject lines or terminal escapes into logs or IPC.
- Every bias and weight must be finite (NaN/Inf rejected).
- The file must be consumed exactly; truncation and trailing bytes fail.

All parsing fails closed with `POKI_EPARSE` (or `POKI_ENOMEM`/`POKI_EIO`) and
leaves no engine handle. Model loading allocates everything up front;
transcription performs no allocation, no I/O, and no locking.

## API summary

Public API in `poki_stt.h`:

- `pokiSttConfigInit()` — defaults (`min_confidence = 50`).
- `pokiSttEngineAvailable(name)` — `"native"` and `"auto"` are available.
- `pokiSttCreate(engine, model_path, cfg, &stt)` — `engine` NULL/`"auto"`
  selects `"native"`. `min_confidence` is clamped to `0..100`.
- `pokiSttTranscribe(stt, pcm, samples, text, text_size, &confidence)` —
  validates arguments, returns `POKI_OK`, `POKI_EINVAL`, or `POKI_EFULL`.
  Below `min_confidence`, `text` is empty and raw confidence is still
  reported. Digital silence returns empty text and confidence `0`.
- `pokiSttEngineName(stt)` — active engine id or `"none"`.
- `pokiSttFree(stt)` — safe on `NULL`.

`pokiSttTranscribe()` is not real-time safe; it belongs on the main/worker
thread, never in the audio callback. The daemon currently runs it on the main
loop after VAD ends the utterance.

## Daemon and CLI integration

Config keys (documented in `poki.conf.example`):

| Key | Default | Meaning |
|---|---|---|
| `stt.engine` | `native` | Compiled engine name. Unknown values fail startup. |
| `stt.model` | empty | Model path. Empty disables STT and utterance buffering. |
| `stt.min_confidence` | `50` | Minimum percent to emit text (`0..100`). |

When `stt.model` is set, an active listen session enables the capture
pipeline's utterance buffer (up to 60 s of canonical 16 kHz mono PCM). On
`result=speech`, the daemon transcribes the collected audio before releasing
the capture object. The model is loaded lazily on first use and kept for the
daemon lifetime. A model/load failure is logged at WARN without the transcript
and reported as `stt=error`.

`poki listen` status replies extend the existing fields with:

```text
utterance_samples=<n> utterance_truncated=<0|1> stt=<state> confidence=<0..100> text=<transcript>
```

`stt` is one of `disabled`, `pending`, `skipped`, `ok`, or `error`. `text=` is
always the last field; clients must not interpret tokens inside it as protocol
state. `poki listen --json` emits a properly escaped `"text"` field in addition
to `"response"`.

Privacy: transcripts are never written to disk and never logged at the default
INFO level. `pokiLogDebug("stt", ...)` emits the transcript only when debug
logging is explicitly enabled. Audio is processed in memory and discarded when
the session ends.

## Training a model offline

`tools/poki_stt_train.py` is a standard-library-only Python 3 trainer that
mirrors the C front end and writes version 1 model files.

Dataset layout: one subdirectory per label, each containing mono 16 kHz
16-bit PCM WAV files:

```text
data/
  lights on/  one.wav two.wav ...
  lights off/ one.wav two.wav ...
```

Train and use:

```sh
tools/poki_stt_train.py --data data/ --out commands.pokistt \
    --hidden 64,32 --epochs 200 --lr 0.05 --batch 16 --seed 1
```

The trainer standardizes features for optimization and folds that
standardization into the first layer's weights and biases, so the C runtime
needs no extra statistics. Training is deterministic for a given seed and
sorted dataset order, runs entirely locally, and requires no network or
third-party packages. More data and a larger label set improve accuracy;
silence and out-of-vocabulary audio are rejected by `stt.min_confidence`
rather than guessed.

## Planned extensions

- Streaming/sequence models (CTC) for open-vocabulary dictation.
- Optional model checksum pinning in config / `poki doctor`.
- Additional engines registered through the same vtable.
