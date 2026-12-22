/*
 * arMLEt - s2dex2_sprite.c: G_OBJ_SPRITE of S2DEX 2.x: the closed form of s2dex1_sprite.c on the 2.x DMEM layout (s2dex2_int.h)
 *
 * The object at 0x3c0, the matrix at 0x1e0 and the flip table at 0x2c0 are read from the 2.08 data segment. Not checked against the microcode word for word: only N64_WIDE uses it (hle_s2dex2.c),
 * which draws the sprite in other places than the microcode does anyway; without it the front-end still declines the task.
 *
 * Copyright (C) 2026 arMLEt contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define S2_SPRITE_2X 1
#include "s2dex1_sprite.c"
