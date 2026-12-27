/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - ai_controller.c                                         *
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

#include "ai_controller.h"

#include <stdlib.h>
#include <string.h>

#include "backends/api/audio_out_backend.h"
#include "api/callbacks.h"
#include "device/memory/memory.h"
#include "device/r4300/r4300_core.h"
#include "device/rcp/mi/mi_controller.h"
#include "device/rcp/ri/ri_controller.h"
#include "device/rcp/vi/vi_controller.h"
#include "device/rdram/rdram.h"


#define AI_STATUS_BUSY UINT32_C(0x40000000)
#define AI_STATUS_FULL UINT32_C(0x80000000)

/* Joey64: hand a span of the current DMA to the audio output only where it lies inside RDRAM. AI_DRAM_ADDR and AI_LEN
 * are the game's values and nothing kept them in range: a DMA at or past RDRAM's top (3D Model RGB Test Program's)
 * made the audio backend's in-place byte swap write past the allocation (SIGSEGV a second in). Clamp to the part that
 * exists, as parallel-n64 does (its d790c66, "keep MMIO register and DMA accesses inside their memory"). */
static void ai_push_span(struct ai_controller* ai, unsigned int diff, unsigned int length)
{
    size_t dram_size = ai->ri->rdram->dram_size;
    uint32_t start = ai->fifo[0].address;

    if (start >= dram_size || diff > dram_size - start)
        return;
    if (length > dram_size - start - diff)
        length = (unsigned int)(dram_size - start - diff);
    if (length < 4)
        return;

    ai->iaout->push_samples(ai->aout, (unsigned char*)ai->ri->rdram->dram + start + diff, length);
}

/* Joey64: a buffer goes to the audio output when it starts playing, not when it has played (N64_AUDIO_EARLY=1: the
 * whole buffer, 2: up to one VI ahead of what has played, 3: ahead by as much as every buffer can keep up). The samples
 * are the same, only sooner.
 *
 * Way 3: the frontend gets a frame's sound in one go, right after a VI. How far ahead of the played part a frame can be
 * is what the playing buffer has left at that VI, since the next one hasn't started. The least of it over the last
 * buffers is kept as the lead, so the sound comes as evenly as it plays: with more the frames would get uneven parts and
 * the frontend's queue would run closer to empty.
 *
 * Nothing the game can see changes: registers, events, last_read, the state file and RDRAM stay as they are. That
 * includes the output's swap of each word's two samples inside RDRAM, which still happens when the sample has played;
 * what goes out early is a copy. At that moment the copy is compared with RDRAM. A game that keeps writing into the
 * buffer that plays (three hits close together, or one in every 100 buffers or so for a while: EARLY_LATE) gets the usual
 * timing; the copies go on being taken and compared, and after a clean stretch, twice as long each time, it goes early
 * again.
 *
 * What has been heard is one place in the sound the game has made, counted in bytes. Frames the frontend mutes copy and
 * send nothing and don't move it, and run-ahead's and rollback's loads take the game back but not that place. So the next
 * heard frame goes on after what was heard, or from what plays if that is further: nothing twice, nothing left out.
 *
 * All of it is kept outside struct ai_controller: the recompiler's assembly uses offsets into the device. */
#define AI_EARLY_MAX 0x8000 /* bytes, 170 ms at 48 kHz; a longer buffer goes the usual way */
#define EARLY_HIT 128 /* a hit adds this, a clean buffer takes 1 off */
#define EARLY_LATE 320
static struct ai_early {
    uint64_t base;            /* bytes the game had played before fifo[0] */
    uint64_t heard;           /* the listener's place in all of them */
    uint32_t length;          /* of fifo[0] */
    uint32_t from, copied;    /* copy holds this buffer's bytes [from, copied) */
    uint32_t late;            /* the usual timing for now */
    uint32_t score, hit;      /* written while it played: of late (EARLY_HIT); this buffer */
    uint32_t backs;           /* times it went back to the usual timing */
    uint64_t clean;           /* CPU counts since the last hit */
    uint32_t lead, least, seen; /* way 3: CPU counts ahead; the least left over in this block of buffers so far */
    uint32_t buffers, hits;
    unsigned char copy[AI_EARLY_MAX];
} early;
static uint64_t early_heard_before; /* the listener's place before the last state load */
/* fifo[0] at the last save that keeps nothing beside it; job: such a save or load is on */
static struct { int job; uint32_t address, length, last_read, heard; } early_saved;
static int early_mode = -1, early_log, early_stopped;
int libretro_audio_muted(void); /* libretro.c */

