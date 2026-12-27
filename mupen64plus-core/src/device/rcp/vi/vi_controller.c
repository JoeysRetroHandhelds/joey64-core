/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - vi_controller.c                                         *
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

#include "device/device.h"
#include "vi_controller.h"

#include <stdlib.h>
#include <string.h>

#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "device/memory/memory.h"
#include "device/r4300/r4300_core.h"
#include "device/rcp/mi/mi_controller.h"
#include "main/main.h"
#include "plugin/plugin.h"
#if defined(NEW_DYNAREC) && NEW_DYNAREC == 4 /* NEW_DYNAREC_ARM64, defined in this header */
#include "device/r4300/new_dynarec/new_dynarec.h"
#endif
#include <mupen64plus-next_common.h>

unsigned int vi_clock_from_tv_standard(m64p_system_type tv_standard)
{
    switch(tv_standard)
    {
    case SYSTEM_PAL:
        return 49656530;
    case SYSTEM_MPAL:
        return 48628316;
    case SYSTEM_NTSC:
    default:
        return 48681812;
    }
}

unsigned int vi_expected_refresh_rate_from_tv_standard(m64p_system_type tv_standard)
{
    switch (tv_standard)
    {
    case SYSTEM_PAL:
        return 50;
    case SYSTEM_NTSC:
    case SYSTEM_MPAL:
    default:
        return 60;
    }
}

/* Joey64 (2026-11-13): the VI's field event runs whenever the VI has its timing (V_SYNC set), also with V_INTR at or
 * past V_SYNC: the console's VI keeps scanning then, only its interrupt never comes (vi_vertical_interrupt_event
 * raises it only below V_SYNC). It used to run only with the interrupt on, so a game that turns VI interrupts off
 * (libdragon sets V_INTR to 0x3ff: Tic Tac Toe 64) had no VI_CURRENT (read 0 for ever; libdragon waits for line 2)
 * and no frame end, and never drew. */
void set_vi_vertical_interrupt(struct vi_controller* vi)
{
    if (!get_event(&vi->mi->r4300->cp0.q, VI_INT) && vi->regs[VI_V_SYNC_REG] != 0 && vi->delay != 0)
    {
        cp0_update_count(vi->mi->r4300);
        add_interrupt_event(&vi->mi->r4300->cp0, VI_INT, vi->delay);
    }
}

void init_vi(struct vi_controller* vi, unsigned int clock, unsigned int expected_refresh_rate,
             struct mi_controller* mi, struct rdp_core* dp)
{
    vi->clock = clock;
    vi->expected_refresh_rate = expected_refresh_rate;
    vi->mi = mi;
    vi->dp = dp;
}

/* Joey64: a save state carries the VI timing (count_per_scanline, delay) of the play that made it, so a state made
 * at another VI refresh (Settings > Emulation > VI refresh, mupen64plus-virefresh) kept that one: PAL Perfect Dark
 * set to 1500 and played on from Continue ran at the state's old rate. Put back this play's value, worked out as
 * a VI_V_SYNC write does. A state made in this same play gets the value it already has, so nothing changes. */
void vi_refresh_after_state(struct vi_controller* vi)
{
    unsigned int cps;
    if (CountPerScanlineOverride)
        cps = CountPerScanlineOverride;
    else if (vi->regs[VI_V_SYNC_REG] != 0 && vi->expected_refresh_rate != 0)
        cps = (vi->clock / vi->expected_refresh_rate) / (vi->regs[VI_V_SYNC_REG] + 1);
    else
        return;
    if (cps == vi->count_per_scanline)
        return;
    vi->count_per_scanline = cps;
    if (vi->regs[VI_V_SYNC_REG] != 0)
        vi->delay = (vi->regs[VI_V_SYNC_REG] + 1) * cps;
}

void poweron_vi(struct vi_controller* vi)
{
    memset(vi->regs, 0, VI_REGS_COUNT*sizeof(uint32_t));
    vi->field = 0;
    if(!CountPerScanlineOverride) {
        vi->delay = 0;
        vi->count_per_scanline = 0;
    } else {
        vi->delay = 5000;
        vi->count_per_scanline = CountPerScanlineOverride;
    }
}

