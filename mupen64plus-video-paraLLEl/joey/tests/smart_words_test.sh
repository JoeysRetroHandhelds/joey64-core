#!/bin/sh
# Builds and runs smart_words_test.cpp on this PC: CXX=<compiler> sh smart_words_test.sh. Also that rdp.cpp's two looks use it.
set -e
cd "$(dirname "$0")"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
${CXX:-c++} -std=c++14 -Wall -Wextra smart_words_test.cpp -o "$OUT/t"
"$OUT/t"
[ "$(grep -c 'touches_locked_words(offset, \(bytes\|8\))' ../../rdp.cpp)" = 2 ] || { echo "rdp.cpp doesn't look in whole words"; exit 1; }
