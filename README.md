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

- `pokid`, an event-loop daemon with a bounded worker thread for heavy jobs,
  and `poki`, a local command-line client. They communicate over a Unix socket
  in `$XDG_RUNTIME_DIR/poki/`.
- Push-to-talk capture through `poki listen`: a configurable capture backend,
  16 kHz mono audio conversion, energy-based voice activity detection, and
  utterance collection.
- Offline speech-to-text with two experimental engines:
  - `native`, a dependency-free fixed-vocabulary classifier implemented in C
    and trained locally with a small Python script.
  - `whisper`, an optional open-vocabulary engine built on a locally supplied
    `whisper.cpp` GGML model.
- Wake-word activation: with an STT model configured, `pokid` keeps a local
  capture armed (unless muted). A transcript that starts with the configured
  wake word (`poki` by default, with common local-STT spellings such as `pochi`,
  `pokey`, or `boki` accepted as the first token) either executes any trailing
  command or opens a bounded follow-up command capture.
- Deterministic Italian/English intent matching for volume, mute, media
  transport, time, and date. Actions run allowlisted helpers with an argv
  array, scrubbed environment, and no shell.
- Opt-in LLM answers for unmatched commands (`llm.enabled`, requires a
  `WITH_CURL=1` build). Requests go only to the configured provider, with
  credentials from the `0600` credentials file or environment fallback.
- A floating glass-style `poki-gui` card (optional `WITH_GUI=1` build with
  GTK4 and `gtk4-layer-shell`) that polls sanitized UI state over the local
  socket and falls back to an ordinary undecorated window when layer-shell is
  unavailable. `poki ui` prints the same state from a terminal.
- A configuration file loader with default XDG config search, runtime state
  handling (`IDLE`/`MUTED`), local credentials storage, and JSON output for the
  CLI.
- A bounded single-worker thread (`pokiWorker`) for STT model loading and
  inference and opt-in LLM requests, so model loads or slow providers do not
  block IPC, timers, capture draining, or the GUI.
- An optional ALSA capture backend. The default build depends only on a C11
  compiler, libc, and `make`.

**Not implemented yet**

- Text-to-speech.
- Broader action coverage (brightness, application launch, timers, power
  management) and spoken confirmation for high-risk actions.
- An installer, distribution packages, and man pages.
- Moving action helper waits onto the worker; `pokiWorker` currently covers
  STT and LLM requests only.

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

| Distribution | Core build | ALSA backend | Whisper engine | LLM transport (`WITH_CURL=1`) | Floating GUI (`WITH_GUI=1`) |
|---|---|---|---|---|---|
| Debian/Ubuntu | `build-essential clang make` | `libasound2-dev` | `cmake g++ curl ca-certificates` | `libcurl4-openssl-dev` | `libgtk-4-dev libgtk4-layer-shell-dev` |
| Fedora | `gcc clang make` | `alsa-lib-devel` | `cmake gcc-c++ curl ca-certificates` | `libcurl-devel` | `gtk4-devel gtk4-layer-shell-devel` |
| Arch | `base-devel clang` | `alsa-lib` | `cmake gcc curl ca-certificates` | `libcurl` | `gtk4 gtk4-layer-shell` |
| Alpine | `build-base clang` | `alsa-lib-dev` | `cmake g++ curl ca-certificates` | `curl-dev` | `gtk4-dev gtk4-layer-shell-dev` |

The model trainer and integration tests use only Python 3 and its standard
library. Optional builds use `pkg-config` to locate ALSA, libcurl, GTK4, and
`gtk4-layer-shell-0`. Downloading the optional Whisper sources or models needs
`curl` or `wget`; the setup scripts also use `sha256sum`, `shasum`, or
`openssl`.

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

### Optional LLM transport

The provider client is compiled only with `WITH_CURL=1`; it remains disabled
at runtime until `llm.enabled yes` is set. Without both, unmatched speech never
leaves the machine.

```sh
make WITH_CURL=1
make WITH_CURL=1 test
```

### Optional floating GUI

`poki-gui` is a small GTK4 display client built with `WITH_GUI=1`. It asks for
the GTK4 and `gtk4-layer-shell-0` pkg-config modules; runtime needs a Wayland
session with a compositor that supports wlr-layer-shell (for example sway,
Hyprland, or KDE Plasma) for the floating overlay, otherwise GTK opens a normal
window. Combine it with the LLM transport for free-form answers:

```sh
make WITH_CURL=1 WITH_GUI=1
make WITH_CURL=1 WITH_GUI=1 test
```

`poki-gui` takes `--socket PATH` (default `$XDG_RUNTIME_DIR/poki/pokid.sock`)
and `--exit-on-disconnect`; the daemon passes both when it autostarts the card.
It exits when no daemon socket is reachable and can be launched manually to
watch UI state alongside the daemon.

The binaries live in `build/`, `build-curl/`, `build-gui/`, or
`build-curl-gui/` depending on the enabled options. There is no installation
target yet. The reference systemd user unit in `packaging/pokid.service` shows
an intended deployment shape, but packaging remains to be designed.

## Usage

Run the daemon in the foreground in one terminal:

```sh
./build/pokid --config /path/to/poki.conf
```