void read_vi_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    uint32_t reg = vi_reg(address);
    const uint32_t* cp0_regs = r4300_cp0_regs(&vi->mi->r4300->cp0);

    if (reg == VI_CURRENT_REG)
    {
        uint32_t* next_vi = get_event(&vi->mi->r4300->cp0.q, VI_INT);
        if (next_vi == NULL && vi->regs[VI_V_SYNC_REG] == 0 && vi->clock != 0 && vi->expected_refresh_rate != 0) {
            /* Joey64 (2026-11-13): before the game sets V_SYNC the core has no VI timing and VI_CURRENT read 0 for
             * ever, but the console's VI counts lines from power-on. A game that waits for a line before setting the
             * VI up (libdragon's display_init: Tic Tac Toe 64) waited for good. Count NTSC's 525 half-lines at the
             * refresh rate from CP0 count until the game sets V_SYNC. */
            cp0_update_count(vi->mi->r4300);
            uint32_t per_line = (vi->clock / vi->expected_refresh_rate) / 525;
            if (per_line != 0)
                vi->regs[VI_CURRENT_REG] = (cp0_regs[CP0_COUNT_REG] / per_line) % 525;
        }
        else if (next_vi != NULL) {
            cp0_update_count(vi->mi->r4300);
            vi->regs[VI_CURRENT_REG] = (vi->delay - (*next_vi - cp0_regs[CP0_COUNT_REG])) / vi->count_per_scanline;

            /* wrap around VI_CURRENT_REG if needed */
            if (vi->regs[VI_CURRENT_REG] >= vi->regs[VI_V_SYNC_REG])
                vi->regs[VI_CURRENT_REG] -= vi->regs[VI_V_SYNC_REG];
        }

        /* update current field */
        vi->regs[VI_CURRENT_REG] = (vi->regs[VI_CURRENT_REG] & (~1)) | vi->field;
    }

    if (reg < VI_REGS_COUNT)
    {
        *value = vi->regs[reg];
    }
}

void write_vi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    uint32_t reg = vi_reg(address);

    /* Joey64 (dev, 2026-12-01, SM64 hacks that go black): N64_VI_LOG=<n> logs the first n VI register writes
     * other than VI_CURRENT, with the guest's ra. */
    {
        static int vi_log_left = -1;
        if (vi_log_left < 0) { const char *e = getenv("N64_VI_LOG"); vi_log_left = e ? atoi(e) : 0; }
        if (vi_log_left > 0 && reg != VI_CURRENT_REG) {
            vi_log_left--;
            DebugMessage(M64MSG_INFO, "VI write: reg %u = %08x (mask %08x, was %08x) ra %08x",
                         reg, value, mask, vi->regs[reg], (uint32_t)r4300_regs(&g_dev.r4300)[31]);
        }
    }

    switch(reg)
    {
    case VI_STATUS_REG:
        if ((vi->regs[VI_STATUS_REG] & mask) != (value & mask))
        {
            masked_write(&vi->regs[VI_STATUS_REG], value, mask);
            gfx.viStatusChanged();
        }
        return;

    case VI_WIDTH_REG:
        if ((vi->regs[VI_WIDTH_REG] & mask) != (value & mask))
        {
            masked_write(&vi->regs[VI_WIDTH_REG], value, mask);
            gfx.viWidthChanged();
        }
        return;

    case VI_CURRENT_REG:
        clear_rcp_interrupt(vi->mi, MI_INTR_VI);
        return;

    case VI_V_SYNC_REG:
        if ((vi->regs[VI_V_SYNC_REG] & mask) != (value & mask))
        {
            masked_write(&vi->regs[VI_V_SYNC_REG], value, mask);
            if(!CountPerScanlineOverride) {
                vi->count_per_scanline = (vi->clock / vi->expected_refresh_rate) / (vi->regs[VI_V_SYNC_REG] + 1);
            } else {
                vi->count_per_scanline = CountPerScanlineOverride;
            }
            vi->delay = (vi->regs[VI_V_SYNC_REG] + 1) * vi->count_per_scanline;
            set_vi_vertical_interrupt(vi);
        }
        return;

    case VI_V_INTR_REG:
        masked_write(&vi->regs[VI_V_INTR_REG], value, mask);
        set_vi_vertical_interrupt(vi);
        return;
    }

    if (reg < VI_REGS_COUNT)
    {
        masked_write(&vi->regs[reg], value, mask);
    }
}

