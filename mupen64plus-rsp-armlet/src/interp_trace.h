/*
 * Joey64 interpolation study, phase P0 (developer only): a trace of what the native F3D front-end did, frame by frame.
 * Compiled only with -DJOEY64_INTERP_TRACE (ndk-build INTERP_TRACE=1); switched on by the environment N64_ITR=<file>.
 * Nothing here changes emulation: every hook only reads. Format: tools/interp/README.md in joey64-notes (docs/interp-p0/).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef JOEY64_INTERP_TRACE_H
#define JOEY64_INTERP_TRACE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    ITR_VI = 1,         /* one VI interrupt */
    ITR_PRESENT = 2,    /* one retro_run's end: the core's swap or a dupe */
    ITR_TASK = 3,       /* one RSP task as dispatched: its outcome; a native F3D task's commands follow it */
    ITR_CMD = 4,        /* one display-list command the native front-end executed (with its operand for MTX / VTX / MOVEMEM) */
    ITR_UCODE = 5,      /* f3d_run's start: the build, the run count within the task */
    ITR_NOTE = 6,       /* text: trace start, overflow, the file cap */
    ITR_TABLE = 7,      /* N64_ITR_TABLE: words of a RAM table at every present (an evaluation label source, e.g. a game's object pool) */
};

enum {
    ITR_OUT_NOT_GFX = 0,    /* not a graphics task (audio, a bare program): the JIT */
    ITR_OUT_NATIVE = 1,     /* the native front-end ran it and committed */
    ITR_OUT_DECLINED = 2,   /* offered to the native path, declined (its provisional commands discarded): the JIT ran it */
    ITR_OUT_NO_NATIVE = 3,  /* a graphics task with no native handler that ran (never offered or not allowed): the JIT */
    ITR_OUT_CONTINUED = 4,  /* a continued or yield-resumed task */
};

extern int itr_on;                  /* the file is open */
extern __thread int itr_live;       /* the emulation thread inside armlet_gfx_try_native (the validator's thread never is) */
extern int itr_offered;
/* the identity replay (hle/interp_ident.c, P1 prerequisite) */
extern int itr_ident, itr_ident_cap;
extern uint64_t itr_offer_id;
void itr_note(const char *s);
void itr_ident_words(const uint32_t *w, unsigned n);
void itr_ident_begin(int fresh_gfx, uint32_t sp_pc);
void itr_ident_end(int native);             /* dispatch.c: the task was handed to a native front-end's run */

void itr_init(void);                /* reads N64_ITR, opens the file (once) */
void itr_task_begin(const uint32_t *dmem);
void itr_task_end(int outcome, const char *why);
void itr_f3d_begin(uint32_t build_tag);
void itr_cmd(uint32_t addr, uint32_t w0, uint32_t w1, uint32_t depth_kind, uint32_t seg_addr, const uint32_t *payload, unsigned nwords);
void itr_rdp_cmd(const uint32_t *words, unsigned n);
void itr_audio(const void *buf, size_t bytes);
void itr_vi(uint32_t origin, uint32_t width, uint32_t status, uint32_t v_current);
void itr_present(int swap, int valid, unsigned w, unsigned h, const uint32_t *rdram, uint32_t rdram_size);

#ifdef __cplusplus
}
#endif
#endif
