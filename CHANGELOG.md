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
- Authentication and provider credentials:
  - `poki_auth`: dedicated `0600` credentials file under `$XDG_CONFIG_HOME/poki/credentials`, strict permission/owner/regular-file checks, atomic `mkstemp` + `fsync` + `rename` saves, strict line format, secret validation, masking, and secure wiping.
  - `poki_provider`: registry and auth resolution for `openai`, `anthropic`/`claude`, `gemini`, `deepseek`, `xai`/`grok`, and local OpenAI-compatible LLM servers, with env fallbacks (`OPENAI_API_KEY`, etc.) and provider-specific header formatting (Gemini header instead of URL key, Anthropic version header).
  - CLI: `poki auth list|set|remove|path`, JSON output for `list`, stdin-only secret input with TTY echo suppression, and integration tests covering storage, masking, env fallback, removal, malformed input, and loose-permission rejection.
  - `docs/AUTH.md` documents the provider table, storage format, resolution precedence, and future HTTP client contract.
- Native speech-to-text:
  - `poki_stt`: pluggable engine registry and public API (`pokiSttCreate`, `pokiSttTranscribe`, `pokiSttEngineAvailable`, `pokiSttEngineName`, `pokiSttConfigInit`, `pokiSttFree`) with the built-in `native` engine.
  - From-scratch front end in `poki_stt_native.c`: 25 ms / 10 ms framing, pre-emphasis, Hann window, radix-2 512-point FFT, 26 mel filters, log, orthonormal DCT-II, voice-frame gating, and per-utterance mean/std MFCC features.
  - Validated version 1 binary model loader (`POKISTT1`): strict little-endian parsing, dimension/layer/label checks, UTF-8/control-character label validation, finite-weight checks, no trailing bytes, `O_NOFOLLOW`, 16 MiB cap, and all scratch allocated before inference (no allocation during transcription).
  - Small MLP runtime (linear/ReLU layers + softmax) with confidence thresholding and digital-silence rejection.
  - Capture pipeline collects canonical utterance PCM on request (`pokiCaptureConfig.utterance_max_samples`, `pokiCaptureUtterance`, truncation tracking, stats fields) without changing pipelines that do not opt in.
  - Daemon/CLI integration: `stt.engine`, `stt.model`, `stt.min_confidence` config keys; lazy model loading; transcription of `result=speech` sessions; `LISTEN_STATUS` adds `utterance_samples`, `utterance_truncated`, `stt`, `confidence`, and trailing `text=`; `poki listen --json` emits an escaped `"text"` field. Transcripts are never logged at INFO and never written to disk.
  - `tools/poki_stt_train.py`: dependency-free Python 3 trainer that mirrors the C front end, trains a small MLP from label-per-directory mono 16 kHz WAV data, folds feature standardization into the first layer, and writes version 1 model files.
  - `docs/STT.md` documents the signal path, model format, API, daemon integration, privacy behavior, and training workflow; `poki_test_stt.c` covers model validation, inference, thresholds, silence, and Unicode labels; integration tests cover end-to-end transcription and JSON escaping.
- Optional local Whisper speech-to-text engine:
  - `poki_stt_whisper.c` wraps a locally supplied `whisper.cpp` GGML model for open-vocabulary transcription when built with `WITH_WHISPER=1`; it is the only translation unit that includes `whisper.h`.
  - Strict model loading (`O_NOFOLLOW`, regular file, 1 MiB..1 GiB bounds, GGML magic, exact sequential-read/truncation/trailing-data checks, no-op library logger), digital-silence rejection, greedy no-context/no-timestamp decoding, UTF-8/control-character transcript sanitization, and mean token-probability confidence.
  - Engine selection: `stt.engine` now defaults to `auto` (prefer `whisper` when compiled, falling back to the native classifier on format mismatch); `stt.language` adds `auto` or two-letter ISO-639-1 selection and validates config at startup. `pokiSttConfigInit` defaults `language` to `"auto"` and `pokiSttLanguageValid` is public.
  - `scripts/setup-whisper.sh` fetches/builds pinned `whisper.cpp` `v1.9.6` into `build/whisper` with archive SHA-256 verification; `scripts/fetch-stt-model.sh` downloads `tiny`, `tiny.en`, or `base` GGML models with pinned SHA-256 verification and refuses mismatches. Model files remain untracked.
  - `Makefile` supports `WITH_WHISPER=1` with isolated build/object directories and static Whisper/GGML/C++ runtime linking; `poki_test_stt_whisper.c` covers malformed/missing/symlinked/oversized models and allocation failures; `tests/test_flow_ipc.py` covers `auto` fallback, `stt.language`, and invalid-language rejection.
  - Docs updated: `docs/STT.md` (Whisper setup, pinned hashes, safety/behavior), `README.md`, and `poki.conf.example`.