Without `--config`, the daemon loads `$XDG_CONFIG_HOME/poki/poki.conf`
(fallback `~/.config/poki/poki.conf`), then `/etc/poki/poki.conf` if present,
or uses built-in defaults. In another terminal:

| Command | Purpose |
|---|---|
| `poki ping` | Check whether the daemon is reachable. |
| `poki status` | Print daemon state and the last listen result. |
| `poki mute` / `poki unmute` | Stop or resume listening. |
| `poki listen` | Run one push-to-talk capture and transcription session. |
| `poki ui` | Print the current floating-card display state. |
| `poki auth ...` | Manage provider credentials. |
| `poki doctor` | Run basic runtime and socket checks. |

Every command accepts `--json` before the command name. For example:

```sh
./build/poki status
./build/poki ui
./build/poki --json listen
./build/poki --json status
```

`poki listen` asks the daemon to open the configured capture backend and waits
for the session to end. The result is one of `speech`, `no_speech`, `timeout`,
or `cancelled`. When a speech-to-text model is configured, a speech session
adds `utterance_samples`, `utterance_truncated`, `stt`, `confidence`, and a
trailing `text` field. JSON mode also emits an escaped `"text"` value.

With `stt.model` configured and `wake.enabled yes`, the daemon arms a local
wake capture after startup and after each completed command. Say the wake word
alone to hear the card's listening state, then speak the command; or say both
in one phrase (`poki che ore sono`). Deterministic intents run immediately.
Anything else goes to the configured LLM only when `llm.enabled yes`; replies
and errors are published to the UI state, read by `poki-gui`, and hidden after
`ui.hide_ms`. `poki mute` stops capture until `poki unmute`.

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

Credentials are used only when `llm.enabled yes` sends an unmatched command
to the configured provider. `docs/AUTH.md` documents the storage format,
resolution order, header conventions, and LLM transport behavior.

## Configuration

The daemon reads a plain text configuration file passed with `--config`, or
searches the default user/system paths when none is given. The format is one
`key value` pair per line, with `#` comments and a separate
`provider <name> <key> <value>` directive. `poki.conf.example` documents every
recognised key, including audio capture, voice activity detection, listen
timeouts, speech-to-text, wake word, optional LLM, and GUI settings. Keys that
look secret-bearing (including `llm.max_tokens`) require mode `0600`.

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

A wake-word, opt-in LLM, and GUI configuration looks like this:

```conf
wake.enabled yes
wake.word poki
wake.command_timeout_ms 10000

llm.enabled yes
llm.provider gemini
llm.model gemini-2.5-flash
llm.max_tokens 256
llm.timeout_ms 15000

ui.hide_ms 8000
ui.autostart yes
# ui.binary /home/user/.local/bin/poki-gui
```

Credentials are not stored in `poki.conf`; use `poki auth set gemini`. When
`llm.base_url` is set, it must be `https://` or loopback `http://` with no
query, fragment, or userinfo. `ui.binary`, when set, must be an absolute
executable regular file not writable by group or others.

## Architecture

The current path is deliberately short:

```text
capture backend -> single-producer/single-consumer ring -> PCM conversion
      -> voice activity detection -> utterance buffer -> speech-to-text
      -> wake-word match -> intent match -> allowlisted action -> result
                              \-> optional opt-in LLM request -> reply
                                                                  |
                         pokiUiState -> UI_STATE IPC -> poki-gui / poki ui
```

The audio callback only copies frames into the ring. It does not allocate,
lock, log, or call into an engine. The daemon owns configuration, IPC, timers,
and state transitions on a single event loop; a bounded worker thread handles
blocking STT inference and opt-in LLM requests and notifies the loop through an
`eventfd`. Model loading is lazy, so an idle daemon does not pay for a model it
has not needed. The GUI is a separate stateless client that polls the sanitized
state snapshot over the same `0600` socket; it is spawned lazily by `pokid`
when `ui.autostart yes`.

Action helper waits still execute on the main loop; moving them to the worker
is planned. `docs/STT.md` describes the speech engines in detail.

## Security and privacy

Privacy is treated as a property of the architecture, not a setting:

- No telemetry, and no network connections by default. The only network path
  is the opt-in LLM client (`llm.enabled yes` with `WITH_CURL=1`), which sends
  the sanitized command and optional system prompt to the selected provider
  over TLS or loopback; credentials travel in headers, never URLs.
- Audio and transcripts remain in memory and are never persisted.
- Spoken input is data. The design forbids passing transcripts to a shell or
  building command lines from unparsed speech; deterministic actions receive
  parsed enum values and bounded integers only.
- The GUI receives already-sanitized single-line state and re-sanitizes it; it
  reads no audio and writes no files.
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
and a short path from the end of speech to a transcription result. Speech
recognition and LLM HTTP requests run on the worker thread, so they no longer
stall IPC or the GUI; action helper waits still run on the main loop.

## Testing and development

```sh
make test              # unit tests and CLI/daemon integration
make test-integration  # integration only
make WITH_CURL=1 WITH_GUI=1 test  # also cover mock LLM and GUI CLI flags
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
and failure paths; transcribing real audio requires a downloaded model. With
`WITH_CURL=1`, the integration test exercises the LLM request path against a
local loopback mock server; no test contacts the internet.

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
