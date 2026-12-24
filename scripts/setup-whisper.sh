#!/bin/sh
# Fetch, verify, and build the optional whisper.cpp static libraries.
# SPDX-License-Identifier: <LICENSE>
#
# POSIX sh only. Pins the upstream source archive by SHA-256 and installs the
# headers/libraries under build/whisper by default so `make WITH_WHISPER=1`
# can link the local STT engine. Nothing is installed system-wide.
set -eu
umask 077

cd "$(dirname "$0")/.."
root=${1:-build/whisper}

WHISPER_TAG="v1.9.6"
WHISPER_URL="https://github.com/ggerganov/whisper.cpp/archive/refs/tags/${WHISPER_TAG}.tar.gz"
WHISPER_SHA256="7ab15dc88022d2425ad94dcffd8abbf1b6d7018089b4e48d6b40780738e0b445"
src_name="whisper.cpp-1.9.6"
stamp="${WHISPER_TAG} ${WHISPER_SHA256}"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    elif command -v openssl >/dev/null 2>&1; then
        openssl dgst -sha256 "$1" | awk '{print $NF}'
    else
        echo "setup-whisper: need sha256sum, shasum, or openssl" >&2
        exit 1
    fi
}

fetch_file() {
    url=$1
    dest=$2
    if command -v curl >/dev/null 2>&1; then
        curl -fL --retry 2 --connect-timeout 15 -o "$dest" "$url"
    elif command -v wget >/dev/null 2>&1; then
        wget -q -O "$dest" "$url"
    else
        echo "setup-whisper: need curl or wget to download the source" >&2
        exit 1
    fi
}

if [ -f "$root/VERSION" ] && [ "$(cat "$root/VERSION")" = "$stamp" ] &&
   [ -f "$root/include/whisper.h" ] && [ -f "$root/lib/libwhisper.a" ] &&
   [ -f "$root/lib/libggml.a" ] && [ -f "$root/lib/libggml-cpu.a" ] &&
   [ -f "$root/lib/libggml-base.a" ]; then
    echo "setup-whisper: already built at $root"
    exit 0
fi

if ! command -v cmake >/dev/null 2>&1; then
    echo "setup-whisper: cmake is required (install cmake and a C++ compiler)" >&2
    exit 1
fi
if ! command -v c++ >/dev/null 2>&1 && ! command -v g++ >/dev/null 2>&1 &&
   ! command -v clang++ >/dev/null 2>&1; then
    echo "setup-whisper: a C++ compiler is required (g++ or clang++)" >&2
    exit 1
fi

mkdir -p "$root/downloads" "$root/include" "$root/lib"
archive="$root/downloads/whisper.cpp-${WHISPER_TAG}.tar.gz"
if [ -f "$archive" ]; then
    got=$(sha256_file "$archive")
    if [ "$got" != "$WHISPER_SHA256" ]; then
        echo "setup-whisper: SHA-256 mismatch for $archive (refusing)" >&2
        echo "  expected $WHISPER_SHA256" >&2
        echo "  got      $got" >&2
        exit 1
    fi
else
    tmp="$archive.tmp.$$"
    trap 'rm -f "$tmp"' EXIT
    trap 'exit 1' HUP INT TERM
    fetch_file "$WHISPER_URL" "$tmp"
    got=$(sha256_file "$tmp")
    if [ "$got" != "$WHISPER_SHA256" ]; then
        echo "setup-whisper: SHA-256 mismatch for downloaded archive (refusing)" >&2
        echo "  expected $WHISPER_SHA256" >&2
        echo "  got      $got" >&2
        exit 1
    fi
    mv "$tmp" "$archive"
    trap - EXIT HUP INT TERM
fi

rm -rf "$root/src" "$root/build"
mkdir -p "$root/src" "$root/build"
tar -xzf "$archive" -C "$root/src"
src="$root/src/$src_name"
if [ ! -f "$src/CMakeLists.txt" ]; then
    echo "setup-whisper: unexpected archive layout (missing $src/CMakeLists.txt)" >&2
    exit 1
fi

jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
cmake -S "$src" -B "$root/build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DBUILD_SHARED_LIBS=OFF \
    -DWHISPER_BUILD_TESTS=OFF \
    -DWHISPER_BUILD_EXAMPLES=OFF \
    -DWHISPER_BUILD_SERVER=OFF \
    -DWHISPER_ALL_WARNINGS=OFF \
    -DGGML_NATIVE=OFF \
    -DGGML_OPENMP=OFF
cmake --build "$root/build" --target whisper -j"$jobs"

cp "$src"/include/*.h "$root/include/"
cp "$src"/ggml/include/*.h "$root/include/"
cp "$root/build/src/libwhisper.a" "$root/lib/libwhisper.a"
cp "$root/build/ggml/src/libggml.a" "$root/lib/libggml.a"
cp "$root/build/ggml/src/libggml-cpu.a" "$root/lib/libggml-cpu.a"
cp "$root/build/ggml/src/libggml-base.a" "$root/lib/libggml-base.a"
printf '%s\n' "$stamp" > "$root/VERSION"
echo "setup-whisper: built $root (headers in include/, static libs in lib/)"
