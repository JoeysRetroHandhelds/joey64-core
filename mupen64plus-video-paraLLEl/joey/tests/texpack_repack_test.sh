#!/bin/sh
# Builds and runs texpack_repack_test.cpp on a PC (Linux or WSL, needs zlib's headers): plain, then with ASan and UBSan.
# With a .hts (and save points' MB apart) it times that file instead: a single pass, one with save points, one resumed.
set -e
cd "$(dirname "$0")/.."
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
build() { # <name> <flags>
  n=$1; shift
  for c in lz4/lz4.c lz4/lz4hc.c zstd/common/*.c zstd/decompress/*.c; do gcc "$@" -DZSTD_DISABLE_ASM -c "$c" -o "$T/$(echo "$c" | tr / _).o"; done
  g++ "$@" -std=c++17 -Wall -Wextra texpack_repack.cpp tests/texpack_repack_test.cpp "$T"/*.o -lz -o "$T/$n"
}
build plain -O2
if [ -n "$1" ]; then "$T/plain" "$T" "$@"; exit; fi
"$T/plain" "$T"
build san -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined
"$T/san" "$T" quick
