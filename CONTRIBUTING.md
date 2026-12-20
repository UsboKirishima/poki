# Contributing to poki

## Development basics

- Read `AGENTS.md` before making changes.
- Keep changes small, atomic, and tested.
- Use Conventional Commits.
- Do not claim tests passed unless you ran them.

## Build and test

```sh
make
make test
make asan
make ubsan
```

## Style

- C11 (`-std=gnu11`), 4-space indentation, no tabs (except Makefiles).
- Use `/* */` comments only.
- Follow the Redis/miniaudio-inspired comment and naming style described in `AGENTS.md`.

## Pull requests

- Open a focused PR from a topic branch.
- Include what changed, how it was tested, and security/perf impact.
- Update README/CHANGELOG/docs when behavior or user-visible interfaces change.