static int ai_early_mode(void)
{
    if (early_mode < 0) {
        const char* e = getenv("N64_AUDIO_EARLY");
        early_mode = e ? atoi(e) : 3; /* on by default; N64_AUDIO_EARLY=0 turns it off */
        if (early_mode < 0 || early_mode > 3) early_mode = 0;
        e = getenv("N64_AUDIO_EARLY_LOG");
        early_log = e && e[0] == '1';
        if (early_mode) DebugMessage(M64MSG_INFO, "sound early: way %d", early_mode);
    }
    return early_mode;
}

/* the playing buffer's first byte nobody has heard, given what has played */
static uint32_t ai_early_from(const struct ai_controller* ai, uint32_t played)
{
    uint64_t end = early.base + ai->fifo[0].length;
    /* a rollback nobody made up for: not silent until then */
    if (early.heard > end + AI_EARLY_MAX && !libretro_audio_muted()) early.heard = early.base + played;
    if (early.heard <= early.base + played) return played;
    return early.heard < end ? (uint32_t)(early.heard - early.base) : ai->fifo[0].length;
}

static uint32_t ai_early_last_read(const struct ai_controller* ai)
{
    return ai->fifo[0].length > ai->last_read ? ai->fifo[0].length - ai->last_read : 0;
}

/* the playing buffer up to byte `to`: copied, and sent unless the usual timing is on */
static void ai_early_take(struct ai_controller* ai, uint32_t to)
{
    static uint32_t out[AI_EARLY_MAX / 4]; /* the output swaps in place */
    size_t dram_size = ai->ri->rdram->dram_size;
    uint32_t start = ai->fifo[0].address, length = ai->fifo[0].length, at;

    if (length > AI_EARLY_MAX || start >= dram_size || libretro_audio_muted()) return;
    if (length > dram_size - start) length = (uint32_t)(dram_size - start);
    if (to > length) to = length;
    if (to > early.copied) {
        memcpy(early.copy + early.copied, (unsigned char*)ai->ri->rdram->dram + start + early.copied, to - early.copied);
        early.copied = to;
    }
    if (early.late || early_stopped) return;
    at = ai_early_from(ai, ai_early_last_read(ai));
    if (at < early.from || early.copied < at + 4) return;
    memcpy(out, early.copy + at, early.copied - at);
    early.heard = early.base + early.copied;
    ai->iaout->push_samples(ai->aout, out, early.copied - at);
}

/* CPU counts of the playing buffer in bytes, at most all of it */
static uint32_t ai_early_bytes(const struct ai_controller* ai, uint64_t counts)
{
    if (counts >= ai->fifo[0].duration) return ai->fifo[0].length;
    return ((uint32_t)(counts * ai->fifo[0].length / ai->fifo[0].duration) + 7) & ~UINT32_C(7);
}

/* the playing buffer has just started */
static void ai_early_start(struct ai_controller* ai)
{
    if (ai_early_mode() == 0) return;
    early.base += early.length;
    early.length = ai->fifo[0].length;
    early.from = early.copied = 0;
    if (!early.hit && early.score) early.score--;
    early.hit = 0;
    if (++early.buffers % 2048 == 0 && early_log)
        DebugMessage(M64MSG_INFO, "sound early: %u buffers, %u written while playing, %u times back to the usual timing", early.buffers, early.hits, early.backs);
    /* 30 s without a hit, then 60, 120, ... */
    if (early.late && early.clean > (uint64_t)ai->vi->delay * ai->vi->expected_refresh_rate * 30 << (early.backs < 6 ? early.backs - 1 : 5)) {
        early.late = 0; early.score = 0;
        DebugMessage(M64MSG_INFO, "sound early: buffer %u: early again", early.buffers);
    }
    early.clean += ai->fifo[0].duration;
    ai_early_take(ai, early_mode == 1 ? ai->fifo[0].length : ai_early_bytes(ai, early_mode == 2 ? ai->vi->delay : early.lead));
}

