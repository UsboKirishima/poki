# poki

`poki` is an offline-first voice assistant for Linux, written in C.

> **Status:** early development (Phase 1 runtime core). Most voice-assistant
> features below are **Planned** and not implemented yet.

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
- **Phase 1 runtime core:** `libpoki` static library, `pokid` daemon (startup
  hardening, config loading, `IDLE`/`MUTED` state machine, epoll event loop,
  signal handling, local Unix socket IPC), `poki` CLI (`ping`, `status`, `mute`,
  `unmute`, `doctor`, `--json`), and terminal UI helpers (`NO_COLOR`/`TERM=dumb`/
  non-TTY fallbacks).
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

Start the daemon in one terminal (foreground) and talk to it from another:

```sh
./build/pokid
./build/poki ping
./build/poki status
./build/poki mute
./build/poki unmute
./build/poki doctor
./build/poki --json status
```

## Configuration

`poki.conf` uses a redis.conf-style `key value` format (plus
`provider <name> <key> <value>`). See `poki.conf.example` for the currently
documented keys.

Pass a config file to the daemon with:

```sh
./build/pokid --config path/to/poki.conf
```

## Actions

Planned. See `docs/ACTIONS.md` (planned).

## Architecture overview

Planned pipeline: capture -> ring -> VAD/wake -> STT -> intent -> action -> TTS.
See `docs/ARCHITECTURE.md` (planned).

## Security and privacy

- No telemetry.
- No network connections by default.
- Spoken text is treated as data, never executed.
- Local IPC uses a Unix socket in `$XDG_RUNTIME_DIR/poki/` (dir mode `0700`,
  socket mode `0600`) with same-UID `SO_PEERCRED` verification.
- `pokid` refuses to run as root unless `--allow-root` is passed and applies
  `umask(077)`, `PR_SET_NO_NEW_PRIVS`, `PR_SET_DUMPABLE=0`, and
  `RLIMIT_CORE=0`.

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
