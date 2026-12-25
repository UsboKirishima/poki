# Security Policy

## Reporting a vulnerability

Please report security issues privately to the maintainers. Do not open a public issue for an unfixed vulnerability.

Include:
- affected version/commit
- reproduction steps
- impact assessment
- any suggested fix

## Security posture (project goals)

- Spoken input is treated as untrusted data.
- No shell command execution from transcripts.
- No telemetry.
- No network access unless explicitly enabled by the user: the opt-in LLM
  client sends only sanitized commands to the configured provider over TLS or
  loopback, with credentials in headers.
- Local IPC uses Unix sockets with mode `0700`/`0600` and same-UID peer checks.
- Downloaded Whisper archives and models are verified against pinned SHA-256
  digests; models are never committed.

## Supported versions

Development phase: only `main`/current development branches are supported.