/* the copy against what played */
static void ai_early_check(struct ai_controller* ai, const uint32_t* w, uint32_t diff, uint32_t end)
{
    uint32_t a = diff > early.from ? diff : early.from, b = end < early.copied ? end : early.copied;
    if (a >= b || memcmp(early.copy + a, (const char*)w + a, b - a) == 0) return;
    if (early_log) DebugMessage(M64MSG_INFO, "sound early: hit in buffer %u, bytes %u to %u of %u", early.buffers, a, b, ai->fifo[0].length);
    early.clean = 0;
    if (early.hit) return;
    early.hit = 1; early.hits++;
    early.score += EARLY_HIT;
    if (!early.late && early.score >= EARLY_LATE) {
        early.late = 1; early.backs++;
        DebugMessage(M64MSG_INFO, "sound early: buffer %u: the game writes into what plays, usual timing", early.buffers);
    }
}

/* [diff, diff + length) of the playing buffer has played */
static void ai_played(struct ai_controller* ai, uint32_t diff, uint32_t length)
{
    uint32_t end = diff + length, start = ai->fifo[0].address, at, i;
    size_t dram_size = ai->ri->rdram->dram_size;

    if (early_mode <= 0) {
        ai_push_span(ai, diff, length);
        return;
    }
    at = ai_early_from(ai, diff);
    if (at > end) at = end;
    if (start < dram_size) {
        uint32_t* w = (uint32_t*)((unsigned char*)ai->ri->rdram->dram + start);
        uint32_t heard = at < dram_size - start ? at : (uint32_t)(dram_size - start);
        ai_early_check(ai, w, diff, end);
        for (i = diff / 4; i < heard / 4; i++) w[i] = (w[i] >> 16) | (w[i] << 16); /* as the output does with the rest */
    }
    if (end > at) ai_push_span(ai, at, end - at);
    if (early.heard < early.base + end && !libretro_audio_muted()) early.heard = early.base + end;
}

void ai_early_vi(struct ai_controller* ai)
{
    unsigned int* next;
    uint32_t left;

    if (early_mode < 2 || !(ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY) || ai->fifo[0].duration == 0)
        return;
    next = get_event(&ai->mi->r4300->cp0.q, AI_INT);
    if (next == NULL) return;
    left = *next - r4300_cp0_regs(&ai->mi->r4300->cp0)[CP0_COUNT_REG];
    if ((int32_t)left < 0) left = 0;
    if (left > ai->fifo[0].duration) left = ai->fifo[0].duration;
    if (early_mode == 3 && left < ai->vi->delay) { /* the last VI this buffer plays at */
        if (early.seen == 0 || left < early.least) early.least = left;
        if (left < early.lead) early.lead = left;
        if (++early.seen == 64) { early.lead = early.least; early.seen = 0; }
    }
    ai_early_take(ai, ai_early_bytes(ai, (uint64_t)(ai->fifo[0].duration - left) + (early_mode == 2 ? ai->vi->delay : early.lead)));
}

/* any state save, for ai_early_job */
void ai_early_saved(const struct ai_controller* ai)
{
    if (!early_saved.job) return;
    early_saved.job = 0;
    early_saved.address = ai->fifo[0].address;
    early_saved.length = ai->fifo[0].length;
    early_saved.last_read = ai->last_read;
    early_saved.heard = ai_early_from(ai, ai_early_last_read(ai));
}

/* Any state load. What it had sent isn't known, or it is another moment altogether: what had played counts as heard. The
 * rest of the buffer goes on from there, and nothing is lost or sent twice after the load. */
void ai_early_loaded(struct ai_controller* ai)
{
    uint32_t played = ai_early_last_read(ai);
    if (early_mode <= 0) return;
    early.length = ai->fifo[0].length;
    early.from = early.copied = played < AI_EARLY_MAX ? played : AI_EARLY_MAX;
    early.hit = 0;
    early_heard_before = early.heard;
    if (early_saved.job && early_saved.address == ai->fifo[0].address && early_saved.length == early.length
        && early_saved.last_read == ai->last_read && early_saved.heard > played)
        played = early_saved.heard;
    early_saved.job = 0;
    early.heard = early.base + played;
}

