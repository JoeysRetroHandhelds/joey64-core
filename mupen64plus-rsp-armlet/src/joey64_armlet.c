/*
 * Joey64 - joey64_armlet.c: arMLEt's task-level native graphics path inside the libretro core.
 *
 * Upstream, arMLEt is a Mupen64Plus RSP plugin: plugin.c owns the plugin API, rsp-hle's task detection runs first and hands every
 * graphics task to HleForwardTask() (hle_glue.c), which offers it to the native path and otherwise runs parallel-rsp's JIT. In
 * Joey64's core parallel-RSP is linked in and is the RSP; HLE audio is its own hook (parallel.cpp, hleTryAudioTask). So this file
 * takes the place of plugin.c and hle_glue.c: parallel.cpp's parallelRSPDoRspCycles calls joey64_armlet_do_rsp_cycles() for every
 * call the audio hook did not take, which does what HleForwardTask() does, and arMLEt's own "run this task on the JIT" goes to
 * prsp_jit_task() (prsp_bridge.h).
 *
 * Off unless the env N64_RSP_NATIVE=1 is set (Joey64 sets it on every GPU), and then only together with N64_RSP_BJIT=1 (the fork's hooks belong to that JIT).
 * Off, joey64_armlet_active stays 0 and parallel.cpp never calls in here. Read at InitiateRSP.
 *
 * The RDP: upstream the native path needs foir behind arMLEt's coalescing callback (rdp_defer.c), because the commit replays the task's
 * DPC_START / END / STATUS writes and its ProcessRdpList calls through the fork's MTC0 code. Here the callback is parallel-RDP's,
 * called directly (rdp_direct): the replay makes the same calls in the same order as a JIT run of the task. ARMLET_RDP_COALESCE=on
 * puts arMLEt's coalescing in front of it instead (a test switch; auto resolves to off, the video plugin is not foir).
 *
 * Copyright (C) 2026 Joey64 contributors; arMLEt (C) 2026 arMLEt contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef JOEY64_INTERP_TRACE
#include "interp_gen.h"
#include "interp_trace.h"
const char *armlet_hle_last_why(void);
#endif
#include <stdlib.h>
#include <string.h>

#include "armlet.h"
#include "config.h"
#include "dispatch.h"
#include "gfx_ucode.h"
#include "hle/hle.h"
#include "hle/probe.h"

extern void (*rsp_wide_data)(uint32_t source, uint32_t length);         /* the same: a copy of 512 bytes or more to the start of DMEM */
extern void (*rsp_wide_dma)(uint32_t *words);           /* parallel-RSP, cp0.cpp: a 64-byte copy into DMEM was made (N64_WIDE) */
#include "hle/validate.h"
#include "prsp_bridge.h"
#include "rdp_defer.h"
#include "ustats.h"

/* parallel-RDP's RDP list entry (mupen64plus-video-paraLLEl/parallel.cpp); weak: a build without parallel-RDP has none */
void parallelProcessRDPList(void);
#pragma weak parallelProcessRDPList
/* the same for commands given as words, two a pair (rdp.cpp) */
void parallel_feed_rdp(const uint32_t *words, unsigned pairs);
#pragma weak parallel_feed_rdp

/* The core's hooks for RDRAM parallel-RDP may still be using (mupen64plus-core rdram.c / memory.h), which parallel-RSP's own DMA goes through: the async DMA guard
 * (NULL unless parallel-RDP set it; rdram_dma_guard_src tags the call as the RSP's) and smart sync's copy alias (a weak default in memory.c returns NULL). */
extern void (*rdram_dma_guard)(uint32_t dram_addr, uint32_t length);
extern void (*rdram_dma_guard_end)(void);
extern int rdram_dma_guard_src;
void *rdp_smart_alias_base(uint32_t offset, uint32_t len, int write);

/* the commit's replay of a native task's RDRAM writes: the guard as the fork's rsp_dma_write calls it (and N64_RDP_ASYNC_GUARD_RSP=0 leaves it out there too) */
static void host_dma_guard(uint32_t dram, uint32_t len)
{
    static int rsp_guard = -1;
    if (rsp_guard < 0) {
        const char *e = getenv("N64_RDP_ASYNC_GUARD_RSP");
        rsp_guard = !(e && e[0] == '0');
    }
    if (!rdram_dma_guard || !rsp_guard)
        return;
    rdram_dma_guard_src = 1;
    rdram_dma_guard(dram & 0x7ffffc, len);
    rdram_dma_guard_src = 0;
}

/* after the guarded writes, as the fork's DMA ends: the read guard (N64_AGUARD_READ) shuts again the pages the guard opened */
static void host_dma_guard_end(void)
{
    if (rdram_dma_guard_end)
        rdram_dma_guard_end();
}

