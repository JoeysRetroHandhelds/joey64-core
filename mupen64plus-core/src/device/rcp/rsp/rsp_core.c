/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rsp_core.c                                              *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2014 Bobby Smiles                                       *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "rsp_core.h"

#include <string.h>
#include <stdlib.h>

#include "device/memory/memory.h"
#include "device/r4300/r4300_core.h"
#include "device/rcp/mi/mi_controller.h"
#include "device/rcp/rdp/rdp_core.h"
#include "device/rcp/ri/ri_controller.h"
#include "device/rdram/rdram.h"
#include "main/main.h"
#include "main/rom.h"
#if defined(PROFILE)
#include "main/profile.h"
#endif
#include "plugin/plugin.h"
#include "api/callbacks.h"
#include "mupen64plus-next_common.h" /* enum rsp_plugin_type (rsp_interrupt_event) */

/* How much of a row at dramaddr is inside the 8 MB of RDRAM. Past it an SP DMA reads zeros and writes nothing, as the PI
 * and SI DMAs here do; it wrapped to the start of memory (libdragon's IPL3 clears memory with zeros it reads from past
 * 8 MB). After parallel-n64 0a7bf964. */
static unsigned int sp_dma_inside(unsigned int dramaddr, unsigned int length)
{
    if (dramaddr >= 0x800000)
        return 0;
    return length < 0x800000 - dramaddr ? length : 0x800000 - dramaddr;
}

static void do_sp_dma(struct rsp_core* sp, const struct sp_dma* dma)
{
    unsigned int i,j;

    unsigned int l = dma->length;

    unsigned int length = ((l & 0xfff) | 7) + 1;
    unsigned int count = ((l >> 12) & 0xff) + 1;
    unsigned int skip = ((l >> 20) & 0xfff);

    unsigned int memaddr = dma->memaddr & 0xff8;
    unsigned int dramaddr = dma->dramaddr & 0xfffff8;

    unsigned char *spmem = (unsigned char*)sp->mem + (dma->memaddr & 0x1000);
    unsigned char *dram = (unsigned char*)sp->ri->rdram->dram;

    if (dma->dir == SP_DMA_READ)
    {
        if (rdram_dma_guard && dramaddr < 0x800000) rdram_dma_guard(dramaddr, sp_dma_inside(dramaddr, count * (length + skip)));
        for(j=0; j<count; j++) {
            const unsigned int inside = sp_dma_inside(dramaddr, length);
            /* Smart sync: a row that misses what the RDP drew goes through the second mapping, no wait. */
            unsigned char *row = dram;
            if (inside == length) {
                void *alias = rdp_smart_alias_base(dramaddr, length, 1);
                if (alias)
                    row = (unsigned char*)alias;
            }
            for(i=0; i<inside; i++)
                row[(dramaddr + i)^S8] = spmem[((memaddr + i)^S8) & 0xfff];
            memaddr += length;
            dramaddr += length;
            if (dramaddr <= 0x800000)
                post_framebuffer_write(&sp->dp->fb, dramaddr - length, length);
            dramaddr = (dramaddr + skip) & 0xfffff8;
        }

        sp->regs[SP_MEM_ADDR_REG] = memaddr & 0xfff;
        sp->regs[SP_DRAM_ADDR_REG] = dramaddr & 0xffffff;
        sp->regs[SP_RD_LEN_REG] = 0xff8;
    }
    else
    {
        /* Dev (N64_AGUARD_READ): drawn bytes still to land wait for their stamp before the copy. */
        if (rdram_read_guard && dramaddr < 0x800000) {
            rdram_dma_guard_src = 1;
            rdram_read_guard(dramaddr, sp_dma_inside(dramaddr, count * (length + skip)));
            rdram_dma_guard_src = 0;
        }
        for(j=0; j<count; j++) {
            const unsigned int inside = sp_dma_inside(dramaddr, length);
            if (dramaddr < 0x800000)
                pre_framebuffer_read(&sp->dp->fb, dramaddr);

            unsigned char *row = dram;
            if (inside == length) {
                void *alias = rdp_smart_alias_base(dramaddr, length, 0);
                if (alias)
                    row = (unsigned char*)alias;
            }
            for(i=0; i<inside; i++)
                spmem[((memaddr + i)^S8) & 0xfff] = row[(dramaddr + i)^S8];
            for(; i<length; i++)
                spmem[((memaddr + i)^S8) & 0xfff] = 0;
            memaddr += length;
            dramaddr = (dramaddr + length + skip) & 0xfffff8;
        }

        sp->regs[SP_MEM_ADDR_REG] = memaddr & 0xfff;
        sp->regs[SP_DRAM_ADDR_REG] = dramaddr & 0xffffff;
        sp->regs[SP_RD_LEN_REG] = 0xff8;
    }

    if (rdram_dma_guard_end) rdram_dma_guard_end();

    /* schedule end of dma event */
    cp0_update_count(sp->mi->r4300);
    add_interrupt_event(&sp->mi->r4300->cp0, RSP_DMA_EVT, (count * length) / 8);
}

