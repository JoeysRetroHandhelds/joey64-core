/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - tlb.c                                                   *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2002 Hacktarux                                          *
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

#include "tlb.h"
#include <mupen64plus-next_common.h>

#include "api/m64p_types.h"
#include "api/callbacks.h"
#include "device/r4300/r4300_core.h"
#include "device/rdram/rdram.h"

#include <assert.h>
#include <string.h>
#include <stdlib.h>

uint32_t g_tlb_lut_gen;
static uint32_t tlb_gen_counter;

void tlb_new_gen(void)
{
    g_tlb_lut_gen = ++tlb_gen_counter;
}

void poweron_tlb(struct tlb* tlb)
{
    tlb_new_gen();
    /* clear TLB entries */
    memset(tlb->entries, 0, 32 * sizeof(tlb->entries[0]));
    memset(tlb->LUT_r, 0, 0x100000 * sizeof(tlb->LUT_r[0]));
    memset(tlb->LUT_w, 0, 0x100000 * sizeof(tlb->LUT_w[0]));
}

void tlb_unmap(struct tlb* tlb, size_t entry)
{
    uint64_t i;
    const struct tlb_entry* e;

    assert(entry < 32);
    e = &tlb->entries[entry];
    tlb_new_gen();

    if (e->v_even)
    {
        for (i=e->start_even; i<e->end_even; i += 0x1000)
            tlb->LUT_r[i>>12] = 0;
        if (e->d_even)
            for (i=e->start_even; i<e->end_even; i += 0x1000)
                tlb->LUT_w[i>>12] = 0;
    }

    if (e->v_odd)
    {
        for (i=e->start_odd; i<e->end_odd; i += 0x1000)
            tlb->LUT_r[i>>12] = 0;
        if (e->d_odd)
            for (i=e->start_odd; i<e->end_odd; i += 0x1000)
                tlb->LUT_w[i>>12] = 0;
    }
}

void tlb_map(struct tlb* tlb, size_t entry)
{
    uint64_t i;
    const struct tlb_entry* e;
    uint64_t span;

    assert(entry < 32);
    e = &tlb->entries[entry];
    tlb_new_gen();

    /* Joey64 (dev, 2026-12-01, SM64 hacks that go black): N64_TLB_LOG=<n> logs the first n TLB entries written. */
    {
        static int tlb_log_left = -1;
        if (tlb_log_left < 0) { const char *ev = getenv("N64_TLB_LOG"); tlb_log_left = ev ? atoi(ev) : 0; }
        if (tlb_log_left > 0) {
            tlb_log_left--;
            DebugMessage(M64MSG_INFO, "TLB %u: even %08x-%08x -> %08x v%d d%d | odd %08x-%08x -> %08x v%d d%d | mask %x",
                         (unsigned)entry, e->start_even, e->end_even, e->phys_even, e->v_even, e->d_even,
                         e->start_odd, e->end_odd, e->phys_odd, e->v_odd, e->d_odd, e->mask);
        }
    }

    if (e->v_even)
    {
        span = (uint64_t)e->end_even - e->start_even + 1;
        if (e->start_even < e->end_even &&
            !(e->start_even >= 0x80000000 && e->end_even < 0xC0000000) &&
            e->phys_even < 0x20000000 &&
            span <= UINT32_C(0x20000000) - e->phys_even)
        {
            for (i=e->start_even;i<e->end_even;i+=0x1000)
                tlb->LUT_r[i>>12] = UINT32_C(0x80000000) |
                    (uint32_t)(e->phys_even + (i - e->start_even) + 0xFFF);
            if (e->d_even)
                for (i=e->start_even;i<e->end_even;i+=0x1000)
                    tlb->LUT_w[i>>12] = UINT32_C(0x80000000) |
                        (uint32_t)(e->phys_even + (i - e->start_even) + 0xFFF);
        }
    }

    if (e->v_odd)
    {
        span = (uint64_t)e->end_odd - e->start_odd + 1;
        if (e->start_odd < e->end_odd &&
            !(e->start_odd >= 0x80000000 && e->end_odd < 0xC0000000) &&
            e->phys_odd < 0x20000000 &&
            span <= UINT32_C(0x20000000) - e->phys_odd)
        {
            for (i=e->start_odd;i<e->end_odd;i+=0x1000)
                tlb->LUT_r[i>>12] = UINT32_C(0x80000000) |
                    (uint32_t)(e->phys_odd + (i - e->start_odd) + 0xFFF);
            if (e->d_odd)
                for (i=e->start_odd;i<e->end_odd;i+=0x1000)
                    tlb->LUT_w[i>>12] = UINT32_C(0x80000000) |
                        (uint32_t)(e->phys_odd + (i - e->start_odd) + 0xFFF);
        }
    }
}

