#!/bin/sh
# Download and SHA-256-verify a small free local Whisper GGML model.
# SPDX-License-Identifier: <LICENSE>
#
# POSIX sh only. Models are never committed. The file is downloaded to a
# temporary path, verified against a pinned SHA-256, and only then moved into
# place. Existing mismatched files are rejected and never overwritten.
set -eu
umask 077

model=${1:-tiny}
case "$model" in
    tiny)
        file_name="ggml-tiny-q5_1.bin"
        expected="818710568da3ca15689e31a743197b520007872ff9576237bda97bd1b469c3d7"
        ;;
    tiny.en)
        file_name="ggml-tiny.en-q5_1.bin"
        expected="c77c5766f1cef09b6b7d47f21b546cbddd4157886b3b5d6d4f709e91e66c7c2b"
        ;;
    base)
        file_name="ggml-base-q5_1.bin"
        expected="422f1ae452ade6f30a004d7e5c6a43195e4433bc370bf23fac9cc591f01a8898"
        ;;
    *)
        echo "usage: $0 [tiny|tiny.en|base] [output_path]" >&2
        exit 2
        ;;
esac

if [ "${2:-}" != "" ]; then
    dest=$2
else
    data_dir=${XDG_DATA_HOME:-"$HOME/.local/share"}
    dest="$data_dir/poki/models/$file_name"
fi
url="https://huggingface.co/ggerganov/whisper.cpp/resolve/main/$file_name"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    elif command -v openssl >/dev/null 2>&1; then
        openssl dgst -sha256 "$1" | awk '{print $NF}'
    else
        echo "fetch-stt-model: need sha256sum, shasum, or openssl" >&2
        exit 1
    fi
}

fetch_file() {
    url=$1
    out=$2
    if command -v curl >/dev/null 2>&1; then
        curl -fL --retry 2 --connect-timeout 15 -o "$out" "$url"
    elif command -v wget >/dev/null 2>&1; then
        wget -q -O "$out" "$url"
    else
        echo "fetch-stt-model: need curl or wget to download the model" >&2
        exit 1
    fi
}

if [ -f "$dest" ]; then
    got=$(sha256_file "$dest")
    if [ "$got" = "$expected" ]; then
        echo "fetch-stt-model: already present and verified: $dest"
        exit 0
    fi
    echo "fetch-stt-model: existing file SHA-256 mismatch (refusing): $dest" >&2
    echo "  expected $expected" >&2
    echo "  got      $got" >&2
    exit 1
fi

mkdir -p "$(dirname "$dest")"
tmp="$dest.tmp.$$"
trap 'rm -f "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
fetch_file "$url" "$tmp"
got=$(sha256_file "$tmp")
if [ "$got" != "$expected" ]; then
    echo "fetch-stt-model: downloaded model SHA-256 mismatch (refusing)" >&2
    echo "  expected $expected" >&2
    echo "  got      $got" >&2
    exit 1
fi
chmod 0600 "$tmp"
mv "$tmp" "$dest"
trap - EXIT HUP INT TERM
echo "fetch-stt-model: verified $model -> $dest"
