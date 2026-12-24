# poki

`poki` is an offline-first voice assistant for Linux, written in C.

> **Status:** early development (audio capture, VAD, credential storage, and
> experimental native and optional Whisper speech-to-text engines). Wake word,
> intent matching, actions, and text-to-speech are **Planned** and not
> implemented yet.

## Why poki / philosophy

- **Offline-first.** Audio is processed locally. No cloud, no telemetry.
- **Private by construction.** Spoken input is untrusted data, never code.
- **Simple, readable C.** Small modules, heavy comments, Redis/miniaudio style.
- **Fast and light.** Low idle CPU, low latency, small memory footprint.
- **Portable.** Intended to work across mainstream Linux distros (glibc/musl).

## Features

- **Planned:** wake word activation.
- **Experimental (Phase 2):** push-to-talk capture with `poki listen`, an
  energy-based VAD with adaptive noise floor and hangover, a deterministic
  `fake` file backend for hermetic tests, and an optional ALSA backend.
- **Experimental (auth):** `poki_auth`/`poki_provider` store provider API
  keys in a dedicated `0600` credentials file and resolve auth headers for
  OpenAI, Claude (Anthropic), Gemini, DeepSeek, Grok (xAI), and local
  OpenAI-compatible LLM servers. Managed with `poki auth list|set|remove|path`;
  cloud requests remain opt-in and are not implemented yet.
- **Experimental (speech-to-text):** a from-scratch, offline `native` engine
  (`poki_stt`) with a 16 kHz MFCC front end (pre-emphasis, Hann window,
  512-point FFT, 26 mel filters, DCT-II) and a small validated MLP model
  runtime. Models are trained locally with the dependency-free
  `tools/poki_stt_train.py`. The native engine is a fixed-vocabulary utterance
  classifier, not open-vocabulary dictation.
- **Experimental (Whisper STT):** an optional `whisper` engine built with
  `WITH_WHISPER=1` wraps a local `whisper.cpp` GGML model (for example the
  free multilingual `ggml-tiny-q5_1.bin`, about 30.7 MiB) for open-vocabulary
  dictation with language selection or auto-detection. Model files are not
  committed; `scripts/fetch-stt-model.sh` verifies a pinned SHA-256 before
  installing one. See `docs/STT.md`.
- **Planned:** text-to-speech.
- **Planned:** deterministic intent matching and action dispatch.
- **Phase 1 runtime core:** `libpoki` static library, `pokid` daemon (startup
  hardening, config loading, `IDLE`/`MUTED` state machine, epoll event loop,
  signal handling, local Unix socket IPC), `poki` CLI (`ping`, `status`, `mute`,
  `unmute`, `doctor`, `--json`), and terminal UI helpers (`NO_COLOR`/`TERM=dumb`/
  non-TTY fallbacks).
- **Phase 2 audio capture:** `poki_audio`/`poki_pcm` canonical 16 kHz mono
  S16LE format and streaming converter, `poki_vad`, and the lock-free
  `poki_capture` pipeline (backend callback -> SPSC ring -> PCM -> VAD with
  eventfd wakeup and EOS handling).
- **Phase 1 config:** redis.conf-style parser with typed getters and `0600`
  permission enforcement when secret-bearing keys are present.
- **Reference packaging:** hardened systemd user unit at `packaging/pokid.service`.

## Quick start

```sh
make
./build/pokid --version
./build/poki --version
```

## Installation

### Dependencies

| Distro | Build deps (planned/minimal) | Optional Whisper deps |
|---|---|---|
| Debian/Ubuntu | `build-essential clang make` (`libasound2-dev` optional) | `cmake g++ curl ca-certificates` |
| Fedora | `gcc clang make` (`alsa-lib-devel` optional) | `cmake gcc-c++ curl ca-certificates` |
| Arch | `base-devel clang` (`alsa-lib` optional) | `cmake gcc curl ca-certificates` |
| Alpine | `build-base clang` (`alsa-lib-dev` optional) | `cmake g++ curl ca-certificates` |

The optional model trainer and integration tests only need Python 3 and its
standard library. Downloading the optional Whisper source or model requires
`curl` or `wget`, and `cmake`, a C++ compiler, and `sha256sum`/`shasum`/
`openssl` for `scripts/setup-whisper.sh`.

Build:

```sh
make
make test
```

Build with the optional ALSA capture backend (the core build needs no external
libraries):

```sh
make WITH_ALSA=1
make WITH_ALSA=1 test
```

Build with the optional Whisper STT engine and a small free local model
(models are never committed; the script verifies pinned SHA-256 checksums):

```sh
./scripts/setup-whisper.sh
./scripts/fetch-stt-model.sh tiny
make WITH_WHISPER=1
make WITH_WHISPER=1 test
```

