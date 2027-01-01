/*
 * arMLEt - ucode_known.h: the graphics microcodes of the games whose derived builds were proven before (docs/design.md, "The known microcodes")
 *
 * Each is a cache entry as a long run of its games left it: the derived record, latched, with the command kinds its validated tasks used. Such a build runs natively from its first
 * task, is not probed or sampled, and its kind gate stays: a task with a command kind that is not in the entry goes to the JIT and is validated.
 *
 * Copyright (C) 2026 arMLEt contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ARMLET_UCODE_KNOWN_H
#define ARMLET_UCODE_KNOWN_H

#include "ucache.h"

#define UCODE_KNOWN_WORDS (sizeof(struct ucache_entry) / 4)
extern const unsigned ucode_known_n;
extern const uint32_t ucode_known[][UCODE_KNOWN_WORDS];

#endif