uint32_t virtual_to_physical_address(struct r4300_core* r4300, uint32_t address, int w)
{
    const struct tlb* tlb = &r4300->cp0.tlb;
    unsigned int addr = address >> 12;

#ifdef NEW_DYNAREC
    if (r4300->emumode == EMUMODE_DYNAREC)
    {
        intptr_t map = r4300->new_dynarec_hot_state.memory_map[addr];
        if ((tlb->LUT_w[addr]) && (w == 1))
        {
            assert(map == (((uintptr_t)r4300->rdram->dram + (uintptr_t)((tlb->LUT_w[addr] & 0xFFFFF000) - 0x80000000) - (address & 0xFFFFF000)) >> 2));
        }
        else if ((tlb->LUT_r[addr]) && (w == 0))
        {
            assert((map&~WRITE_PROTECT) == (((uintptr_t)r4300->rdram->dram + (uintptr_t)((tlb->LUT_r[addr] & 0xFFFFF000) - 0x80000000) - (address & 0xFFFFF000)) >> 2));
            if (map & WRITE_PROTECT)
            {
                assert(tlb->LUT_w[addr] == 0);
            }
        }
        else {
            assert(map < 0);
        }
    }
#endif

    if (w == 1)
    {
        if (tlb->LUT_w[addr])
            return (tlb->LUT_w[addr] & UINT32_C(0xFFFFF000)) | (address & UINT32_C(0xFFF));
    }
    else
    {
        if (tlb->LUT_r[addr])
            return (tlb->LUT_r[addr] & UINT32_C(0xFFFFF000)) | (address & UINT32_C(0xFFF));
    }
    //printf("tlb exception !!! @ %x, %x, add:%x\n", address, w, r4300->pc->addr);
    //getchar();

    /* Joey64 (2026-12-01): 64-bit XKPHYS addresses. libdragon (preview branch since 901b8388, 2025-10-06) turns on
     * kernel 64-bit addressing (Status.KX) at boot and reads and writes the cartridge through the uncached 64-bit
     * window: io_read/io_write and its misaligned DMA path do "lw (0x9000000000000000 | pi_address)". The core keeps
     * 32-bit addresses only, so that arrived here as a KUSEG TLB miss at 0x1xxxxxxx, libdragon's exception handler
     * called abort() and the game stayed black with every CPU core (junkrunner64 v2.1). An XKPHYS address carries the
     * physical address in its low bits, and libultra games never set KX, so with KX on, a KUSEG miss inside the
     * physical range the core maps is taken as that physical address. (A real KUSEG access with no TLB entry, a
     * null pointer in a libdragon game, now reads memory instead of stopping on libdragon's error screen.) */
    if ((r4300_cp0_regs(&r4300->cp0)[CP0_STATUS_REG] & CP0_STATUS_KX) && address < UINT32_C(0x20000000))
    {
        static int xkphys_logged;
        if (!xkphys_logged) {
            xkphys_logged = 1;
            DebugMessage(M64MSG_INFO, "64-bit addressing: taking %08x (no TLB entry, Status.KX on) as a physical address", address);
        }
        return UINT32_C(0x80000000) | address;
    }

#ifdef NEW_DYNAREC
    if(IgnoreTLBExceptions == 0) {
        /* False, Default Behaviour */
        TLB_refill_exception(r4300, address, w);
    } else if(IgnoreTLBExceptions == 1) {
        /* OnlyNotEnabled */
        if(r4300->emumode == EMUMODE_DYNAREC)
        {
            if(using_tlb)
            {
                TLB_refill_exception(r4300, address, w);
            }
        } else {
            TLB_refill_exception(r4300, address, w);
        }
    } else if(IgnoreTLBExceptions == 2)
    {
        /* AlwaysIgnoreTLB */
        /* Use-case GdbStub... */
    }
#else
    if(IgnoreTLBExceptions == 2)
    {
        /* AlwaysIgnoreTLB */
        /* Use-case for Interpreter-only GdbStub... */
    } else {
        TLB_refill_exception(r4300, address, w);
    }
#endif // NEW_DYNAREC

    //return 0x80000000;
    return 0x00000000;
}