int joey64_armlet_active;
static struct armlet_ctx l_ctx;

/* DEV (2026-12-10, the OoT slowdown): ARMLET_PROF=1 times every task that reaches arMLEt and the video plugin's ProcessRdpList calls inside it,
 * logged every 256 tasks (hle_core.c adds the native split). */
struct armlet_prof armlet_prof;
uint64_t joey64_rdp_wait_ns(void);
#pragma weak joey64_rdp_wait_ns
static void (*l_prof_real)(void);
static uint32_t *l_prof_cur, *l_prof_end;
static void prof_rdp(void)
{
    uint64_t t0 = armlet_prof_now();
    uint32_t c0 = *l_prof_cur & 0xfffff8, e0 = *l_prof_end & 0xfffff8;
    armlet_prof.rdp_calls++;
    if (e0 > c0)
        armlet_prof.rdp_bytes += e0 - c0;
    l_prof_real();
    armlet_prof.rdp_ns += armlet_prof_now() - t0;
}
static void stream_rdp(void)
{
    if (!armlet_hle_stream_skip() && !armlet_wide_jit_take(&l_ctx))
        armlet_host_process_rdp_list();
}

static void prof_log(void)
{
    struct armlet_prof *q = &armlet_prof;
    double n = q->tasks ? (double)q->tasks : 1.0, nn = q->n_native ? (double)q->n_native : 1.0;
    armlet_log(M64MSG_INFO, "prof: %u tasks (%u native): %.1f us each, RDP %.1f us in %.1f calls (%.0f bytes), GPU waits %.1f us; JIT tasks %.1f us",
               (unsigned)q->tasks, (unsigned)q->n_native, q->task_ns / n / 1e3, q->rdp_ns / n / 1e3, q->rdp_calls / n, q->rdp_bytes / n,
               q->wait_ns / n / 1e3, q->tasks > q->n_native ? q->jit_ns / (double)(q->tasks - q->n_native) / 1e3 : 0.0);
    if (q->n_native)
        armlet_log(M64MSG_INFO, "prof: native: run %.1f us, undo %.1f us, replay %.1f us (RDP %.1f us of it), %.0f bytes logged, %.0f undone, %.0f DMA records, %.0f DPC records",
                   q->run_ns / nn / 1e3, q->undo_ns / nn / 1e3, q->replay_ns / nn / 1e3, q->replay_rdp_ns / nn / 1e3, q->arena / nn, q->undo_bytes / nn,
                   q->dma_recs / nn, q->dpc_recs / nn);
    memset(q, 0, sizeof(*q));
    q->on = 1;
}
static int l_open;                      /* between InitiateRSP and RomClosed / unload: something to stop */

static int env_on(const char *name)
{
    const char *e = getenv(name);
    return e && *e == '1';
}

extern m64p_rom_header ROM_HEADER;     /* mupen64plus-core, main/rom.h */
/* Resident Evil 2 by the ROM's game code: NREE (USA, both revisions), NREP (Europe), NB5J (Biohazard 2, Japan) */
static int rom_is_re2(void)
{
    const unsigned char *h = (const unsigned char *)&ROM_HEADER;
    return !memcmp(h + 0x3b, "NREE", 4) || !memcmp(h + 0x3b, "NREP", 4) || !memcmp(h + 0x3b, "NB5J", 4);
}

/* F3DEX.Rej 2.06's lit vertices on the native path (hle/rej_dmem.h, rej206_lit_on) */
int armlet_rej206_lit, armlet_rej206_noted;
void armlet_rej206_note(void)
{
    armlet_rej206_noted = 1;
    armlet_log(M64MSG_INFO, "hle: F3DEX.Rej 2.06 lighting runs natively (%s)", rom_is_re2() ? "Resident Evil 2" : armlet_rej206_lit == 2 ? "interpolation" : "ARMLET_REJ206_LIT=1");
}

