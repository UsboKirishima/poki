<div align="center">

![poki_logo](https://i.ibb.co/YKFcb7z/1798151652262.jpg)
    
</div>

# poki

An offline voice interface for Linux, written in C.

poki is an attempt to make voice a normal part of a personal computer: software
that runs on the machine, answers to the person using it, and remains
inspectable after the fact. It is not a remote service with a microphone
attached. It is local system software that happens to listen.

The project is in early development. This document describes the principles
behind it, what works today, and what is still missing.

## Why poki exists

Most voice assistants are thin clients around a remote service. They hear
everything, retain what they need away from the device, and fit awkwardly into
the rest of a desktop because they were never designed as part of it. poki
starts from a different premise: voice is an input method, and an input method
should not require a network connection, a vendor account, or a resident
process the user cannot examine.

That premise shapes the software. Audio is captured only during an active
session, processed in memory, and discarded. No telemetry is collected, and no
connection is opened by default. Speech recognition runs against local models.
If a future capability needs the network, it must be enabled deliberately and
kept in a clearly separated part of the program.

The same caution applies to what the assistant may do. A transcript is
untrusted input, not a command line. The intended path is from speech to
parsed, typed arguments, and only then to an action that declares its risk and
the capabilities it needs. Destructive operations will require confirmation.
The goal is not an assistant that can do anything; it is one whose limits are
clear.

poki is also meant to be read. It is written in C11 with small modules, plain
data structures, explicit ownership, and comments that explain decisions rather
than restate code. External dependencies are optional and kept behind narrow
interfaces. The project would rather be dull, portable, and predictable than
clever.

Finally, voice interaction should be quiet. The daemon does not record
continuously, does not write transcripts to disk, and logs state changes and
counters rather than transcript content by default. One day it should sit idle with negligible CPU
use and wake only when asked.

## Current state

The foundation is in place, but poki is not yet a complete voice assistant.

**Working today**

- `pokid`, a single-threaded event-loop daemon, and `poki`, a local
  command-line client. They communicate over a Unix socket in
  `$XDG_RUNTIME_DIR/poki/`.
- Push-to-talk capture through `poki listen`: a configurable capture backend,
  16 kHz mono audio conversion, energy-based voice activity detection, and
  utterance collection.
- Offline speech-to-text with two experimental engines:
  - `native`, a dependency-free fixed-vocabulary classifier implemented in C
    and trained locally with a small Python script.
  - `whisper`, an optional open-vocabulary engine built on a locally supplied
    `whisper.cpp` GGML model.
- A configuration file loader, runtime state handling (`IDLE`/`MUTED`), local
  credentials storage, and JSON output for the CLI.
- An optional ALSA capture backend. The default build depends only on a C11
  compiler, libc, and `make`.

**Not implemented yet**

- Wake-word activation.
- Intent matching, action dispatch, and the action set itself.
- Text-to-speech.
- An installer, distribution packages, and a stable configuration search path.
- A background worker for heavy speech recognition. Whisper currently runs on
  the daemon's main loop.

## Quick start

```sh
make
./build/pokid --version
./build/poki --version
make test
```

The build leaves `pokid`, `poki`, and the static `libpoki.a` under `build/`.

## Building from source

### Requirements

A C11 compiler, `make`, and a POSIX libc are enough for the core build. The
optional parts have their own requirements:

| Distribution | Core build | ALSA backend | Whisper engine |
|---|---|---|---|
| Debian/Ubuntu | `build-essential clang make` | `libasound2-dev` | `cmake g++ curl ca-certificates` |
| Fedora | `gcc clang make` | `alsa-lib-devel` | `cmake gcc-c++ curl ca-certificates` |
| Arch | `base-devel clang` | `alsa-lib` | `cmake gcc curl ca-certificates` |
| Alpine | `build-base clang` | `alsa-lib-dev` | `cmake g++ curl ca-certificates` |

The model trainer and integration tests use only Python 3 and its standard
library. The ALSA build also uses `pkg-config` to locate the library.
Downloading the optional Whisper sources or models needs `curl` or `wget`; the
setup scripts also use `sha256sum`, `shasum`, or `openssl`.

### Core build

```sh
make
make test
```

### ALSA capture backend

The core build has no audio library dependency and uses a deterministic `fake`
backend for tests and file-backed audio fixtures. To capture from a real
device:

```sh
make WITH_ALSA=1
make WITH_ALSA=1 test
```

### Optional Whisper engine

Whisper support is not part of the default build. The setup script fetches a
pinned `whisper.cpp` source archive, verifies its SHA-256 digest, and builds
static libraries under `build/whisper/`. The model script downloads a small
GGML model, verifies its pinned digest, and refuses any mismatch. Model files
are never committed to the repository.

```sh
./scripts/setup-whisper.sh
./scripts/fetch-stt-model.sh tiny
make WITH_WHISPER=1
make WITH_WHISPER=1 test
```

`scripts/fetch-stt-model.sh` accepts `tiny`, `tiny.en`, or `base`, and writes
to `$XDG_DATA_HOME/poki/models/` by default. See `docs/STT.md` for versions,
checksums, model behavior, and the native engine's model format.

There is no installation target yet. The reference systemd user unit in
`packaging/pokid.service` shows the intended deployment shape, but packaging
and a configuration file search path remain to be designed.

## Usage

Run the daemon in the foreground in one terminal:

```sh
./build/pokid --config /path/to/poki.conf
```

Without `--config`, the daemon starts with built-in defaults. In another
terminal:

| Command | Purpose |
|---|---|
| `poki ping` | Check whether the daemon is reachable. |
| `poki status` | Print daemon state and the last listen result. |
| `poki mute` / `poki unmute` | Stop or resume listening. |
| `poki listen` | Run one push-to-talk capture and transcription session. |
| `poki auth ...` | Manage provider credentials. |
| `poki doctor` | Run basic runtime and socket checks. |

Every command accepts `--json` before the command name. For example:

```sh
./build/poki status
./build/poki --json listen
./build/poki --json status
```

`poki listen` asks the daemon to open the configured capture backend and waits
for the session to end. The result is one of `speech`, `no_speech`, `timeout`,
or `cancelled`. When a speech-to-text model is configured, a speech session
adds `utterance_samples`, `utterance_truncated`, `stt`, `confidence`, and a
trailing `text` field. JSON mode also emits an escaped `"text"` value.

The daemon logs lifecycle events and counters at the default level. Transcripts
are available only when debug logging is enabled, and audio is never written to
disk.

### Trying capture without a microphone

Set the capture backend to `fake` and point `audio.device` at a raw PCM file.
The integration tests use this to exercise the full VAD and transcription path
without hardware.

### Provider credentials

`poki auth set <provider>` reads a secret from standard input, never from the
command line, and stores it in `$XDG_CONFIG_HOME/poki/credentials` with mode
`0600`. Supported provider ids are `openai`, `anthropic` (alias `claude`),
`gemini`, `deepseek`, `xai` (alias `grok`), and `local`.

```sh
printf 'sk-...\n' | ./build/poki auth set openai
./build/poki auth list
./build/poki auth remove openai
```

Credentials are not used for any network request yet. `docs/AUTH.md` documents
the storage format, resolution order, and header conventions.

## Configuration

The daemon reads a plain text configuration file passed with `--config`. The
format is one `key value` pair per line, with `#` comments and a separate
`provider <name> <key> <value>` directive. `poki.conf.example` documents every
recognised key, including audio capture, voice activity detection, listen
timeouts, and speech-to-text settings.

A minimal configuration for local transcription with Whisper looks like this:

```conf
stt.engine auto
stt.model /home/user/.local/share/poki/models/ggml-tiny-q5_1.bin
stt.language auto
stt.min_confidence 50
```

For the fixed-vocabulary native engine, train a model from mono 16 kHz WAV
folders, one directory per label:

```sh
tools/poki_stt_train.py --data data/ --out commands.pokistt
```

```conf
stt.engine native
stt.model /path/to/commands.pokistt
stt.language auto
stt.min_confidence 50
```

With `stt.engine auto`, a build that includes Whisper tries it first and falls
back to the native engine when the model is in the native format. `stt.language`
accepts `auto` or a two-letter lowercase ISO-639-1 code. `stt.model` left empty
disables transcription and leaves the daemon as a capture and VAD service.

## Architecture

The current audio path is deliberately short:

```text
capture backend -> single-producer/single-consumer ring -> PCM conversion
      -> voice activity detection -> utterance buffer -> speech-to-text
```

The audio callback only copies frames into the ring. It does not allocate,
lock, log, or call into an engine. The daemon owns configuration, IPC, timers,
and state transitions on a single event loop. Model loading is lazy, so an
idle daemon does not pay for a model it has not needed.

The planned conversational path extends the graph after the VAD:

```text
wake word -> intent matching -> action dispatch -> text-to-speech
```

Those stages are not present yet. `docs/STT.md` describes the speech engines
in detail; further architecture notes will be added as the action layer takes
shape.

## Security and privacy

Privacy is treated as a property of the architecture, not a setting:

- No telemetry, and no network connections by default.
- Audio and transcripts remain in memory and are never persisted.
- Spoken input is data. The design forbids passing transcripts to a shell or
  building command lines from unparsed speech.
- Local IPC uses a Unix socket in `$XDG_RUNTIME_DIR/poki/` with directory mode
  `0700`, socket mode `0600`, and same-UID peer verification.
- `pokid` refuses to run as root unless `--allow-root` is passed, and applies
  standard process hardening at startup.
- Model files are opened without following symlinks and validated before use.
  Downloaded source archives and models are checked against pinned SHA-256
  digests.

See `SECURITY.md` for the reporting process and the full threat model.

## Performance

Performance claims will only be published with measurements. The intended
budget is modest: negligible idle CPU, low memory use without a loaded model,
and a short path from the end of speech to a transcription result. The present
implementation runs speech recognition on the main loop, so a loaded Whisper
model can pause IPC while it decodes. Moving inference to a worker thread is a
priority before performance figures are documented.

## Testing and development

```sh
make test              # unit tests and CLI/daemon integration
make test-integration  # integration only
make asan              # AddressSanitizer + UndefinedBehaviorSanitizer
make ubsan             # UndefinedBehaviorSanitizer
make tsan              # ThreadSanitizer
make lint              # static analysis
make format-check      # formatting check
make docs-check        # configuration example consistency
```

Tests are self-contained. They use temporary directories and the `fake` audio
backend, so they need no microphone, network access, or real system settings.
With `WITH_WHISPER=1`, unit tests additionally cover the Whisper model loader
and failure paths; transcribing real audio requires a downloaded model.

Development conventions and commit expectations live in `CONTRIBUTING.md`.

## Contributing

Bug reports, portability fixes, documentation corrections, and small focused
patches are welcome. Please read `CONTRIBUTING.md` before opening a change, and
use the issue tracker for larger design proposals or security-sensitive
findings. Do not report vulnerabilities in public issues; follow `SECURITY.md`
instead.

## License

The licence has not been chosen yet. `LICENSE` contains the current
placeholder, and new source files carry an SPDX identifier of `<LICENSE>` until
the project adopts one.
