#!/bin/sh
# Builds and runs pass_size_test.cpp on this PC: CXX=<compiler> sh pass_size_test.sh
set -e
cd "$(dirname "$0")"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
${CXX:-c++} -std=c++14 -Wall -Wextra -Wno-format-security -Wno-format-extra-args -Wno-format-nonliteral pass_size_test.cpp -o "$OUT/t"
"$OUT/t"
