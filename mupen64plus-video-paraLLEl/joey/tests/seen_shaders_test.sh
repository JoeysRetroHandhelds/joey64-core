#!/bin/sh
# Builds and runs seen_shaders_test.cpp on this PC: CXX=<compiler> sh seen_shaders_test.sh
set -e
cd "$(dirname "$0")"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
${CXX:-c++} -std=c++14 -Wall -Wextra seen_shaders_test.cpp -o "$OUT/t"
"$OUT/t"
