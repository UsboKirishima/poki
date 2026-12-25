# Authentication and provider credentials

`poki` is offline-first: cloud providers are **opt-in** and never contacted
unless the LLM client is enabled explicitly (`llm.enabled yes` in a
`WITH_CURL=1` build). This document defines how provider credentials are
stored, resolved, and turned into authentication headers for every supported
provider.

## Supported providers

| Provider | Canonical id | Aliases | Auth header | Environment fallback | Default base URL |
|---|---|---|---|---|---|
| OpenAI | `openai` | - | `Authorization: Bearer <key>` | `OPENAI_API_KEY` | `https://api.openai.com/v1` |
| Claude (Anthropic) | `anthropic` | `claude` | `x-api-key: <key>` plus `anthropic-version: 2023-06-01` | `ANTHROPIC_API_KEY` | `https://api.anthropic.com/v1` |
| Gemini (Google) | `gemini` | - | `x-goog-api-key: <key>` | `GEMINI_API_KEY` | `https://generativelanguage.googleapis.com/v1beta` |
| DeepSeek | `deepseek` | - | `Authorization: Bearer <key>` | `DEEPSEEK_API_KEY` | `https://api.deepseek.com` |
| Grok (xAI) | `xai` | `grok` | `Authorization: Bearer <key>` | `XAI_API_KEY` | `https://api.x.ai/v1` |
| Local LLM | `local` | - | `Authorization: Bearer <key>` only if a key is set | `POKI_LOCAL_API_KEY` | `http://127.0.0.1:11434/v1` |

Design choices:

- **Gemini keys are sent in a header**, not a `?key=` query parameter, so keys
  do not leak into proxy logs, shell history, or crash dumps.
- **Claude always gets `anthropic-version`** from the provider metadata, so
  every request uses one pinned API version.
- **The local provider needs no key by default.** Many local servers (Ollama,
  llama.cpp server, vLLM) are unauthenticated on loopback. If a local server
  is exposed with a bearer token, setting the key adds the header.
- Provider metadata lives in one static table in `poki_provider.c`. No other
  module hard-codes header names, key prefixes, or environment variable names.

## Credential storage

API keys are stored exclusively in a dedicated credentials file:

```text
$XDG_CONFIG_HOME/poki/credentials     (fallback: ~/.config/poki/credentials)
```

They are **not** stored in `poki.conf`. The file format is line-oriented and
matches the config style:

```text
# poki credentials v1 - mode 0600, keep secret
provider openai api_key sk-...
provider anthropic api_key sk-ant-...
```

Security properties:

- The file is created with mode `0600`.
- Loading opens the file with `O_NOFOLLOW`, verifies it is a regular file, is
  owned by the current effective UID, and has no group/world permission bits.
  Any violation is rejected (fail closed), never silently repaired.
- Saving writes a temporary sibling with `mkstemp`, forces mode `0600`,
  `fsync`s it, and atomically `rename`s it over the old file. Missing parent
  directories are created with mode `0700`.
- Secrets are wiped with `pokiZeroSecure()` before removal, replacement, and
  when the store is freed.
- Secret values must be printable non-space ASCII (memory keys, tokens, API
  keys). Whitespace or control characters are rejected so the line format
  cannot be injected or truncated.
- The store is never printed or logged in full.

## Resolution order

When a provider needs credentials:

1. The credentials file entry for the canonical provider id.
2. The provider-specific environment variable from the table above.
3. Missing. Required providers fail authentication; the `local` provider may
   proceed without a key.

The environment is a fallback only, convenient for ephemeral shells and CI.
An explicit entry in the credentials file always wins.

## CLI

```sh
poki auth list                 # status of every provider (file/env/missing)
poki auth set openai           # read key from stdin (echo disabled on a TTY)
poki auth set claude < key.txt # works piped; key is never in argv
poki auth remove openai
poki auth path                 # show the credentials file path
```

`poki auth set` reads the secret from stdin, never from a command-line
argument, because argv is visible in `/proc/<pid>/cmdline` to the same user and
often to other processes. `--json` switches output to machine-readable JSON.

## LLM provider client

`poki_llm` is compiled with `WITH_CURL=1` and invoked by the daemon only when
`llm.enabled yes`. It follows these rules:

- Resolve credentials with `pokiProviderResolveAuth()` and build headers with
  `pokiProviderBuildAuthHeader()` / `pokiProviderBuildExtraHeader()`.
- Wipe resolved secret structs and header buffers before returning, including
  on error paths.
- Never log request headers or send credentials in URLs.
- Build OpenAI-compatible, Anthropic, or Gemini request bodies from sanitized
  single-line text and parse responses with a strict bounded JSON scanner.
- Reject redirects, non-TLS URLs except loopback `http://`, and URL query
  strings, fragments, or userinfo. Bound the response body and total request
  time with `llm.timeout_ms`, and support an optional atomic cancel flag.
- Stay opt-in and disabled unless `llm.enabled yes` is set.
- Currently run synchronously on the daemon main loop; moving the transport to
  a worker thread is planned.
