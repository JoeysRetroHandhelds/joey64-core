#!/bin/sh
# Builds and runs cheat_undo_test.c (CC: clang by default, "zig cc" works too)
cd "$(dirname "$0")/../src" || exit 1
o=${TMPDIR:-/tmp}/cheat_undo_test.exe
${CC:-clang} -g -O1 -fsanitize=undefined -DM64P_CORE_PROTOTYPES -DNEW_DYNAREC=0 -I. -I../subprojects/md5 \
  -I../../libretro-common/include -I../../custom/mupen64plus-core -I../../libretro -include string.h -Wno-everything \
  ../tests/cheat_undo_test.c -o "$o" && "$o"