int vi_dp_held;     /* this update comes while the DP is frozen with a finished list (vi_scanout, read by parallel-RDP) */

/* Show the frame and end the libretro frame. */
static void vi_scanout(struct vi_controller* vi)
{
    /* the game's own frame rate: new VI origins per 300 scanouts (~5 s at 60 Hz) */
    static uint32_t last_origin, scanouts, new_frames;
    uint32_t origin = vi->regs[VI_ORIGIN_REG];
    if (origin != last_origin) { new_frames++; last_origin = origin; }
    if (++scanouts == 300) {
        DebugMessage(M64MSG_INFO, "VI: %u new frames in 300 scanouts", new_frames);
        scanouts = new_frames = 0;
    }

    /* A game that keeps the DP frozen between pictures (Banjo-Kazooie, DK64) puts this scanout off until it unfreezes it, in
     * the next retro_run: that one then has two updates and shows only the second, this one none. N64_INTERP_NOHOLD=1 has a
     * picture to show at every VI, so there the update comes now, with vi_dp_held set: the game's list for a later picture
     * already ran (a real RDP would wait), maybe into the buffer on screen, so that buffer must not be read again. */
    static int frozen = -1;
    if (frozen < 0) {
        const char *n = getenv("N64_INTERP_NOHOLD");
        frozen = n && n[0] == '1';
    }
    static uint32_t held, held_vis;
    held += (vi->dp->do_on_unfreeze & DELAY_DP_INT) != 0;
    if (++held_vis == 600) {
        if (held)
            DebugMessage(M64MSG_INFO, "VI: DP frozen at %u of 600 scanouts (%s)", held, frozen ? "shown as held" : "put off");
        held = held_vis = 0;
    }
    vi_dp_held = frozen && (vi->dp->do_on_unfreeze & DELAY_DP_INT);
    if (!frozen && (vi->dp->do_on_unfreeze & DELAY_DP_INT))
        vi->dp->do_on_unfreeze |= DELAY_UPDATESCREEN;
    else
        gfx.updateScreen();

    /* allow main module to do things on VI event */
    new_vi();
}

/* The VI reads its origin when the active picture starts (VI_V_START), not at the vertical interrupt: games
 * point the VI at the frame they just finished from their VI interrupt handler, so scanning out at the
 * interrupt showed the previous frame (one frame of extra latency, as ares found). Env N64_SCANOUT_AT_VI=1
 * restores scanout at the interrupt. */
void vi_scanout_event(void* opaque)
{
    vi_scanout((struct vi_controller*)opaque);
}

static unsigned int vi_scanout_delay(const struct vi_controller* vi)
{
    uint32_t vstart = (vi->regs[VI_V_START_REG] >> 16) & 0x3ff;
    uint32_t vintr = vi->regs[VI_V_INTR_REG] & 0x3ff;
    /* half-lines; keep it well inside the field */
    uint32_t lines = (vstart > vintr) ? vstart - vintr : 0;
    if (lines > 64) lines = 64;
    return lines * vi->count_per_scanline;
}

