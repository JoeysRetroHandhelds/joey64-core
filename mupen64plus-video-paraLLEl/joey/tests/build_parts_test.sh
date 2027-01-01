#!/bin/sh
# Builds and runs build_parts_test.cpp on this PC: CXX=<compiler> sh build_parts_test.sh
set -e
cd "$(dirname "$0")"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
${CXX:-c++} -std=c++14 -Wall -Wextra -pthread build_parts_test.cpp -o "$OUT/t"
"$OUT/t"