- Wake-word, deterministic action, opt-in LLM, and UI pipeline:
  - `poki_text`: UTF-8 validation, locale-independent normalization, and single-line sanitization.
  - `poki_intent`: wake-word matching (greeting prefixes, token boundary) and Italian/English deterministic commands for volume, mute, media transport, time, and date with typed bounded arguments.
  - `poki_action`: allowlisted helper resolution and argv-only `posix_spawn` execution with scrubbed environment, `/dev/null` stdio, dry-run/spawn hooks, and no shell.
  - `poki_llm`: OpenAI-compatible/Anthropic/Gemini request builders, strict bounded JSON response parser, optional libcurl transport (`WITH_CURL=1`) with TLS, no redirects, timeouts, response cap, credential clearing, and cancellation flag.
  - `poki_uistate` and `POKI_IPC_CMD_UI_STATE`: sanitized daemon-to-GUI snapshot/format/parse protocol; `poki ui` and `poki --json ui`.
  - `pokid` wake pipeline: starts local capture when an STT model is configured, executes trailing commands, arms bounded command capture after a bare wake word, publishes UI states, auto-hides replies/errors, and lazily spawns `poki-gui` with a scrubbed environment.
  - `poki.conf.example` and `make docs-check` document and validate `wake.*`, `llm.*`, and `ui.*`; enabling `llm.enabled` without `WITH_CURL=1` fails startup clearly. Without `--config`, `pokid` now searches `$XDG_CONFIG_HOME/poki/poki.conf` (fallback `~/.config/poki/poki.conf`) and `/etc/poki/poki.conf`.
  - `tests/test_flow_ipc.py` covers wake/action/UI flow, unmatched speech without LLM, mock local LLM via `WITH_CURL=1`, default config lookup, and invalid config rejection.
- Floating GUI card:
  - `poki_gui.c`: optional GTK4 + `gtk4-layer-shell` (`WITH_GUI=1`) transparent rounded card anchored bottom-right as an overlay, with fallback window, status dot/spinner, error styling, line cap, `--socket`, `--exit-on-disconnect`, `--help`, and `--version`. It polls sanitized UI state over the local socket, survives transient daemon busy periods, and exits when a connected daemon disappears.
  - `Makefile` builds `poki-gui` only with `WITH_GUI=1` in isolated `-gui` output directories, uses `-isystem` for GTK headers, and passes GUI/curl flags to integration tests.
- Bounded worker thread:
  - `poki_worker`: one dedicated thread with a 4-slot lock-free queue and two `eventfd`s moves STT model loading/inference and opt-in LLM HTTP requests off the main epoll loop; stale results from cancelled sessions are discarded by job id. `poki_test_worker.c` covers validation, queue bounds, eventfd wakeups, LLM status propagation, and leak-free shutdown.
  - `poki_log` and `poki_mem` use atomic level and live-allocation counters for TSan-clean concurrent logging/allocation.
  - `README.md` and `docs/STT.md` updated to describe the worker and the remaining main-loop action helper waits.

### Fixed
- Wake-word matching now accepts common local-STT spellings of the default `poki` wake word (`pochi`, `pocchi`, `pokey`, `poky`, `poke`, `poci`, `boki`, `bochi`) as a whole first token, so Whisper tiny transcription variance does not silently prevent activation. Covered by unit tests and documented in `poki.conf.example`, `README.md` and `docs/STT.md`.
- Resolved `-Werror` warnings under GCC and Clang (`poki_evloop.c`, `poki_ui.c`, `poki_cli.c`, `poki_log.h`, `poki_test_ring.c`) and a `cppcheck` preprocessor error in `poki_mem.c`.
- Removed redundant header length write and stale `(void)uid` in `poki_ipc.c` and aligned `poki_ipc.h` header diagram with the 8-byte wire format.
- Isolated object and binary directories per build mode (`build/obj/<mode>`, `build/<mode>/`) so sanitizer runs never reuse release objects; integration tests now honor `POKI_BIN_DIR`.
- Optional `WITH_ALSA=1` builds use distinct `-alsa` object/binary directories so toggling the backend never reuses stale objects or archives.
- ALSA capture now calls `snd_pcm_start()` after `snd_pcm_prepare()` at start and after overrun/suspend recovery. Previously `snd_pcm_wait()` only polled a PREPARED stream, timed out repeatedly, and captured zero frames.