void vi_vertical_interrupt_event(void* opaque)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    static int scanout_at_vi = -1;
    if (scanout_at_vi < 0)
        scanout_at_vi = getenv("N64_SCANOUT_AT_VI") != NULL;

    if (scanout_at_vi)
        vi_scanout(vi);
    else {
        /* a scanout still pending from the last field (shouldn't happen) goes first */
        if (get_event(&vi->mi->r4300->cp0.q, VI_SCANOUT_EVT)) {
            remove_event(&vi->mi->r4300->cp0.q, VI_SCANOUT_EVT);
            vi_scanout(vi);
        }
        cp0_update_count(vi->mi->r4300);
        add_interrupt_event(&vi->mi->r4300->cp0, VI_SCANOUT_EVT, vi_scanout_delay(vi));
    }

    ai_early_vi(&g_dev.ai);

    /* toggle vi field if in interlaced mode */
    vi->field ^= (vi->regs[VI_STATUS_REG] >> 6) & 0x1;

#ifdef JOEY64_INTERP_TRACE
    {   /* (developer only, the interpolation study P0) */
        extern int itr_on;
        void itr_vi(uint32_t origin, uint32_t width, uint32_t status, uint32_t v_current);
        if (itr_on)
            itr_vi(vi->regs[VI_ORIGIN_REG], vi->regs[VI_WIDTH_REG], vi->regs[VI_STATUS_REG], vi->regs[VI_CURRENT_REG]);
    }
#endif

    /* Joey64 (dev, 2026-12-01, SM64 hacks that go black): N64_PC_SAMPLE=<n> logs where the CPU is (pc, ra, sp, a0,
     * status, cause) at every n-th VI interrupt, to find where a game waits. */
    {
        static int pcs_every = -1, pcs_count;
        if (pcs_every < 0) { const char *e = getenv("N64_PC_SAMPLE"); pcs_every = e ? atoi(e) : 0; }
        if (pcs_every > 0 && ++pcs_count % pcs_every == 0) {
            struct r4300_core *r = vi->mi->r4300;
            int64_t *gr = r4300_regs(r);
            uint32_t *c0 = r4300_cp0_regs(&r->cp0);
            DebugMessage(M64MSG_INFO, "pc sample %d: pc %08x ra %08x sp %08x a0 %08x v0 %08x | status %08x cause %08x epc %08x",
                         pcs_count, *r4300_pc(r), (uint32_t)gr[31], (uint32_t)gr[29], (uint32_t)gr[4], (uint32_t)gr[2],
                         c0[CP0_STATUS_REG], c0[CP0_CAUSE_REG], c0[CP0_EPC_REG]);
        }
    }

#if defined(NEW_DYNAREC) && NEW_DYNAREC == NEW_DYNAREC_ARM64
    /* Joey64: the recompiler's block list (N64_DRC_LIST), once a frame */
    if (vi->mi->r4300->emumode == EMUMODE_DYNAREC) new_dynarec_blocklist_tick();
#endif

    /* schedule next vertical interrupt */
    if(CountPerScanlineOverride) {
        if (vi->regs[VI_V_SYNC_REG] == 0)
            vi->delay = 500000;
        else
            vi->delay = (vi->regs[VI_V_SYNC_REG] + 1) * vi->count_per_scanline;
    }

    /* Remove this VI event by its type, not as the queue head: the scanout event added above sorts in front of it when
     * its delay is 0 (V_START <= V_INTR, as the 64DD IPL leaves the VI), and removing the head then dropped the scanout,
     * kept this VI and added a second one, for good: the game took one VI interrupt in four ("two events of type 0x1";
     * 64DD games at a quarter speed with a quarter of their audio). add_interrupt_event_count resets the next-interrupt
     * count from the head. */
    uint32_t next_vi = *get_event(&vi->mi->r4300->cp0.q, VI_INT) + vi->delay;
    remove_event(&vi->mi->r4300->cp0.q, VI_INT);
    add_interrupt_event_count(&vi->mi->r4300->cp0, VI_INT, next_vi);

    /* trigger interrupt (none while V_INTR is at or past V_SYNC: the line is never reached; set_vi_vertical_interrupt) */
    if (vi->regs[VI_V_INTR_REG] < vi->regs[VI_V_SYNC_REG])
        raise_rcp_interrupt(vi->mi, MI_INTR_VI);
}