/* parallelRSPInitiateRSP, before it stores the RSP_INFO: reads the switches and the settings; may put the coalescing callback in info->ProcessRdpList */
int joey64_armlet_pre_init(RSP_INFO *info)
{
    struct armlet_ctx *c = &l_ctx;

    if (l_open) {                       /* (a second InitiateRSP without RomClosed: stop what the first one started) */
        armlet_hle_reset();
        l_open = 0;
    }
    joey64_armlet_active = 0;
    armlet_wide_start();
    if (!env_on("N64_RSP_NATIVE"))
        return 0;
    if (!env_on("N64_RSP_BJIT")) {
        armlet_log(M64MSG_WARNING, "N64_RSP_NATIVE=1 needs N64_RSP_BJIT=1 (the native path's hooks belong to that JIT): native graphics stay off");
        return 0;
    }
    memset(&c->rsp, 0, sizeof(c->rsp));
    c->rsp = *info;
    c->cached_seen = 0;
    armlet_config_load(&c->cfg);        /* (no config section in the core: the defaults, then the ARMLET_* environment) */
    rsp_wide_dma = armlet_wide_env() ? armlet_wide_dma : NULL;
    rsp_wide_data = armlet_wide_env() ? armlet_wide_data : NULL;
    if (c->cfg.probe && armlet_wide_env()) {
        /* N64_WIDE: only native tasks are widened. The validator (a real task on the JIT against its native replay) would see two different
         * pictures, and each task it samples would be drawn unwidened: a build runs as soon as its canned tasks are equal, one with a few
         * unexplained words too when they all are (not the default-record arm). */
        c->cfg.probe_latch = c->cfg.probe_loose = 1;
        c->cfg.probe_default = 0;
    }
    c->prsp = *info;
    armlet_rdp_defer_init(c);           /* ARMLET_RDP_COALESCE=on only: its callback goes in front of the video plugin's */
    c->cfg.rdp_direct = !c->cfg.rdp_coalesce && info->ProcessRdpList && info->ProcessRdpList == parallelProcessRDPList;
    if (c->cfg.gfx_mode != ARMLET_GFX_HLE) {
        armlet_rdp_defer_reset();
        armlet_log(M64MSG_INFO, "ARMLET_GFX=lle: native graphics off");
        return 0;
    }
    info->ProcessRdpList = c->prsp.ProcessRdpList;
    if (env_on("ARMLET_PROF") && info->ProcessRdpList) {
        armlet_prof.on = 1;
        l_prof_real = info->ProcessRdpList;
        l_prof_cur = info->DPC_CURRENT_REG;
        l_prof_end = info->DPC_END_REG;
        info->ProcessRdpList = prof_rdp;
        c->prsp.ProcessRdpList = prof_rdp;
    }
    if (c->cfg.rdp_direct && !(getenv("ARMLET_HLE_STREAM") && getenv("ARMLET_HLE_STREAM")[0] == '0')) {
        /* streaming (hle_core.c): native runs call the plugin themselves; the fork's calls go through stream_rdp, which skips the lists a declined native run already fed */
        armlet_host_process_rdp_list = info->ProcessRdpList;
        info->ProcessRdpList = stream_rdp;
        c->prsp.ProcessRdpList = stream_rdp;
    } else {
        armlet_host_process_rdp_list = NULL;
    }
    if (!c->cfg.rdp_coalesce && !c->cfg.rdp_direct)
        armlet_log(M64MSG_WARNING, "the video plugin is not parallel-RDP: every graphics task stays on the JIT");
    armlet_log(M64MSG_INFO, "N64_RSP_NATIVE=1: graphics tasks of the ucodes with a task-level native front-end run natively, the rest on parallel-RSP's JIT (RDP %s)",
               c->cfg.rdp_coalesce ? "through arMLEt's coalescing" : "called directly");
    joey64_armlet_active = 1;
    return 1;
}

/* parallelRSPInitiateRSP, after the CPU state is set up */
void joey64_armlet_post_init(void)
{
    struct armlet_ctx *c = &l_ctx;
    if (!joey64_armlet_active)
        return;
    ARMLET_NATIVE_INIT(c);              /* after parallel-rsp: the hook needs its CPU state */
    armlet_host_rdram = c->rsp.RDRAM;   /* (the fork's RDRAM view is RSP_INFO.RDRAM: parallel.cpp set_rdram) */
    armlet_host_dma_guard = host_dma_guard;
    armlet_host_dma_guard_end = host_dma_guard_end;
    armlet_host_rdram_alias = rdp_smart_alias_base;
    armlet_hle_init(c);
    {   /* ARMLET_REJ206_LIT (tests): 0 never, 1 in every game */
        const char *e = getenv("ARMLET_REJ206_LIT");
        armlet_rej206_lit = e && *e ? *e != '0' : rom_is_re2() ? 1 : 2;
        armlet_rej206_noted = 0;
    }
#ifdef JOEY64_INTERP_TRACE
    itr_init();
    itp_init();
#endif
    l_open = 1;
}

