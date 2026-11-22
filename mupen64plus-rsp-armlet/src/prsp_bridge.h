/*
 * The parallel-rsp entry points (parallel.cpp, extern "C"), linked into this module. The fork's own plugin entry
 * (m64p_plugin_entry.cpp) is not used: armlet owns the Mupen64Plus plugin API.
 *
 * Joey64: parallel-RSP is linked into the libretro core and its parallelRSPDoRspCycles is the core's RSP entry, which hands
 * a task to arMLEt first (src/joey64_armlet.c). arMLEt's own calls for "the JIT runs this task" go to prsp_jit_task(), the
 * same run without the audio hook and without arMLEt, so they cannot come back here.
 */
#ifndef ARMLET_PRSP_BRIDGE_H
#define ARMLET_PRSP_BRIDGE_H

#include "m64p_plugin.h"

unsigned int prsp_jit_task(unsigned int cycles);
#define parallelRSPDoRspCycles(cycles) prsp_jit_task(cycles)
#ifdef ARMLET_NATIVE
int prsp_poll_idle_limit(void);         /* PRSP_POLL_IDLE=N of the fork (parallel.cpp): N polls in a row with unchanged registers cut a task; 0: off (always, in Joey64) */
int prsp_poll_yielded(void);            /* Joey64: the last run ended in one of Joey64's poll yields (parallel.cpp) */
#endif

#endif
