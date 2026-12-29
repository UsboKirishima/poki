# Speech-to-text engines

`poki` ships a dependency-free speech-to-text engine implemented from scratch
in C (`poki_stt_native.c`). It runs fully offline, performs no network I/O,
and uses no external ML or FFT library. When built with `WITH_WHISPER=1` it
also offers an optional `whisper` engine wrapping a local `whisper.cpp` GGML
model for open-vocabulary transcription. This document is the contract for
both engines, the native model file format, the front ends, and the trainer.

> **Scope of the native engine.** The native backend is a fixed-vocabulary
> utterance classifier: it maps one captured utterance (for example a command
> or short phrase) to one label from a model's label set. It is not a
> dictation/open-vocabulary sequence model and does not emit timestamps. For
> free-form dictation use the optional Whisper engine below. The engine API is
> vtable-based (`poki_stt_internal.h`) so engines can be added without
> changing `poki listen` or the daemon.

## Native signal path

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

### Native front-end details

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

## Native model file format (version 1)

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

## Optional Whisper engine

Build with `WITH_WHISPER=1` to compile `poki_stt_whisper.c`, the only file
that includes `whisper.h`. It transcribes canonical 16 kHz mono S16LE PCM with
a local GGML Whisper model using greedy decoding, no translation, no context
carry-over, and timestamps disabled. The engine is compiled out of the default
build, so the core remains dependency-free.

### Setup

`scripts/setup-whisper.sh` fetches and builds the pinned `whisper.cpp`
`v1.9.6` source archive into `build/whisper/` (ignored by Git). It verifies
the archive before extraction:

| Item | Pinned value |
|---|---|
| Source archive | `https://github.com/ggerganov/whisper.cpp/archive/refs/tags/v1.9.6.tar.gz` |
| SHA-256 | `7ab15dc88022d2425ad94dcffd8abbf1b6d7018089b4e48d6b40780738e0b445` |
| Output | `build/whisper/include/`, `build/whisper/lib/*.a` |

Then download one small free model with `scripts/fetch-stt-model.sh` and build:

```sh
./scripts/setup-whisper.sh
./scripts/fetch-stt-model.sh tiny
make WITH_WHISPER=1
make WITH_WHISPER=1 test
```

Without an output path the model downloader writes under
`$XDG_DATA_HOME/poki/models/` (fallback `~/.local/share/poki/models/`). It
checks the pinned SHA-256 before moving a model into place and refuses any
mismatch, including an existing file with the wrong digest. Model files are
never committed.

| Name | File | Size (bytes) | SHA-256 |
|---|---|---|---|
| `tiny` | `ggml-tiny-q5_1.bin` | 32152673 | `818710568da3ca15689e31a743197b520007872ff9576237bda97bd1b469c3d7` |
| `tiny.en` | `ggml-tiny.en-q5_1.bin` | 32166155 | `c77c5766f1cef09b6b7d47f21b546cbddd4157886b3b5d6d4f709e91e66c7c2b` |
| `base` | `ggml-base-q5_1.bin` | 59707625 | `422f1ae452ade6f30a004d7e5c6a43195e4433bc370bf23fac9cc591f01a8898` |

Configure the engine and model in `poki.conf`:

```conf
stt.engine whisper
stt.model /home/user/.local/share/poki/models/ggml-tiny-q5_1.bin
stt.language auto
stt.min_confidence 50
```

`stt.engine auto` (the default) tries `whisper` first when compiled in and
falls back to `native` if the model is not a GGML Whisper file. An explicit
`stt.engine whisper` rejects non-Whisper models.

### Model safety and behavior

- Model files are opened with `O_NOFOLLOW`, must be regular files, and are
  bounded to 16 bytes..1 GiB. The GGML little-endian magic is checked and the
  loader tracks exact sequential reads, truncation, trailing data, and I/O
  errors before accepting a context. Files outside those bounds or malformed
  models return `POKI_EPARSE` (or `POKI_EIO` on read failure).
- `stt.language` is `auto` (default) or a two-letter lowercase ISO-639-1 code
  such as `en`, `it`, `de`. A fixed language skips auto-detection. `auto`
  means Whisper detects the language for multilingual models. Single-language
  `.en` models accept only `auto` or `en`.
- Utterances below `-52 dBFS` RMS (including digital silence) return an empty
  transcript with confidence `0` without invoking Whisper, preventing
  hallucinations on room hiss and quiet tails. Punctuation-only output is also
  discarded.
