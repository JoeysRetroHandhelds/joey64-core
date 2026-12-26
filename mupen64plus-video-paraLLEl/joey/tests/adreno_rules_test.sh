#!/bin/sh
# Builds and runs adreno_rules_test.cpp on this PC: CXX=<compiler> sh adreno_rules_test.sh
set -e
cd "$(dirname "$0")"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
${CXX:-c++} -std=c++14 -Wall -Wextra -Wno-format-security -Wno-format-extra-args -Wno-format-nonliteral adreno_rules_test.cpp -o "$OUT/t"
"$OUT/t"