/* A state goes through the job path, which keeps nothing beside it. For run-ahead or rollback (ours) that means the usual
 * timing from the next sample on, or each load would send a part of the buffer again; ai_early_saved and ai_early_loaded
 * see to the part already sent. */
void ai_early_job(int ours)
{
    early_saved.job = ours && early_mode > 0;
    if (!early_saved.job) return;
    if (!early_stopped) DebugMessage(M64MSG_INFO, "sound early: off, this state path keeps no sound beside its states");
    early_stopped = 1;
}

/* 0: nothing to keep */
unsigned int ai_early_state_size(void) { return ai_early_mode() > 0 ? (unsigned int)sizeof(early) : 0; }
void ai_early_state_save(void* to) { memcpy(to, &early, offsetof(struct ai_early, copy) + early.copied); }
void ai_early_state_load(const void* from)
{
    struct ai_early h;
    memcpy(&h, from, offsetof(struct ai_early, copy));
    memcpy(&early, from, offsetof(struct ai_early, copy) + h.copied);
    if (early.heard < early_heard_before) early.heard = early_heard_before; /* the listener stays where they were */
}


static uint32_t get_remaining_dma_length(struct ai_controller* ai)
{
    unsigned int* next_ai_event;
    unsigned int remaining_dma_duration;
    const uint32_t* cp0_regs;

    if (ai->fifo[0].duration == 0)
        return 0;

    cp0_update_count(ai->mi->r4300);
    next_ai_event = get_event(&ai->mi->r4300->cp0.q, AI_INT);
    if (next_ai_event == NULL)
        return 0;

    cp0_regs = r4300_cp0_regs(&ai->mi->r4300->cp0);
    if ((int)(cp0_regs[CP0_COUNT_REG] - *next_ai_event) >= 0)
        return 0;

    remaining_dma_duration = *next_ai_event - cp0_regs[CP0_COUNT_REG];

    uint64_t dma_length = (uint64_t)remaining_dma_duration * ai->fifo[0].length / ai->fifo[0].duration;
    return dma_length&~7;
}

static unsigned int get_dma_duration(struct ai_controller* ai)
{
    unsigned int samples_per_sec = ai->vi->clock / (1 + ai->regs[AI_DACRATE_REG]);
    unsigned int bytes_per_sample = 4; /* XXX: assume 16bit stereo - should depends on bitrate instead */
    unsigned int cpu_counts_per_sec = ai->vi->delay == 0 ? ai->vi->clock : ai->vi->delay * ai->vi->expected_refresh_rate; /* estimate cpu counts/sec using VI */

    return ai->regs[AI_LEN_REG] * (cpu_counts_per_sec / (bytes_per_sample * samples_per_sec));
}


static void do_dma(struct ai_controller* ai, struct ai_dma* dma)
{
    /* lazy initialization of sample format */
    if (ai->samples_format_changed)
    {
        unsigned int frequency = (ai->regs[AI_DACRATE_REG] == 0)
            ? 44100 /* default sample rate */
            : ai->vi->clock / (1 + ai->regs[AI_DACRATE_REG]);

        ai->iaout->set_frequency(ai->aout, frequency);

        ai->samples_format_changed = 0;
    }

    ai->last_read = dma->length;

    if (ai->delayed_carry) dma->address += 0x2000;

    if (((dma->address + dma->length) & 0x1FFF) == 0)
        ai->delayed_carry = 1;
    else
        ai->delayed_carry = 0;

    /* schedule end of dma event */
    cp0_update_count(ai->mi->r4300);
    add_interrupt_event(&ai->mi->r4300->cp0, AI_INT, dma->duration);

    ai_early_start(ai);
}

