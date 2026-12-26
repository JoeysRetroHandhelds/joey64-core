#!/bin/sh
# Builds and runs switch_wait_test.cpp on this PC: CXX=<compiler> sh switch_wait_test.sh
set -e
cd "$(dirname "$0")"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
${CXX:-c++} -std=c++14 -Wall -Wextra switch_wait_test.cpp -o "$OUT/t"
"$OUT/t"