static void fifo_push(struct rsp_core* sp, uint32_t dir)
{
    if (sp->regs[SP_DMA_FULL_REG])
    {
        DebugMessage(M64MSG_WARNING, "RSP DMA attempted but FIFO queue already full.");
        return;
    }

    if (sp->regs[SP_DMA_BUSY_REG])
    {
        sp->fifo[1].dir = dir;
        sp->fifo[1].length = dir == SP_DMA_READ ? sp->regs[SP_WR_LEN_REG] : sp->regs[SP_RD_LEN_REG];
        sp->fifo[1].memaddr = sp->regs[SP_MEM_ADDR_REG];
        sp->fifo[1].dramaddr = sp->regs[SP_DRAM_ADDR_REG];
        sp->regs[SP_DMA_FULL_REG] = 1;
        sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_FULL;
    }
    else
    {
        sp->fifo[0].dir = dir;
        sp->fifo[0].length = dir == SP_DMA_READ ? sp->regs[SP_WR_LEN_REG] : sp->regs[SP_RD_LEN_REG];
        sp->fifo[0].memaddr = sp->regs[SP_MEM_ADDR_REG];
        sp->fifo[0].dramaddr = sp->regs[SP_DRAM_ADDR_REG];
        sp->regs[SP_DMA_BUSY_REG] = 1;
        sp->regs[SP_STATUS_REG] |= SP_STATUS_DMA_BUSY;

        do_sp_dma(sp, &sp->fifo[0]);
    }
}

static void fifo_pop(struct rsp_core* sp)
{
    if (sp->regs[SP_DMA_FULL_REG])
    {
        sp->fifo[0].dir = sp->fifo[1].dir;
        sp->fifo[0].length = sp->fifo[1].length;
        sp->fifo[0].memaddr = sp->fifo[1].memaddr;
        sp->fifo[0].dramaddr = sp->fifo[1].dramaddr;
        sp->regs[SP_DMA_FULL_REG] = 0;
        sp->regs[SP_STATUS_REG] &= ~SP_STATUS_DMA_FULL;

        do_sp_dma(sp, &sp->fifo[0]);
    }
    else
    {
        sp->regs[SP_DMA_BUSY_REG] = 0;
        sp->regs[SP_STATUS_REG] &= ~SP_STATUS_DMA_BUSY;
    }
}