static void fifo_push(struct ai_controller* ai)
{
    unsigned int duration = get_dma_duration(ai) * ai->dma_modifier;

    if (ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY)
    {
        ai->fifo[1].address = ai->regs[AI_DRAM_ADDR_REG] & UINT32_C(0x00fffff8); /* bits 23:3, as the hardware */
        ai->fifo[1].length = ai->regs[AI_LEN_REG] & ~UINT32_C(7);
        ai->fifo[1].duration = duration;
        ai->regs[AI_STATUS_REG] |= AI_STATUS_FULL;
    }
    else
    {
        ai->fifo[0].address = ai->regs[AI_DRAM_ADDR_REG] & UINT32_C(0x00fffff8); /* bits 23:3, as the hardware */
        ai->fifo[0].length = ai->regs[AI_LEN_REG] & ~UINT32_C(7);
        ai->fifo[0].duration = duration;
        ai->regs[AI_STATUS_REG] |= AI_STATUS_BUSY;

        do_dma(ai, &ai->fifo[0]);
    }
}

static void fifo_pop(struct ai_controller* ai)
{
    if (ai->regs[AI_STATUS_REG] & AI_STATUS_FULL)
    {
        ai->fifo[0].address = ai->fifo[1].address;
        ai->fifo[0].length = ai->fifo[1].length;
        ai->fifo[0].duration = ai->fifo[1].duration;
        ai->regs[AI_STATUS_REG] &= ~AI_STATUS_FULL;

        do_dma(ai, &ai->fifo[0]);
    }
    else
    {
        ai->regs[AI_STATUS_REG] &= ~AI_STATUS_BUSY;
        ai->delayed_carry = 0;
    }
}


void init_ai(struct ai_controller* ai,
             struct mi_controller* mi,
             struct ri_controller* ri,
             struct vi_controller* vi,
             void* aout,
             const struct audio_out_backend_interface* iaout,
             float dma_modifier)
{
    ai->mi = mi;
    ai->ri = ri;
    ai->vi = vi;
    ai->aout = aout;
    ai->iaout = iaout;
    ai->dma_modifier = dma_modifier;
}

void poweron_ai(struct ai_controller* ai)
{
    memset(ai->regs, 0, AI_REGS_COUNT*sizeof(uint32_t));
    memset(ai->fifo, 0, AI_DMA_FIFO_SIZE*sizeof(struct ai_dma));
    ai->samples_format_changed = 0;
    memset(&early, 0, sizeof(early));
    early_heard_before = 0;
    memset(&early_saved, 0, sizeof(early_saved));
    ai->last_read = 0;
    ai->delayed_carry = 0;
}

void read_ai_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct ai_controller* ai = (struct ai_controller*)opaque;
    uint32_t reg = ai_reg(address);

    if (reg == AI_LEN_REG)
    {
        *value = get_remaining_dma_length(ai);
        if (*value < ai->last_read)
        {
            unsigned int diff = ai->fifo[0].length - ai->last_read;
            ai_played(ai, diff, ai->last_read - *value);
            ai->last_read = *value;
        }
    }
    else if (reg < AI_REGS_COUNT)
    {
        *value = ai->regs[reg];
    }
}

void write_ai_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct ai_controller* ai = (struct ai_controller*)opaque;
    uint32_t reg = ai_reg(address);

    switch (reg)
    {
    case AI_LEN_REG:
        masked_write(&ai->regs[AI_LEN_REG], value, mask);
        if (ai->regs[AI_LEN_REG] != 0) {
            fifo_push(ai);
        }
        else {
            /* stop sound */
        }
        return;

    case AI_STATUS_REG:
        clear_rcp_interrupt(ai->mi, MI_INTR_AI);
        return;

    case AI_DACRATE_REG:
        /* lazy audio format setting */
        if ((ai->regs[reg]) != (value & mask))
            ai->samples_format_changed = 1;

        masked_write(&ai->regs[reg], value, mask);
        return;
    }

    if (reg < AI_REGS_COUNT)
    {
        masked_write(&ai->regs[reg], value, mask);
    }
}

void ai_end_of_dma_event(void* opaque)
{
    struct ai_controller* ai = (struct ai_controller*)opaque;

    if (ai->last_read != 0)
    {
        unsigned int diff = ai->fifo[0].length - ai->last_read;
        ai_played(ai, diff, ai->last_read);
        ai->last_read = 0;
    }

    fifo_pop(ai);
    raise_rcp_interrupt(ai->mi, MI_INTR_AI);
}

