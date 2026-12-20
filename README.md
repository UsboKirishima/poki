# poki

`poki` is an offline-first voice assistant for Linux, written in C.

> **Status:** early development (Phase 0/1 foundation). Most features below are
> **Planned** and not implemented yet.

## Why poki / philosophy

- **Offline-first.** Audio is processed locally. No cloud, no telemetry.
- **Private by construction.** Spoken input is untrusted data, never code.
- **Simple, readable C.** Small modules, heavy comments, Redis/miniaudio style.
- **Fast and light.** Low idle CPU, low latency, small memory footprint.
- **Portable.** Intended to work across mainstream Linux distros (glibc/musl).

## Features

- **Planned:** wake word and push-to-talk activation.
- **Planned:** offline speech-to-text and text-to-speech.
- **Planned:** deterministic intent matching and action dispatch.
- **Planned:** `pokid` daemon, `poki` CLI, `libpoki` library.
- **Planned:** `poki doctor` diagnostics.
- **In progress:** core runtime (config, event loop, IPC, logging, memory/string/ring primitives).

## Quick start

```sh
make
./build/pokid --version
./build/poki --version
```

## Installation

### Dependencies

| Distro | Build deps (planned/minimal) |
|---|---|
| Debian/Ubuntu | `build-essential clang make` |
| Fedora | `gcc clang make` |
| Arch | `base-devel clang` |
| Alpine | `build-base clang` |

Build:

```sh
make
make test
```

Install (planned): `make install PREFIX=/usr`.

## Usage

`pokid` runs the daemon. `poki` is the CLI client.

```sh
./build/pokid --help
./build/poki --help
```

Planned commands: `poki ping`, `poki status`, `poki mute`, `poki unmute`, `poki doctor`.

## Configuration

Planned: `poki.conf` (redis.conf-style). See `poki.conf.example` (planned in this phase).

## Actions

Planned. See `docs/ACTIONS.md` (planned).

## Architecture overview

Planned pipeline: capture -> ring -> VAD/wake -> STT -> intent -> action -> TTS.
See `docs/ARCHITECTURE.md` (planned).

## Security and privacy

- No telemetry.
- No network connections by default.
- Spoken text is treated as data, never executed.
- Local IPC will be authenticated (Unix socket + peer UID).

See `SECURITY.md`.

## Performance

Budgets are defined in `AGENTS.md` and will be measured before claims are made.
See `docs/PERFORMANCE.md` (planned).

## Testing and development

```sh
make test
make asan
make ubsan
```

## Contributing

See `CONTRIBUTING.md`.

## License

TBD. See `LICENSE` file for the current repository placeholder; SPDX headers in new files use `<LICENSE>` until decided.