static void update_sp_status(struct rsp_core* sp, uint32_t w)
{
    /* clear / set halt */
    if ((w & 0x3) == 0x1) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_HALT;
    if ((w & 0x3) == 0x2) sp->regs[SP_STATUS_REG] |= SP_STATUS_HALT;

    /* clear broke */
    if (w & 0x4) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_BROKE;

    /* clear SP interrupt */
    if ((w & 0x18) == 0x8)
    {
        clear_rcp_interrupt(sp->mi, MI_INTR_SP);
    }
    /* set SP interrupt */
    if ((w & 0x18) == 0x10)
    {
        signal_rcp_interrupt(sp->mi, MI_INTR_SP);
    }

    /* clear / set single step */
    if ((w & 0x60) == 0x20) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SSTEP;
    if ((w & 0x60) == 0x40) sp->regs[SP_STATUS_REG] |= SP_STATUS_SSTEP;

    /* clear / set interrupt on break */
    if ((w & 0x180) == 0x80) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_INTR_BREAK;
    if ((w & 0x180) == 0x100) sp->regs[SP_STATUS_REG] |= SP_STATUS_INTR_BREAK;

    /* clear / set signal 0 */
    if ((w & 0x600) == 0x200) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG0;
    if ((w & 0x600) == 0x400) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG0;

    /* clear / set signal 1 */
    if ((w & 0x1800) == 0x800) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG1;
    if ((w & 0x1800) == 0x1000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG1;

    /* clear / set signal 2 */
    if ((w & 0x6000) == 0x2000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG2;
    if ((w & 0x6000) == 0x4000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG2;

    /* clear / set signal 3 */
    if ((w & 0x18000) == 0x8000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG3;
    if ((w & 0x18000) == 0x10000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG3;

    /* clear / set signal 4 */
    if ((w & 0x60000) == 0x20000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG4;
    if ((w & 0x60000) == 0x40000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG4;

    /* clear / set signal 5 */
    if ((w & 0x180000) == 0x80000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG5;
    if ((w & 0x180000) == 0x100000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG5;

    /* clear / set signal 6 */
    if ((w & 0x600000) == 0x200000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG6;
    if ((w & 0x600000) == 0x400000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG6;

    /* clear / set signal 7 */
    if ((w & 0x1800000) == 0x800000) sp->regs[SP_STATUS_REG] &= ~SP_STATUS_SIG7;
    if ((w & 0x1800000) == 0x1000000) sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG7;

    if (sp->rsp_task_locked && (get_event(&sp->mi->r4300->cp0.q, SP_INT))) return;
    if (!((w & 0x3) == 1) && !(w & 0x4) && !sp->rsp_task_locked)
        return;

    if (!(sp->regs[SP_STATUS_REG] & SP_STATUS_HALT))
        do_SP_Task(sp);
}

void init_rsp(struct rsp_core* sp,
              uint32_t* sp_mem,
              struct mi_controller* mi,
              struct rdp_core* dp,
              struct ri_controller* ri)
{
    sp->mem = sp_mem;
    sp->mi = mi;
    sp->dp = dp;
    sp->ri = ri;
}

extern int joey64_rsp_task_intr; /* below */

void poweron_rsp(struct rsp_core* sp)
{
    memset(sp->mem, 0, SP_MEM_SIZE);
    memset(sp->regs, 0, SP_REGS_COUNT*sizeof(uint32_t));
    memset(sp->regs2, 0, SP_REGS2_COUNT*sizeof(uint32_t));
    memset(sp->fifo, 0, SP_DMA_FIFO_SIZE*sizeof(struct sp_dma));

    sp->rsp_task_locked = 0;
    joey64_rsp_task_intr = 0;
    sp->mi->r4300->cp0.interrupt_unsafe_state &= ~INTR_UNSAFE_RSP;
    sp->regs[SP_STATUS_REG] = 1;
    sp->regs[SP_RD_LEN_REG] = 0xff8;
    sp->regs[SP_WR_LEN_REG] = 0xff8;
}


void read_rsp_mem(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr = rsp_mem_address(address);

    *value = sp->mem[addr];
}

void write_rsp_mem(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t addr = rsp_mem_address(address);

    masked_write(&sp->mem[addr], value, mask);
}


void read_rsp_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg(address);

    *value = sp->regs[reg];

    if (reg == SP_SEMAPHORE_REG)
    {
        sp->regs[SP_SEMAPHORE_REG] = 1;
    }
}

/* Resume delay of a task that keeps yielding (do_SP_Task): 0 = none yet. A CPU write to an SP register (an answer,
 * a DMA, a new task) starts it over. */
static uint32_t rsp_resume_wait;
/* Set by do_SP_Task when the task raised the SP interrupt (libdragon's syncpoints: SP_STATUS SET_INTR, no INTR_BREAK).
 * Not static: run-ahead and rollback keep it with their states (libretro.c ra_side / rb_side, audit 0.2.9 core M2). */
int joey64_rsp_task_intr;
#define rsp_task_intr joey64_rsp_task_intr
/* The bits of joey64_rsp_task_intr, all for the coming SP event. Kept in state files too (savestates.c). */
#define RSP_EV_INTR       1 /* raise the SP interrupt */
#define RSP_EV_SIG2_KNOWN 2 /* RSP_EV_SIG2_HELD is right; 0 after a state from before it was kept */
#define RSP_EV_SIG2_HELD  4 /* the task halted with SIG2 (TASKDONE) set, held back until the event */
/* Set by parallel-RSP (rsp/cp0.cpp) at each poll yield: 1 = the same DMA brought nothing new 256 times (waiting on
 * RDRAM), 0 = SP_STATUS read 16 times. */
int joey64_rsp_dma_yield;

void write_rsp_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg(address);

    rsp_resume_wait = 0;

    switch(reg)
    {
    case SP_STATUS_REG:
        update_sp_status(sp, value & mask);
    case SP_DMA_FULL_REG:
    case SP_DMA_BUSY_REG:
        return;
    }

    masked_write(&sp->regs[reg], value, mask);

    switch(reg)
    {
    case SP_RD_LEN_REG:
        fifo_push(sp, SP_DMA_WRITE);
        break;
    case SP_WR_LEN_REG:
        fifo_push(sp, SP_DMA_READ);
        break;
    case SP_SEMAPHORE_REG:
        sp->regs[SP_SEMAPHORE_REG] = 0;
        break;
    }
}


void read_rsp_regs2(void* opaque, uint32_t address, uint32_t* value)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg2(address);

    if (reg < SP_REGS2_COUNT)
        *value = sp->regs2[reg];

    if (reg == SP_PC_REG)
        *value &= 0xffc;
}

void write_rsp_regs2(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    uint32_t reg = rsp_reg2(address);

    if (reg == SP_PC_REG)
        mask &= 0xffc;

    if (reg < SP_REGS2_COUNT)
        masked_write(&sp->regs2[reg], value, mask);
}

/* Joey64 (Batch 13a step A, dev): instructions the LLE RSP ran in its last doRspCycles (parallel.cpp), 0 for HLE. */
uint32_t joey64_rsp_instr = 0;

/* N64_RSP_TIME=1: a task's SP interrupt comes after the time its instructions take on the RSP (62.5 MHz, one
 * instruction per cycle, so COUNT = instructions x 3/4) instead of the fixed 1000 (graphics) / 4000 (audio) COUNT,
 * scaled by N64_RSP_TIME_PCT (default 100); 0 counted (HLE, or a task that ran nothing) keeps the fixed time. */
static uint32_t rsp_task_time(uint32_t fixed)
{
    static int on = -1, pct = 100;
    if (on < 0)
    {
        const char* e = getenv("N64_RSP_TIME"); on = e && e[0] == '1';
        e = getenv("N64_RSP_TIME_PCT"); if (e && atoi(e) > 0) pct = atoi(e);
    }
    if (!on || joey64_rsp_instr == 0)
        return fixed;
    uint64_t t = (uint64_t)joey64_rsp_instr * 3 * (uint64_t)pct / 400;
    return t < 1 ? 1 : (t > 0x7fffffff ? 0x7fffffff : (uint32_t)t);
}

void do_SP_Task(struct rsp_core* sp)
{
    uint32_t save_pc = sp->regs2[SP_PC_REG] & ~0xfff;

    uint32_t sp_delay_time;

    /* Joey64 (audit 0.2.9 core M1): an SP interrupt raised before this run that the CPU hasn't cleared yet stays the
     * CPU's. It was cleared below to schedule the next resume, before the CPU's handler ran, so a libdragon syncpoint
     * reached the CPU only when the task halted. Left set during the run: hiding it changed how parallel-RSP ends a
     * task (Alien Sun's syncpoint wait timed out, RG477M spintr1). Dev: N64_RSP_KEEP_PENDING=0 clears it as before. */
    static int keep_pending = -1;
    if (keep_pending < 0) { const char* e = getenv("N64_RSP_KEEP_PENDING"); keep_pending = !(e && e[0] == '0'); }
    const uint32_t cpu_pending = keep_pending ? (sp->mi->regs[MI_INTR_REG] & MI_INTR_SP) : 0;

    /* The CPU started the task again before its SP event: it sees the SIG2 it left (libdragon's next syncpoint waits
     * until the CPU has cleared the one before). */
    if (rsp_task_intr & RSP_EV_SIG2_HELD)
    {
        sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG2;
        rsp_task_intr &= ~RSP_EV_SIG2_HELD;
    }

    if (sp->mem[0xfc0/4] == 1)
    {
        unprotect_framebuffers(&sp->dp->fb);

        //gfx.processDList();
        sp->regs2[SP_PC_REG] &= 0xfff;
#if defined(PROFILE)
        timed_section_start(TIMED_SECTION_GFX);
#endif
        rsp.doRspCycles(0xffffffff);
#if defined(PROFILE)
        timed_section_end(TIMED_SECTION_GFX);
#endif
        sp->regs2[SP_PC_REG] |= save_pc;
        new_frame();

        if (sp->mi->regs[MI_INTR_REG] & MI_INTR_DP)
        {
            sp->mi->regs[MI_INTR_REG] &= ~MI_INTR_DP;
            if (sp->dp->dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) {
                sp->dp->do_on_unfreeze |= DELAY_DP_INT;
            } else {
                rdp_full_sync_done(sp->dp);  /* 4000 cycles as upstream unless N64_RDP_ADAPT */
            }
        }
        sp_delay_time = rsp_task_time(1000);

        protect_framebuffers(&sp->dp->fb);
    }
    else if (sp->mem[0xfc0/4] == 2)
    {
        //audio.processAList();
        sp->regs2[SP_PC_REG] &= 0xfff;
#if defined(PROFILE)
        timed_section_start(TIMED_SECTION_AUDIO);
#endif
        rsp.doRspCycles(0xffffffff);
#if defined(PROFILE)
        timed_section_end(TIMED_SECTION_AUDIO);
#endif
        sp->regs2[SP_PC_REG] |= save_pc;

        sp_delay_time = rsp_task_time(4000);
    }
    else
    {
        sp->regs2[SP_PC_REG] &= 0xfff;
        rsp.doRspCycles(0xffffffff);
        sp->regs2[SP_PC_REG] |= save_pc;

        sp_delay_time = 0;
    }

    /* Joey64 (2026-11-29, queue 5y): an SP interrupt the task raised itself (SP_STATUS SET_INTR from the RSP) is kept
     * for rsp_interrupt_event; MI_INTR_SP is reused below to schedule that event. */
    /* What this run raised itself; the SP event is scheduled from a local flag, not from MI_INTR_SP. */
    int schedule = (sp->mi->regs[MI_INTR_REG] & MI_INTR_SP) != 0;
    if (schedule)
        rsp_task_intr |= RSP_EV_INTR;
    sp->mi->regs[MI_INTR_REG] &= ~MI_INTR_SP;
    sp->rsp_task_locked = 0;
    sp->mi->r4300->cp0.interrupt_unsafe_state &= ~INTR_UNSAFE_RSP;
    if ((sp->regs[SP_STATUS_REG] & (SP_STATUS_HALT | SP_STATUS_BROKE)) == 0)
    {
        sp->rsp_task_locked = 1;
        sp->mi->r4300->cp0.interrupt_unsafe_state |= INTR_UNSAFE_RSP;
        schedule = 1;
        /* Joey64 (2026-11-16): a task still running (it yielded waiting on the CPU) resumes from this event, so give the
         * CPU time to answer first: with 0 (a task that is neither graphics nor audio) it would resume at once, over and over.
         * The wait doubles at each resume in a row without a CPU write to the SP registers, up to 64000 count cycles (~1.4 ms):
         * a task that is never answered (Thornmarked) otherwise ran its poll every 1000 cycles and slowed the game to 4 fps.
         * 2026-11-17: only after a DMA-poll yield (Thornmarked waits on RDRAM). A yield from SP_STATUS reads is a loop that
         * moves on (16 reads per resume): Pokemon Stadium's graphics task after the GB Tower paid up to 64000 cycles per 16
         * passes, the menus read the controller one frame in 13 (~150 ms input lag); with 1000 they read it as before. */
        {
            static int resume = -1; /* dev (GB Tower test): N64_RSP_RESUME=<count cycles> */
            if (resume < 0) { const char* e = getenv("N64_RSP_RESUME"); resume = e && atoi(e) > 0 ? atoi(e) : 1000; }
            static int kind = -1; /* dev: N64_RSP_BACKOFF_KIND=0 backs off after every yield, as 018ba79 did */
            if (kind < 0) { const char* e = getenv("N64_RSP_BACKOFF_KIND"); kind = !(e && e[0] == '0'); }
            if (kind && !joey64_rsp_dma_yield) rsp_resume_wait = 0; /* a polling loop that moves on: no backoff */
            rsp_resume_wait = rsp_resume_wait == 0 ? (uint32_t)resume
                            : (rsp_resume_wait >= 32000 ? 64000 : rsp_resume_wait * 2);
            if (sp_delay_time < rsp_resume_wait)
                sp_delay_time = rsp_resume_wait;
        }
    }
    else
        rsp_resume_wait = 0;
    if (schedule)
    {
        cp0_update_count(sp->mi->r4300);
        add_interrupt_event(&sp->mi->r4300->cp0, SP_INT, sp_delay_time);
    }
    sp->mi->regs[MI_INTR_REG] |= cpu_pending;

    /* Joey64 (2026-11-29 night, n64-systemtest "RSP BREAK"): the status bits are cleared here for rsp_interrupt_event to
     * set again, but with no SP event scheduled (a task that halted on BREAK without INTR_BREAK set, so no MI_INTR_SP)
     * nothing ever did, and a CPU waiting for SP_STATUS HALT spun for good. Then keep the status the RSP left.
     * Dev: N64_RSP_HALT_KEEP=0 clears them as before. */
    {
        static int keep_halt = -1;
        if (keep_halt < 0) { const char* e = getenv("N64_RSP_HALT_KEEP"); keep_halt = !(e && e[0] == '0'); }
        /* Not while the task is still running (BattleTryst, Snatcher64 v1.1). HALT and BROKE are clear then, so this
         * cleared only TASKDONE, which is SIG2, and rsp_interrupt_event resumes a running task without setting it
         * again: a SIG2 the task set itself in that run was lost. libdragon's syncpoints are SIG2 + SET_INTR, so the
         * CPU's handler saw the interrupt but no syncpoint, and rspq_syncpoint_wait timed out.
         * Dev: N64_RSP_KEEP_SIG2=0 clears it as before. */
        static int keep_sig2 = -1;
        if (keep_sig2 < 0) { const char* e = getenv("N64_RSP_KEEP_SIG2"); keep_sig2 = !(e && e[0] == '0'); }
        /* The event gives back SIG2 only if the task left it set (Half-Life 64). It always set it, as the graphics and
         * audio tasks of licensed games end with it, so a libdragon queue that halted for lack of commands got one it
         * had not set: the CPU's handler counted a syncpoint that had not been reached, and a buffer the RSP still had
         * to read was used again. Dev: N64_RSP_REAL_SIG2=0 always sets it, as before. */
        static int real_sig2 = -1;
        if (real_sig2 < 0) { const char* e = getenv("N64_RSP_REAL_SIG2"); real_sig2 = !(e && e[0] == '0'); }
        if (real_sig2)
            rsp_task_intr |= RSP_EV_SIG2_KNOWN;
        if ((!keep_halt || schedule) && !(keep_sig2 && sp->rsp_task_locked))
        {
            if (real_sig2 && (sp->regs[SP_STATUS_REG] & SP_STATUS_SIG2))
                rsp_task_intr |= RSP_EV_SIG2_HELD;
            sp->regs[SP_STATUS_REG] &=
                ~(SP_STATUS_TASKDONE | SP_STATUS_BROKE | SP_STATUS_HALT);
        }
    }
}

void rsp_interrupt_event(void* opaque)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;

    /* The RSP plugin returned without the task halting or breaking (cxd4
     * does this when the microcode polls SP_STATUS waiting for the CPU).
     * Keep running the task instead of waiting for the CPU to write
     * SP_STATUS: Pokemon Stadium 2's GB Tower leaves its RSP task running
     * and never writes SP_STATUS again, so it hung on a black screen.
     * cxd4, the two Boss racing games and Gauntlet Legends (NGX, Japan NGD) wait
     * for the CPU instead: run on, Gauntlet's RDRAM differs from cxd4's.
     * N64_RSP_KEEPRUN=0 never, =1 on every RSP. */
    /* Joey64 (2026-11-29, queue 5y): deliver an SP interrupt the task raised itself. It was dropped unless INTR_BREAK
     * was set, so libdragon's rspq_syncpoint_wait never saw its syncpoint (Alien Sun: "wait loop timed out"). simple64
     * and ares raise it. Dev: N64_RSP_TASK_INTR=0 drops it as before. */
    {
        static int taskintr = -1;
        if (taskintr < 0) { const char* e = getenv("N64_RSP_TASK_INTR"); taskintr = !(e && e[0] == '0'); }
        if ((rsp_task_intr & RSP_EV_INTR) && taskintr)
            raise_rcp_interrupt(sp->mi, MI_INTR_SP);
        rsp_task_intr &= ~RSP_EV_INTR;
    }
    extern enum rsp_plugin_type current_rsp_type;
    static int keeprun = -1;
    if (keeprun < 0) { const char* e = getenv("N64_RSP_KEEPRUN"); keeprun = e ? (e[0] == '1') : 2; }
    /* ROM_HEADER is the original byte-order header. Read the current cartridge
     * on each yield so restarting the core cannot carry this rule to another game. */
    if (sp->rsp_task_locked && !(sp->regs[SP_STATUS_REG] & (SP_STATUS_HALT | SP_STATUS_BROKE)))
    {
        const unsigned char *code = (const unsigned char *)&ROM_HEADER + 0x3b;
        const int wait_for_cpu = current_rsp_type == RSP_PLUGIN_CXD4 ||
            (current_rsp_type == RSP_PLUGIN_PARALLEL &&
             (memcmp(code, "NWO", 3) == 0 || memcmp(code, "NR3", 3) == 0 ||
              memcmp(code, "NGX", 3) == 0 || memcmp(code, "NGD", 3) == 0));
        if (keeprun == 1 || (keeprun == 2 && !wait_for_cpu))
        {
            do_SP_Task(sp);
            return;
        }
    }

    if (!sp->rsp_task_locked)
    {
        sp->regs[SP_STATUS_REG] |= SP_STATUS_BROKE | SP_STATUS_HALT;
        if ((rsp_task_intr & (RSP_EV_SIG2_KNOWN | RSP_EV_SIG2_HELD)) != RSP_EV_SIG2_KNOWN)
            sp->regs[SP_STATUS_REG] |= SP_STATUS_SIG2;
        rsp_task_intr &= ~RSP_EV_SIG2_HELD;
    }

    if ((sp->regs[SP_STATUS_REG] & SP_STATUS_INTR_BREAK) != 0)
    {
        raise_rcp_interrupt(sp->mi, MI_INTR_SP);
    }
}

void rsp_end_of_dma_event(void* opaque)
{
    struct rsp_core* sp = (struct rsp_core*)opaque;
    fifo_pop(sp);
}