static unsigned int joey64_armlet_do_rsp_cycles_(unsigned int cycles);
/* what hle_glue.c's HleForwardTask does, for every call parallel.cpp's audio hook did not take (HALT is clear, a stale BROKE cleared) */
unsigned int joey64_armlet_do_rsp_cycles(unsigned int cycles)
{
    struct armlet_ctx *c = &l_ctx;
    unsigned int r;

    if (armlet_prof.on) {
        uint64_t t0 = armlet_prof_now(), w0 = joey64_rdp_wait_ns ? joey64_rdp_wait_ns() : 0, n0 = armlet_prof.n_native;
        r = joey64_armlet_do_rsp_cycles_(cycles);
        t0 = armlet_prof_now() - t0;
        armlet_prof.task_ns += t0;
        if (armlet_prof.n_native == n0)
            armlet_prof.jit_ns += t0;
        if (joey64_rdp_wait_ns)
            armlet_prof.wait_ns += joey64_rdp_wait_ns() - w0;
        if (++armlet_prof.tasks == 256)
            prof_log();
        return r;
    }
    return joey64_armlet_do_rsp_cycles_(cycles);
}

static unsigned int joey64_armlet_do_rsp_cycles_(unsigned int cycles)
{
    struct armlet_ctx *c = &l_ctx;
    unsigned int r;
    int wide_locked = 0;

#ifdef JOEY64_INTERP_TRACE
    /* (developer only, the interpolation study P0) the task's outcome; a native task's commands are committed only when try_native says it ran */
    if (itr_on || itp_on) {
        const uint32_t *dm = (const uint32_t *)c->rsp.DMEM;
        int gfx = dm[0xfcc >> 2] <= 0x1000 && dm[0xfc0 >> 2] == 1;
        int cont = gfx && ((*c->rsp.SP_PC_REG & 0xfff) != 0 || (dm[0xfc4 >> 2] & 1));
        if (itr_on) {
            itr_task_begin(dm);
            itr_ident_begin(gfx && !cont, *c->rsp.SP_PC_REG);
        }
        /* (developer only, interpolation P2) the real task recorded for the generated frame (interp_gen.c) */
        itr_offered = 0;
        itr_offer_id = 0;
        itp_task_begin(gfx && !cont, *c->rsp.SP_PC_REG);
        if (armlet_gfx_try_native(c)) {
            itp_task_end(!cont, NULL);
            if (itr_on) {
                itr_task_end(cont ? ITR_OUT_CONTINUED : ITR_OUT_NATIVE, NULL);
                itr_ident_end(!cont);
            }
            return cycles;
        }
        itp_task_end(0, itr_offered ? armlet_hle_last_why() : NULL);
        if (itr_on) {
            itr_ident_end(0);
            itr_task_end(!gfx ? ITR_OUT_NOT_GFX : cont ? ITR_OUT_CONTINUED : itr_offered ? ITR_OUT_DECLINED : ITR_OUT_NO_NATIVE,
                         itr_offered ? armlet_hle_last_why() : NULL);
        }
        goto jit;
    }
#endif
    if (armlet_gfx_try_native(c))
        return cycles;                  /* (the task ended in BREAK, as a JIT run that returns cycles) */
#ifdef JOEY64_INTERP_TRACE
jit:
#endif
    if (armlet_hle_task_begin(c))
        return cycles;
    armlet_valid_jit_begin(c);          /* (a task the validator samples: captured; src/hle/validate.c) */
    ARMLET_NATIVE_TASK_BEGIN(c);
    armlet_rdp_defer_task_begin(c);
    if (armlet_wide_env() && armlet_host_process_rdp_list && armlet_dmem32(c, ARMLET_TASK_TYPE) == 1) {
        wide_locked = armlet_wide_lock();
        armlet_wide_jit_begin(c, !(*c->rsp.SP_PC_REG & 0xfff) && !(armlet_dmem32(c, ARMLET_TASK_FLAGS) & 1), parallel_feed_rdp);
    }
    if (armlet_ustats_on) {
        uint64_t t0 = armlet_ustats_now();
        r = prsp_jit_task(cycles);
        armlet_ustats_jit(armlet_ustats_now() - t0);
    } else {
        r = prsp_jit_task(cycles);
    }
    armlet_wide_jit_end();
    armlet_wide_unlock(wide_locked);
    armlet_rdp_defer_task_end();
    armlet_valid_jit_end(c);
    armlet_hle_task_end(c);
    return r;
}

void wide_board_stop(void);              /* wide_board.h, in hle_f3dex2.c: its threads end before the ROM goes */
/* parallelRSPRomClosed: what plugin.c's RomClosed does; stops and joins the validator thread */
void joey64_armlet_rom_closed(void)
{
    if (!l_open)
        return;
    armlet_ustats_flush();
    armlet_gfx_reset();
    armlet_rdp_defer_reset();
    ARMLET_NATIVE_RESET();
    armlet_hle_reset();
    wide_board_stop();
    l_open = 0;
}

/* core unload (retro_deinit): the same, for a run that ended without RomClosed */
void joey64_armlet_shutdown(void)
{
    joey64_armlet_rom_closed();
    joey64_armlet_active = 0;
}
