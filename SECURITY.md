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
- No network access unless explicitly enabled by the user.
- Local IPC uses Unix sockets with peer credential checks (planned/being implemented).

## Supported versions

Development phase: only `main`/current development branches are supported.
