/*
 * arMLEt - probe.h: the probe (docs/design.md, "The probe"): a graphics microcode with no table entry is derived (derive.c) and, when the derivation says EXACT or NEAR, its derived build is
 * tried on canned display lists against the JIT while the JIT goes on running the game's own tasks. A pass is remembered in the ucode cache (ucache.h).
 *
 * Copyright (C) 2026 arMLEt contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ARMLET_PROBE_H
#define ARMLET_PROBE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "armlet.h"
#include "gfx_ucode.h"
#include "hle.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef ARMLET_NATIVE
void armlet_probe_init(struct armlet_ctx *c);       /* InitiateRSP: reads the configuration, opens the cache */
void armlet_probe_reset(void);                      /* RomClosed: forgets the pairs and the latched builds (the cache file stays) */

/* A graphics task of ucode `u` is about to run on the JIT (or natively). When the ucode has no handler (or ARMLET_PROBE_FORCE is on), this derives its record on first sight and runs the probe's
 * canned tasks a few at a time on the following calls. Never changes the task: the RSP state, the JIT's state and the RDRAM are as they were when it returns. */
void armlet_probe_offer(struct armlet_ctx *c, const struct armlet_ucode_id *u);

/* The front-end saw a G_LOAD_UCODE of the text at `text` with the data image at `data` (the image of DMEM 0, `len` bytes: the command fills DMEM 0x180 .. len from it): the next offer derives and probes that text too (S2DEX loaded by Kirby 64 and Ocarina of Time). */
void armlet_probe_note_load(uint32_t text, uint32_t data, uint32_t len);

/* Whether a native handler may run this task (docs/design.md, "The background validator and the latch policy"): a derived build only once it latched, for the (text, data) pair it was
 * derived for, and not when this task is one the validator samples (it then runs on the JIT and is captured). Registered builds: yes, unless the task is sampled for a loaded text. */
bool armlet_probe_gate(struct armlet_ctx *c, const struct armlet_ucode_id *u);
/* the native handler declined the task (the JIT runs it): the validator may take it (a command kind a latched build has not validated; a G_LOAD_UCODE of a candidate text) */
void armlet_probe_declined(struct armlet_ctx *c, const struct armlet_ucode_id *u);

/* A pair's outcome, for the offline harness and the tests */
enum { PROBE_OUT_NONE, PROBE_OUT_NO_CANDIDATE, PROBE_OUT_UNSUPPORTED, PROBE_OUT_PASS, PROBE_OUT_PASS_TOL, PROBE_OUT_FAIL, PROBE_OUT_INCONCLUSIVE, PROBE_OUT_PENDING };
struct probe_summary {
    int outcome;                    /* PROBE_OUT_* */
    int verdict, family;            /* the derivation's (DERIVE_*) */
    int from_cache;
    int latched;
    int rec_equal_registered;       /* ARMLET_PROBE_FORCE: the derived record equals the registered one (1), differs (0), or not asked (-1) */
    const char *first_diff;         /* the first field that differs, or NULL */
    unsigned n_tasks, n_equal, n_tol, n_declined, n_mismatch, n_inconclusive;
    int tier;                       /* UC_TIER_*: a loose-tier pair */
    int default_rec;                /* the loose tier's default-record arm */
    unsigned n_numeric;             /* validated real tasks that differed within the loose tolerance (all sessions) */
    double derive_ms, probe_ms;
    char note[200];
};
int armlet_probe_summary(uint64_t text_id, struct probe_summary *out);   /* 0: the pair is known */
/* test aid (tools/hle/probe_replay.c --task): the canned tasks with a registered build, no derivation, all at once; returns the number that differed from the JIT (or -1) */
int armlet_probe_run_registered(struct armlet_ctx *c, const struct hle_ucode *u);
#else
static inline void armlet_probe_init(struct armlet_ctx *c) { (void)c; }
static inline void armlet_probe_reset(void) {}
static inline void armlet_probe_offer(struct armlet_ctx *c, const struct armlet_ucode_id *u) { (void)c; (void)u; }
static inline void armlet_probe_note_load(uint32_t text, uint32_t data, uint32_t len) { (void)text; (void)data; (void)len; }
static inline bool armlet_probe_gate(struct armlet_ctx *c, const struct armlet_ucode_id *u) { (void)c; (void)u; return true; }
static inline void armlet_probe_declined(struct armlet_ctx *c, const struct armlet_ucode_id *u) { (void)c; (void)u; }
#endif

/* N64_WIDE (f3d.c): off while a canned task runs; set in the environment */
void armlet_wide_pause(int on);
void armlet_wide_start(void);                           /* a game starts or is reset */
struct armlet_ctx;
void armlet_wide_task(const struct armlet_ctx *c, int own);     /* before a fresh graphics task: is its picture drawn wide? own: a microcode with commands of its own, its list is not read ahead */
void armlet_wide_loaded(uint32_t h_start, uint32_t v_start, uint32_t y_scale, uint32_t v_sync);        /* a save state was loaded (not run-ahead's own): its VI registers */
int armlet_wide_env(void);
void armlet_wide_task_jit(const struct armlet_ctx *c);          /* the same for a microcode without a native build */
void armlet_wide_dma(uint32_t *w);
void armlet_wide_data(uint32_t source, uint32_t length);        /* a long copy to the start of DMEM: a microcode's data */
void armlet_wide_jit_begin(const struct armlet_ctx *c, int fresh, void (*feed)(const uint32_t *words, unsigned pairs));        /* the 2D of a task on the recompiler (wide_jit.h) */
int armlet_wide_jit_take(const struct armlet_ctx *c);
void armlet_wide_jit_end(void);
int armlet_wide_lock(void);                             /* the 2D state is the emulation thread's until armlet_wide_unlock(what this gave): no replay (wide_replay.h) runs */
void armlet_wide_unlock(int locked);
struct wide_replay;
int armlet_wide_replay_take(struct wide_replay **to);
void armlet_wide_replay_begin(const struct wide_replay *from);
void armlet_wide_replay_end(void);

#ifdef __cplusplus
}
#endif

#endif
