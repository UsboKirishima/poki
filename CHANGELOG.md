# Changelog

All notable changes to this project will be documented in this file.

The format is based on Keep a Changelog, and this project follows Semantic Versioning.

## [Unreleased]

### Added
- Phase 0 foundation: common error codes, memory wrappers, logger, vstr, SPSC ring buffer, test harness, minimal pokid/poki entry points, Makefile.
- Phase 1 runtime core:
  - `poki_config`: redis.conf-style parser, typed getters, `0600` check for secret-bearing configs, `poki.conf.example`, `scripts/check-config-example.sh`, `poki_fuzz_config.c`.
  - `poki_evloop`: single-threaded epoll event loop with `timerfd` one-shot timers, `eventfd` wakeup, and `signalfd` helpers.
  - `poki_ui`: buffer-based CLI rendering with `NO_COLOR`, `TERM=dumb`, and non-TTY/ASCII fallbacks.
  - `poki_ipc`: versioned length-prefixed Unix socket framing (`0700` dir, `0600` socket, `SO_PEERCRED` same-UID check) and `poki_fuzz_ipc.c`.
  - `poki_state` and `pokid`: startup hardening, config loading, `IDLE`/`MUTED` state machine, IPC command handling, signal shutdown, and `packaging/pokid.service`.
  - `poki` CLI: `ping`, `status`, `mute`, `unmute`, `doctor`, and `--json` output.
  - `tests/test_flow_ipc.py` end-to-end daemon/CLI integration test wired into `make test` (`make test-integration`).
- Phase 2 audio capture and VAD:
  - `poki_audio`/`poki_pcm`: canonical 16 kHz mono S16LE format plus streaming PCM format, channel, and sample-rate conversion.
  - `poki_vad`: deterministic energy-based voice activity detector with adaptive noise floor, calibration, minimum speech duration, and hangover.
  - Audio backends: `pokiAudioOpen`/`Start`/`Stop`/`Close` abstraction, always-available deterministic `fake` file backend, and optional ALSA capture backend enabled with `WITH_ALSA=1`.
  - `poki_capture`: lock-free backend callback -> SPSC ring -> streaming PCM converter -> VAD pipeline with non-blocking eventfd wakeup, frame-aligned overflow dropping, stats, and EOS handling.
  - Daemon/CLI push-to-talk: `LISTEN_START`/`LISTEN_STOP`/`LISTEN_STATUS` IPC, `poki listen` command, and `audio.*`, `vad.*`, `listen.timeout_ms` config keys documented in `poki.conf.example` and checked by `make docs-check`. Sessions end on speech end, backend EOS, timeout, mute, or shutdown; capture is opened lazily and released when idle.
  - `tests/test_flow_ipc.py` now exercises push-to-talk capture with a deterministic fake PCM fixture, restart, silence-only EOS, JSON output, muted rejection, and invalid-config rejection.

### Fixed
- Resolved `-Werror` warnings under GCC and Clang (`poki_evloop.c`, `poki_ui.c`, `poki_cli.c`, `poki_log.h`, `poki_test_ring.c`) and a `cppcheck` preprocessor error in `poki_mem.c`.
- Removed redundant header length write and stale `(void)uid` in `poki_ipc.c` and aligned `poki_ipc.h` header diagram with the 8-byte wire format.
- Isolated object and binary directories per build mode (`build/obj/<mode>`, `build/<mode>/`) so sanitizer runs never reuse release objects; integration tests now honor `POKI_BIN_DIR`.
- Optional `WITH_ALSA=1` builds use distinct `-alsa` object/binary directories so toggling the backend never reuses stale objects or archives.
