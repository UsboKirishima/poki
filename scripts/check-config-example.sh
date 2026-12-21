#!/bin/sh
# Check that config keys referenced in code appear in poki.conf.example.
# SPDX-License-Identifier: <LICENSE>
set -eu

example="poki.conf.example"
code="poki_config.c poki_config.h poki_daemon.c poki_cli.c"

if [ ! -f "$example" ]; then
    echo "missing $example" >&2
    exit 1
fi

# Minimal check: ensure known keys are documented.
required="log_level daemon.enabled provider.openai.model provider.openai.api_key"
missing=0
for k in $required; do
    if ! grep -q "$k" "$example"; then
        echo "docs-check: key missing from $example: $k" >&2
        missing=1
    fi
done

exit $missing