`scripts/fetch-stt-model.sh` accepts `tiny`, `tiny.en`, or `base` and writes
to `$XDG_DATA_HOME/poki/models/` by default. See `docs/STT.md` for pinned
versions and checksums.

Install (planned): `make install PREFIX=/usr`.

## Usage

`pokid` runs the daemon. `poki` is the CLI client.

```sh
./build/pokid --help
./build/poki --help
```

Start the daemon in one terminal (foreground) and talk to it from another:

```sh
./build/pokid
./build/poki ping
./build/poki status
./build/poki mute
./build/poki unmute
./build/poki listen
./build/pokid --config /path/to/poki.conf
./build/poki listen
./build/poki auth list
printf 'sk-...\n' | ./build/poki auth set openai
./build/poki auth remove openai
./build/poki doctor
./build/poki --json status
```

`poki auth set <provider>` reads the secret from stdin (never argv) and writes
`$XDG_CONFIG_HOME/poki/credentials` with mode `0600`. Supported provider ids
are `openai`, `anthropic` (alias `claude`), `gemini`, `deepseek`, `xai`
(alias `grok`), and `local`; see `docs/AUTH.md` for header schemes and
environment fallbacks.

`poki listen` is push-to-talk capture: it asks the daemon to open the configured
backend, converts incoming audio to 16 kHz mono, runs the energy VAD, and
reports a final status line such as `result=speech`, `result=no_speech`,
`result=timeout`, or `result=cancelled`. When `stt.model` is configured, a
speech session is transcribed by the configured engine (`whisper` when built
in and the model is a GGML Whisper file, otherwise `native`) and the status
line adds `utterance_samples=`, `utterance_truncated=`, `stt=`, `confidence=`,
and a trailing `text=` field (JSON mode also emits an escaped `"text"`
field). The daemon logs only state changes and counters at the default level,
never audio or transcript content; transcripts appear only when debug logging
is enabled.

Use a downloaded Whisper model in `poki.conf`:

```conf
stt.engine auto
stt.model /home/user/.local/share/poki/models/ggml-tiny-q5_1.bin
stt.language auto
stt.min_confidence 50
```

Train a native model from mono 16 kHz WAV folders (one folder per label) and
enable it in `poki.conf`:

```sh
tools/poki_stt_train.py --data data/ --out commands.pokistt
```

```conf
stt.engine native
stt.model /path/to/commands.pokistt
stt.language auto
stt.min_confidence 50
```

See `docs/STT.md` for the signal paths, model formats, validation rules,
Whisper setup, and training details.

Without a real microphone, capture can be exercised with the deterministic
`fake` backend by pointing `audio.device` at a raw PCM fixture (see the
integration test for an example).

## Configuration

`poki.conf` uses a redis.conf-style `key value` format (plus
`provider <name> <key> <value>`). See `poki.conf.example` for the currently
documented keys, including `audio.*`, `vad.*`, `listen.timeout_ms`, and
`stt.engine` / `stt.model` / `stt.language` / `stt.min_confidence` settings.

Pass a config file to the daemon with:

```sh
./build/pokid --config path/to/poki.conf
```

## Actions

Planned. See `docs/ACTIONS.md` (planned).

## Architecture overview

Implemented so far: capture backend -> lock-free SPSC ring -> streaming PCM
converter -> energy VAD -> native or optional Whisper STT (when a model is
configured). Planned: wake word -> intent -> action -> TTS. See
`docs/ARCHITECTURE.md` (planned) and `docs/STT.md` for the STT engines.

## Security and privacy

- No telemetry.
- No network connections by default.
- Spoken text is treated as data, never executed.
- Local IPC uses a Unix socket in `$XDG_RUNTIME_DIR/poki/` (dir mode `0700`,
  socket mode `0600`) with same-UID `SO_PEERCRED` verification.
- `pokid` refuses to run as root unless `--allow-root` is passed and applies
  `umask(077)`, `PR_SET_NO_NEW_PRIVS`, `PR_SET_DUMPABLE=0`, and
  `RLIMIT_CORE=0`.
- STT runs locally with no network I/O; model files are opened with
  `O_NOFOLLOW`, strictly validated before use, and transcripts are never
  written to disk or logged at the default level. Downloaded Whisper source
  archives and models are checked against pinned SHA-256 digests before use.

See `SECURITY.md`.

## Performance

Budgets are defined in `AGENTS.md` and will be measured before claims are made.
See `docs/PERFORMANCE.md` (planned).

## Testing and development

```sh
make test
make test-integration
make asan
make ubsan
make tsan
make lint
make format-check
make docs-check
```

## Contributing

See `CONTRIBUTING.md`.

## License

TBD. See `LICENSE` file for the current repository placeholder; SPDX headers in new files use `<LICENSE>` until decided.
