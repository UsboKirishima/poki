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
required="log_level daemon.enabled provider.openai.model provider.openai.api_key audio.backend audio.device audio.sample_rate audio.channels audio.format audio.ring_bytes vad.threshold_db vad.min_db vad.hangover_ms vad.min_speech_ms vad.calibration_ms vad.adapt_noise listen.timeout_ms stt.engine stt.model stt.language stt.min_confidence"
missing=0
for k in $required; do
    if ! grep -q "$k" "$example"; then
        echo "docs-check: key missing from $example: $k" >&2
        missing=1
    fi
done

exit $missing
