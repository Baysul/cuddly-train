#!/bin/sh
# Builds xivperf_native.dll with mingw-w64: build.sh [output directory, default ./bin]
# It keeps its symbols, so profiles can name the functions.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/bin}
mkdir -p "$out"
x86_64-w64-mingw32-gcc -std=gnu11 -O2 -Wall -Wextra -Werror -shared -static-libgcc \
    -Wl,--no-insert-timestamp -Wl,--disable-auto-image-base \
    -o "$out/xivperf_native.dll.tmp" "$here"/src/*.c
mv -f "$out/xivperf_native.dll.tmp" "$out/xivperf_native.dll"   # never rewrites a file the game has loaded