- When `stt.language` is fixed to `it` or `en`, Whisper receives a static
  vocabulary prompt built from the deterministic command phrases. This biases
  token probabilities toward the assistant's grammar (for example `Poki` and
  `Che ore sono?` instead of `Boki` and `Chiore sono`) without any network
  access or constrained decoding. `auto` uses no prompt so language detection
  stays unbiased.
- Confidence is the mean probability of non-special text tokens, rounded to
  `0..100`. Below `stt.min_confidence`, `text` is empty while the raw
  confidence is still reported.
- Transcript text is sanitized into valid UTF-8: whitespace is collapsed to
  single spaces, surrounding whitespace is trimmed, segments are joined with
  one space, and C0/C1/DEL control characters and invalid UTF-8 bytes are
  dropped.
- `whisper.cpp` and `ggml` logging is redirected to a no-op logger, and no
  model data, audio, or transcript is logged at the default level. Audio is
  processed in memory and never written to disk.
- The optional build links static `libwhisper.a`, `libggml*.a`, and the C++
  runtime (`-lstdc++ -ldl`). It uses CPU inference (`use_gpu = false`).
- `whisper_full()` allocates its internal decoding buffers during
  transcription. Like the native engine, Whisper runs on the daemon's worker
  thread (`pokiWorker`), never on the audio callback or the main event loop.

## API summary

Public API in `poki_stt.h`:

- `pokiSttConfigInit()` — defaults (`min_confidence = 50`,
  `language = "auto"`).
- `pokiSttLanguageValid(language)` — `1` for `"auto"` or two lowercase
  ASCII letters, `0` otherwise (including `NULL` and empty strings).
- `pokiSttEngineAvailable(name)` — `"auto"` plus each compiled engine:
  `"native"` always, `"whisper"` when built with `WITH_WHISPER=1`.
- `pokiSttCreate(engine, model_path, cfg, &stt)` — `engine` is an engine name
  or NULL/`"auto"` (try compiled engines in preference order: `whisper`,
  then `native`; a format mismatch `POKI_EPARSE` falls through). `cfg` may be
  NULL for defaults; empty `language` becomes `"auto"`; `min_confidence` is
  clamped to `0..100`; invalid language is rejected before opening the model.
- `pokiSttTranscribe(stt, pcm, samples, text, text_size, &confidence)` —
  validates arguments, returns `POKI_OK`, `POKI_EINVAL`, `POKI_EFULL`, or
  `POKI_EIO`. Below `min_confidence`, `text` is empty and raw confidence is
  still reported. Digital silence returns empty text and confidence `0`.
- `pokiSttEngineName(stt)` — active engine id or `"none"`.
- `pokiSttFree(stt)` — safe on `NULL`.

`pokiSttTranscribe()` is not real-time safe; it belongs on the worker thread,
never in the audio callback or the main event loop. The daemon copies the
utterance and queues it to `pokiWorker` after VAD ends the utterance, then
applies the transcript on the main thread.

## Daemon and CLI integration

Config keys (documented in `poki.conf.example`):

| Key | Default | Meaning |
|---|---|---|
| `stt.engine` | `auto` | `auto`, `native`, or `whisper` (when compiled). Unknown or unavailable values fail startup. |
| `stt.model` | empty | Model path. Empty disables STT and utterance buffering. |
| `stt.language` | `auto` | `auto` or a two-letter lowercase ISO-639-1 code. Invalid values fail startup. Native ignores it. |
| `stt.min_confidence` | `50` | Minimum percent to emit text (`0..100`). |

When `stt.model` is set, an active listen session enables the capture
pipeline's utterance buffer (up to 60 s of canonical 16 kHz mono PCM). On
`result=speech`, the daemon transcribes the collected audio before releasing
the capture object. The model is loaded lazily on first use and kept for the
daemon lifetime. A model/load failure is logged at WARN without the transcript
and reported as `stt=error`.

With `wake.enabled yes` (default), a configured model also arms a continuous
wake capture after startup and after each command. Each captured utterance is
transcribed locally; the transcript is matched against `wake.word` (optional
greeting prefixes and a token boundary). For the default `poki`, common Whisper
spellings such as `pochi`, `pokey`, `boki`, and `bochi` are accepted as the
whole first token so local pronunciation variance does not disable activation.
A trailing phrase runs immediately as a command; a bare wake word starts a
bounded follow-up capture (`wake.command_timeout_ms`). `poki listen` remains
available for push-to-talk.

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

- Streaming/sequence models for lower-latency dictation.
- Config-time model checksum pinning and `poki doctor` model checks.
- Additional engines registered through the same vtable.
