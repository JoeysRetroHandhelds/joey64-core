/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus-rsp-hle - alist.c                                         *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2014 Bobby Smiles                                       *
 *   Copyright (C) 2009 Richard Goedeken                                   *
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

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "alist.h"
#include "arithmetics.h"
#include "audio.h"
#include "hle_external.h"
#include "hle_internal.h"
#include "memory.h"

#if defined(__aarch64__) && S == 1
#include <arm_neon.h>
#endif

/* local functions */
static void swap(int16_t **a, int16_t **b)
{
    int16_t* tmp = *b;
    *b = *a;
    *a = tmp;
}

static int16_t* sample(struct hle_t* hle, unsigned pos)
{
    return (int16_t*)hle->alist_buffer + ((pos ^ S) & 0xfff);
}

static uint8_t* alist_u8(struct hle_t* hle, uint16_t dmem)
{
    return (uint8_t*)(hle->alist_buffer + ((dmem ^ S8) & 0xfff));
}

static int16_t* alist_s16(struct hle_t* hle, uint16_t dmem)
{
    return (int16_t*)(hle->alist_buffer + ((dmem ^ S16) & 0xfff));
}


/* global functions */
void alist_process(struct hle_t* hle, const acmd_callback_t abi[], unsigned int abi_size)
{
    uint32_t w1, w2;
    unsigned int acmd;

    const uint32_t *alist = dram_u32(hle, *dmem_u32(hle, TASK_DATA_PTR));
    const uint32_t *const alist_end = alist + (*dmem_u32(hle, TASK_DATA_SIZE) >> 2);

    while (alist != alist_end) {
        w1 = *(alist++);
        w2 = *(alist++);

        acmd = (w1 >> 24) & 0x7f;

        if (acmd < abi_size)
            (*abi[acmd])(hle, w1, w2);
        else
            HleWarnMessage(hle->user_defined, "Invalid ABI command %u", acmd);
    }
}

uint32_t alist_get_address(struct hle_t* hle, uint32_t so, const uint32_t *segments, size_t n)
{
    uint8_t  segment = (so >> 24) & 0x3f;
    uint32_t offset  = (so & 0xffffff);

    if (segment >= n) {
        HleWarnMessage(hle->user_defined, "Invalid segment %u", segment);
        return offset;
    }

    return segments[segment] + offset;
}

void alist_set_address(struct hle_t* hle, uint32_t so, uint32_t *segments, size_t n)
{
    uint8_t  segment = (so >> 24) & 0x3f;
    uint32_t offset  = (so & 0xffffff);

    if (segment >= n) {
        HleWarnMessage(hle->user_defined, "Invalid segment %u", segment);
        return;
    }

    segments[segment] = offset;
}

void alist_clear(struct hle_t* hle, uint16_t dmem, uint16_t count)
{
    while(count != 0) {
        *alist_u8(hle, dmem++) = 0;
        --count;
    }
}

void alist_load(struct hle_t* hle, uint16_t dmem, uint32_t address, uint16_t count)
{
    /* enforce DMA alignment constraints */
    dmem    &= ~3;
    address &= ~7;
    count = align(count, 8);
    memcpy(hle->alist_buffer + dmem, hle->dram + address, count);
}

void alist_save(struct hle_t* hle, uint16_t dmem, uint32_t address, uint16_t count)
{
    /* enforce DMA alignment constraints */
    dmem    &= ~3;
    address &= ~7;
    count = align(count, 8);
    memcpy(hle->dram + address, hle->alist_buffer + dmem, count);
}

void alist_move(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t count)
{
    while (count != 0) {
        *alist_u8(hle, dmemo++) = *alist_u8(hle, dmemi++);
        --count;
    }
}

/* Copies as LQV and SQV do, 16 bytes at a time. */
void alist_move16(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t count)
{
    uint8_t block[16];

    for (; count != 0; count -= 16, dmemi += 16, dmemo += 16) {
        for (unsigned i = 0; i < 16; i++)
            block[i] = *alist_u8(hle, dmemi + i);
        for (unsigned i = 0; i < 16; i++)
            *alist_u8(hle, dmemo + i) = block[i];
    }
}

void alist_copy_every_other_sample(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t count)
{
    while (count != 0) {
        *alist_s16(hle, dmemo) = *alist_s16(hle, dmemi);
        dmemo += 2;
        dmemi += 4;
        --count;
    }
}

void alist_repeat64(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint8_t count)
{
    uint16_t buffer[64];

    memcpy(buffer, hle->alist_buffer + dmemi, 128);

    while(count != 0) {
        memcpy(hle->alist_buffer + dmemo, buffer, 128);
        dmemo += 128;
        --count;
    }
}

void alist_copy_blocks(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t block_size, uint8_t count)
{
    int block_left = count;

    do
    {
        int bytes_left = block_size;

        do
        {
            memcpy(hle->alist_buffer + dmemo, hle->alist_buffer + dmemi, 0x20);
            bytes_left -= 0x20;

            dmemi += 0x20;
            dmemo += 0x20;

        } while(bytes_left > 0);

        --block_left;
    } while(block_left > 0);
}

void alist_interleave(struct hle_t* hle, uint16_t dmemo, uint16_t left, uint16_t right, uint16_t count)
{
    uint16_t       *dst  = (uint16_t*)(hle->alist_buffer + dmemo);
    const uint16_t *srcL = (uint16_t*)(hle->alist_buffer + left);
    const uint16_t *srcR = (uint16_t*)(hle->alist_buffer + right);

    count >>= 2;

    while(count != 0) {
        uint16_t l1 = *(srcL++);
        uint16_t l2 = *(srcL++);
        uint16_t r1 = *(srcR++);
        uint16_t r2 = *(srcR++);

#if M64P_BIG_ENDIAN
        *(dst++) = l1;
        *(dst++) = r1;
        *(dst++) = l2;
        *(dst++) = r2;
#else
        *(dst++) = r2;
        *(dst++) = l2;
        *(dst++) = r1;
        *(dst++) = l1;
#endif
        --count;
    }
}


/* RSP envelope state consists of two eight-lane gains, each split into
 * its integer and fractional vectors, followed by the target/rate vector. */
enum envelope { ENV_EXP, ENV_GE, ENV_LINEAR, ENV_LINEAR_XOR, ENV_LINEAR_FADE };

/* The eight gains are consecutive steps along one ramp, so they never turn around. */
static bool is_ramp(const uint16_t *lanes)
{
    bool up = true, down = true;
    for (unsigned i = 1; i < 8; i++) {
        up = up && (int16_t)lanes[i] >= (int16_t)lanes[i - 1];
        down = down && (int16_t)lanes[i] <= (int16_t)lanes[i - 1];
    }
    return up || down;
}

/* Save states made before the mixer kept the RSP's envelope state hold wet, dry, targets, steps
 * and the last gains as host words instead. Rebuild the eight lanes behind the last gain. */
static void convert_old_envelope(struct hle_t *hle, enum envelope kind, uint32_t address, uint16_t *state)
{
    const int32_t *old = (const int32_t *)dram_u32(hle, address);
    for (unsigned c = 0; c < 2; c++) {
        int16_t target = (kind >= ENV_LINEAR) ? (int16_t)old[2 + c] : old[2 + c] >> 16;
        int64_t last = old[8 + c], step = old[4 + c], back = step;
        if (kind == ENV_EXP) {
            /* step is the rate of each eight samples */
            back = 0;
            if (last != (int32_t)((uint32_t)target << 16) && step > 0)
                back = (((int64_t)old[6 + c] * 65536) / step - old[6 + c]) / -8;
        } else
            step *= 8;
        for (unsigned i = 0; i < 8; i++) {
            int64_t value = last - back * (7 - i);
            state[c*16 + i] = clamp_s16(value >> 16);
            state[c*16 + 8 + i] = value;
        }
        state[32 + c*3] = target;
        state[33 + c*3] = step >> 16;
        state[34 + c*3] = step;
    }
    state[38] = old[1];
    state[39] = old[0];
}

#if defined(__aarch64__) && S == 1
/* Each lane is a signed Q16.16 ramp. Keep the fractional word even if the
 * integer part saturates or hits the target. */
static inline int16x4_t advance_exp(int32x4_t ramp, int32_t step, uint16x4_t *fraction)
{
    int64x2_t a = vmull_n_s32(vget_low_s32(ramp), step);
    int64x2_t b = vmull_high_n_s32(ramp, step);
    int32x4_t integer = vuzp2q_s32(vreinterpretq_s32_s64(a), vreinterpretq_s32_s64(b));
    int32x4_t value = vshrn_high_n_s64(vshrn_n_s64(a, 16), b, 16);
    *fraction = vreinterpret_u16_s16(vmovn_s32(value));
    return vqmovn_s32(integer);
}

static inline void mix_output(int16_t *dst, int16x8_t input, int16x8_t gain, int16_t level)
{
    int16x8_t g = vqrdmulhq_n_s16(gain, level);
    int16x8_t old = vld1q_s16(dst);
    int32x4_t a = vmull_n_s16(vget_low_s16(old), 32767);
    int32x4_t b = vmull_high_n_s16(old, 32767);
    a = vmlal_s16(a, vget_low_s16(input), vget_low_s16(g));
    b = vmlal_high_s16(b, input, g);
    vst1q_s16(dst, vqrshrn_high_n_s32(vqrshrn_n_s32(a, 15), b, 15));
}

static void mix_envelope_blocks(uint16_t *state, unsigned c, enum envelope kind, int32_t step, int16_t limit,
        const int16_t *src, int16_t *dry, int16_t *wet, unsigned first, unsigned end)
{
    uint16_t *hi = state + c * 16;
    uint16x8_t gain = vld1q_u16(hi);
    uint16x8_t fraction = vld1q_u16(hi + 8);
    const int16_t invert = -(state[38 + c] & 1);
    for (unsigned i = first; i < end; i += 8) {
        int32x4_t x = vreinterpretq_s32_u16(vzip1q_u16(fraction, gain));
        int32x4_t y = vreinterpretq_s32_u16(vzip2q_u16(fraction, gain));
        int16x8_t next;
        if (kind == ENV_EXP) {
            uint16x4_t lo0, lo1;
            int16x4_t a = advance_exp(x, step, &lo0);
            int16x4_t b = advance_exp(y, step, &lo1);
            fraction = vcombine_u16(lo0, lo1);
            next = vcombine_s16(a, b);
        } else {
            /* Only the integer half saturates. The low half wraps even if
             * adding the step would take the whole value past INT32_MAX. */
            x = vqaddq_s32(x, vdupq_n_s32(step));
            y = vqaddq_s32(y, vdupq_n_s32(step));
            next = vshrn_high_n_s32(vshrn_n_s32(x, 16), y, 16);
            fraction = vaddq_u16(fraction, vdupq_n_u16(step));
        }
        /* GE uses a linear step with the exponential envelope's comparison. */
        if (kind >= ENV_LINEAR && step >= 0)
            gain = vreinterpretq_u16_s16(vminq_s16(next, vdupq_n_s16(limit)));
        else if (kind < ENV_LINEAR && step >= 65536)
            gain = vminq_u16(vreinterpretq_u16_s16(next), vdupq_n_u16(limit));
        else
            gain = vreinterpretq_u16_s16(vmaxq_s16(next, vdupq_n_s16(limit)));
        int16x8_t input = vld1q_s16(src + i);
        if (kind == ENV_LINEAR_XOR)
            input = veorq_s16(input, vdupq_n_s16(invert));
        else if (kind == ENV_LINEAR_FADE)
            input = vqrdmulhq_n_s16(input, invert ? -32768 : 32767);
        int16x8_t g = vrev32q_s16(vreinterpretq_s16_u16(gain));
        mix_output(dry + i, input, g, state[38]);
        if (wet)
            mix_output(wet + i, input, g, state[39]);
    }
    vst1q_u16(hi, gain);
    vst1q_u16(hi + 8, fraction);
}

static bool separate_blocks(const int16_t *a, const int16_t *b)
{
    return a - b >= 8 || b - a >= 8;
}
#endif

static void mix_envelope(struct hle_t *hle, bool init, bool aux, enum envelope kind,
        uint16_t dl, uint16_t dr, uint16_t wl, uint16_t wr,
        uint16_t input, uint16_t count, int16_t dry, int16_t wet,
        const int16_t *vol, const int16_t *target, const int32_t *rate,
        uint32_t address)
{
    const bool linear = kind != ENV_EXP;
    uint16_t state[40] = {0};
    int16_t *src = (int16_t *)(hle->alist_buffer + input);
    int16_t *dst[4] = {
        (int16_t *)(hle->alist_buffer + dl), (int16_t *)(hle->alist_buffer + dr),
        (int16_t *)(hle->alist_buffer + wl), (int16_t *)(hle->alist_buffer + wr)
    };

    if (init) {
        for (unsigned c = 0; c < 2; c++) {
            state[32 + 3*c] = target[c];
            state[33 + 3*c] = (uint32_t)rate[c] >> 16;
            state[34 + 3*c] = rate[c];
        }
        state[38] = dry;
        state[39] = wet;
    } else {
        dram_load_u16(hle, state, address, 40);
        if (!is_ramp(state) || !is_ramp(state + 16))
            convert_old_envelope(hle, kind, address, state);
    }

    /* Each lane advances once per eight samples. The first group interpolates
     * the initial step with the last phase just below 1.0 (unsigned Q16). */
    for (unsigned c = 0; c < 2; c++) {
        uint16_t *hi = state + c * 16;
        uint16_t *lo = hi + 8;
        int16_t limit = state[32 + c*3];
        int32_t step = (int32_t)((uint32_t)state[33 + c*3] << 16 | state[34 + c*3]);
        /* Bit 0 of the dry and wet gains inverts the left and right input, with VXOR
         * in most command lists. One list multiplies by the sign instead, and bit 1 fades the first
         * eight samples over from the opposite sign. */
        static const int16_t fade[8] = {-26214,-19660,-13107,-6553,6553,13107,19660,26214};
        const int16_t invert = (kind == ENV_LINEAR_XOR) ? -(state[38 + c] & 1) : 0;
        const int16_t sign = (state[38 + c] & 1) ? -32768 : 32767;
        unsigned scalar_count = count / 2;
#if defined(__aarch64__) && S == 1
        /* Preserve sample order for overlapping buffers and the special
         * interpolation on the first eight samples of a new voice. */
        if (count >= 16 && !(count & 15) &&
            separate_blocks(src, dst[c]) && (!aux ||
            (separate_blocks(src, dst[c + 2]) && separate_blocks(dst[c], dst[c + 2]))))
            scalar_count = init || kind == ENV_LINEAR_FADE ? 8 : 0;
#endif
        for (unsigned i = 0; i < scalar_count; i++) {
            unsigned lane = i & 7;
            int64_t value;
            if (init && i < 8) {
                int64_t start = (int32_t)vol[c] * 65536;
                int64_t change = linear ? step : (int64_t)vol[c] * step - start;
                unsigned phase = lane == 7 ? 65535 : (lane + 1) * 8192;
                value = start + ((change * phase) >> 16);
            } else {
                value = (int16_t)hi[lane] * 65536 + lo[lane];
                value = linear ? value + step : (value * step) >> 16;
            }
            int gain = clamp_s16(value >> 16);
            bool take;
            if (kind >= ENV_LINEAR)
                take = (step >= 0) ? gain > limit : gain < limit;
            else if (step >= 65536) /* VCL compares unsigned: a negative gain also takes the target. */
                take = (uint16_t)gain > (uint16_t)limit;
            else
                take = gain < limit;
            if (take)
                gain = limit;
            hi[lane] = gain;
            /* VMADN saturates the low half when initialization overflows. */
            if (init && i < 8 && value > INT32_MAX)
                lo[lane] = 0xffff;
            else if (init && i < 8 && value < INT32_MIN)
                lo[lane] = 0;
            else
                lo[lane] = value;

            int16_t sample = src[i ^ S] ^ invert;
            if (kind == ENV_LINEAR_FADE) {
                int16_t phase = sign;
                if (i < 8)
                    phase = clamp_s16(vmulf((state[38 + c] & 2) ? fade[i] : 32767, sign));
                sample = clamp_s16(vmulf(sample, phase));
            }
            for (unsigned j = 0; j < (aux ? 2u : 1u); j++) {
                int16_t *out = dst[c + 2*j] + (i ^ S);
                int g = clamp_s16(vmulf(gain, state[38+j]));
                *out = clamp_s16((*out * 32767 + sample * g + 0x4000) >> 15);
            }
        }
#if defined(__aarch64__) && S == 1
        if (scalar_count < count / 2)
            mix_envelope_blocks(state, c, kind, step, limit, src, dst[c], aux ? dst[c + 2] : NULL, scalar_count, count / 2);
#endif
    }
    dram_store_u16(hle, state, address, 40);
}


void alist_envmix_exp(
        struct hle_t* hle,
        bool init,
        bool aux,
        uint16_t dmem_dl, uint16_t dmem_dr,
        uint16_t dmem_wl, uint16_t dmem_wr,
        uint16_t dmemi, uint16_t count,
        int16_t dry, int16_t wet,
        const int16_t *vol,
        const int16_t *target,
        const int32_t *rate,
        uint32_t address)
{
    mix_envelope(hle, init, aux, ENV_EXP, dmem_dl, dmem_dr, dmem_wl, dmem_wr,
                 dmemi, count, dry, wet, vol, target, rate, address);
}

void alist_envmix_ge(
        struct hle_t* hle,
        bool init,
        bool aux,
        uint16_t dmem_dl, uint16_t dmem_dr,
        uint16_t dmem_wl, uint16_t dmem_wr,
        uint16_t dmemi, uint16_t count,
        int16_t dry, int16_t wet,
        const int16_t *vol,
        const int16_t *target,
        const int32_t *rate,
        uint32_t address)
{
    mix_envelope(hle, init, aux, ENV_GE, dmem_dl, dmem_dr, dmem_wl, dmem_wr,
                 dmemi, count, dry, wet, vol, target, rate, address);
}

void alist_envmix_lin(
        struct hle_t* hle,
        bool init,
        uint16_t dmem_dl, uint16_t dmem_dr,
        uint16_t dmem_wl, uint16_t dmem_wr,
        uint16_t dmemi, uint16_t count,
        int16_t dry, int16_t wet,
        const int16_t *vol,
        const int16_t *target,
        const int32_t *rate,
        uint32_t address)
{
    mix_envelope(hle, init, true, ENV_LINEAR + hle->alist_naudio.surround, dmem_dl, dmem_dr, dmem_wl, dmem_wr,
                 dmemi, count, dry, wet, vol, target, rate, address);
}

void alist_envmix_nead(
        struct hle_t* hle,
        bool swap_wet_LR,
        uint16_t dmem_dl,
        uint16_t dmem_dr,
        uint16_t dmem_wl,
        uint16_t dmem_wr,
        uint16_t dmemi,
        unsigned count,
        uint16_t *env_values,
        uint16_t *env_steps,
        const int16_t *xors)
{
    int16_t *in = (int16_t*)(hle->alist_buffer + dmemi);
    int16_t *dl = (int16_t*)(hle->alist_buffer + dmem_dl);
    int16_t *dr = (int16_t*)(hle->alist_buffer + dmem_dr);
    int16_t *wl = (int16_t*)(hle->alist_buffer + dmem_wl);
    int16_t *wr = (int16_t*)(hle->alist_buffer + dmem_wr);

    /* make sure count is a multiple of 8 */
    count = align(count, 8);

    if (swap_wet_LR)
        swap(&wl, &wr);

    while (count != 0) {
        size_t i;
        for(i = 0; i < 8; ++i) {
            int16_t l  = (((int32_t)in[i^S] * (uint32_t)env_values[0]) >> 16) ^ xors[0];
            int16_t r  = (((int32_t)in[i^S] * (uint32_t)env_values[1]) >> 16) ^ xors[1];
            int16_t l2 = (((int32_t)l * (uint32_t)env_values[2]) >> 16) ^ xors[2];
            int16_t r2 = (((int32_t)r * (uint32_t)env_values[2]) >> 16) ^ xors[3];

            dl[i^S] = clamp_s16(dl[i^S] + l);
            dr[i^S] = clamp_s16(dr[i^S] + r);
            wl[i^S] = clamp_s16(wl[i^S] + l2);
            wr[i^S] = clamp_s16(wr[i^S] + r2);
        }

        env_values[0] += env_steps[0];
        env_values[1] += env_steps[1];
        env_values[2] += env_steps[2];

        dl += 8;
        dr += 8;
        wl += 8;
        wr += 8;
        in += 8;
        count -= 8;
    }
}


void alist_mix(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t count, int16_t gain)
{
    int16_t       *dst = (int16_t*)(hle->alist_buffer + dmemo);
    const int16_t *src = (int16_t*)(hle->alist_buffer + dmemi);

    count >>= 1;

    while(count != 0) {
        /* MIXER starts with VMULF by 0x7fff and adds the source with VMACF.
         * Round once, keeping the full accumulator until saturation. */
        int32_t mix = *dst * 0x7fff + *src * gain;
        *dst = clamp_s16((mix + 0x4000) >> 15);

        ++dst;
        ++src;
        --count;
    }
}

/* These commands operate on byte addresses. Only write complete samples
 * within DMEM. memcpy also handles an odd start without an unaligned cast. */
static unsigned mult_bytes(uint16_t dmem, uint16_t count)
{
    const unsigned remaining = 0x1000u - dmem;
    return count < remaining ? count : remaining;
}

void alist_multQ44(struct hle_t* hle, uint16_t dmem, uint16_t count, uint8_t gain)
{
    dmem &= 0xfff;
    unsigned bytes = mult_bytes(dmem, count);
    for (unsigned i = 0; i + 1 < bytes; i += 2) {
        int16_t sample;
        memcpy(&sample, hle->alist_buffer + dmem + i, sizeof(sample));
        sample = clamp_s16(sample * gain >> 4);
        memcpy(hle->alist_buffer + dmem + i, &sample, sizeof(sample));
    }
}

void alist_mult_table(struct hle_t* hle, uint16_t dmem, uint16_t dmemt, uint16_t count)
{
    dmem &= 0xfff;
    unsigned bytes = mult_bytes(dmem, count);
    for (unsigned i = 0; i + 1 < bytes; i += 2) {
        /* The 32 coefficients repeat and can straddle the DMEM boundary. */
        unsigned addr = (dmemt + (i & 63)) & 0xfff;
        uint8_t pair[2] = { hle->alist_buffer[addr], hle->alist_buffer[(addr + 1) & 0xfff] };
        int16_t sample, factor;
        memcpy(&factor, pair, sizeof(factor));
        memcpy(&sample, hle->alist_buffer + dmem + i, sizeof(sample));
        sample = clamp_s16(sample * factor);
        memcpy(hle->alist_buffer + dmem + i, &sample, sizeof(sample));
    }
}

void alist_add(struct hle_t* hle, uint16_t dmemo, uint16_t dmemi, uint16_t count, const uint16_t *carry)
{
    int16_t       *dst = (int16_t*)(hle->alist_buffer + dmemo);
    const int16_t *src = (int16_t*)(hle->alist_buffer + dmemi);

    count >>= 1;

    if (carry && count >= 8) {
        for (unsigned i = 0; i < 8; i++)
            dst[i^S] = clamp_s16(dst[i^S] + src[i^S] + (carry[i] >> 15));
        dst += 8;
        src += 8;
        count -= 8;
    }

    while(count != 0) {
        *dst = clamp_s16(*dst + *src);

        ++dst;
        ++src;
        --count;
    }
}

static void alist_resample_reset(struct hle_t* hle, uint16_t pos, uint32_t* pitch_accu)
{
    unsigned k;

    for(k = 0; k < 4; ++k)
        *sample(hle, pos + k) = 0;

    *pitch_accu = 0;
}

static void alist_resample_load(struct hle_t* hle, uint32_t address, uint16_t pos, uint32_t* pitch_accu)
{
    *sample(hle, pos + 0) = *dram_u16(hle, address + 0);
    *sample(hle, pos + 1) = *dram_u16(hle, address + 2);
    *sample(hle, pos + 2) = *dram_u16(hle, address + 4);
    *sample(hle, pos + 3) = *dram_u16(hle, address + 6);

    *pitch_accu = *dram_u16(hle, address + 8);
}

static void alist_resample_save(struct hle_t* hle, uint32_t address, uint16_t pos, uint32_t pitch_accu)
{
    *dram_u16(hle, address + 0) = *sample(hle, pos + 0);
    *dram_u16(hle, address + 2) = *sample(hle, pos + 1);
    *dram_u16(hle, address + 4) = *sample(hle, pos + 2);
    *dram_u16(hle, address + 6) = *sample(hle, pos + 3);

    *dram_u16(hle, address + 8) = pitch_accu;
}

#if defined(__aarch64__) && S == 1

/* Two outputs, each from four samples. DMEM swaps the two halfwords
 * in each word. Do that swap in the byte indices for the table lookup. */
static inline int16x8_t resample_pair(uint8x16x3_t data, uint32_t a, uint32_t b)
{
    const uint8x16_t offsets = {0,1,2,3,4,5,6,7,0,1,2,3,4,5,6,7};
    uint8x16_t index = vcombine_u8(vdup_n_u8((a >> 16) * 2), vdup_n_u8((b >> 16) * 2));
    index = veorq_u8(vaddq_u8(index, offsets), vdupq_n_u8(2));
    int16x8_t taps = vreinterpretq_s16_u8(vqtbl3q_u8(data, index));
    int16x8_t weights = vcombine_s16(vld1_s16(RESAMPLE_LUT + ((a & 0xfc00) >> 8)),
                                     vld1_s16(RESAMPLE_LUT + ((b & 0xfc00) >> 8)));
    return vqrdmulhq_s16(taps, weights);
}

static inline int16x8_t resample_halves(int16x8_t a, int16x8_t b)
{
    int32x4_t x = vreinterpretq_s32_s16(a), y = vreinterpretq_s32_s16(b);
    return vqaddq_s16(vreinterpretq_s16_s32(vuzp1q_s32(x, y)),
                      vreinterpretq_s16_s32(vuzp2q_s32(x, y)));
}

/* At most two input samples per output, plus one for word alignment
 * and three for the remaining taps. Read the whole block before writing. */
static inline int16x8_t resample_eight(const uint8_t *src, uint32_t phase, uint32_t pitch)
{
    uint8x16x3_t data = vld1q_u8_x3(src);
    int16x8_t a = resample_pair(data, phase, phase + pitch);
    int16x8_t b = resample_pair(data, phase + 2 * pitch, phase + 3 * pitch);
    int16x8_t c = resample_pair(data, phase + 4 * pitch, phase + 5 * pitch);
    int16x8_t d = resample_pair(data, phase + 6 * pitch, phase + 7 * pitch);
    int16x8_t lo = resample_halves(a, b), hi = resample_halves(c, d);
    return vqaddq_s16(vuzp1q_s16(lo, hi), vuzp2q_s16(lo, hi));
}
#endif

void alist_resample(
        struct hle_t* hle,
        bool init,
        unsigned history,
        uint16_t dmemo,
        uint16_t dmemi,
        uint16_t count,
        uint32_t pitch,     /* Q16.16 */
        uint32_t address)
{
    uint32_t pitch_accu;

    uint16_t ipos = dmemi >> 1;
    uint16_t opos = dmemo >> 1;
    count >>= 1;
    ipos -= 4;

    if (init)
        alist_resample_reset(hle, ipos, &pitch_accu);
    else
        alist_resample_load(hle, address, ipos, &pitch_accu);

    if (history) {
        /* The input rate was halved or doubled: keep every other history sample, or
         * repeat each of them. */
        int16_t h[4];
        for (unsigned k = 0; k < 4; k++)
            h[k] = *sample(hle, ipos + k);
        if (history & 2) {
            ipos += 2;
            *sample(hle, ipos) = h[0];
            *sample(hle, ipos + 1) = h[2];
        } else {
            ipos -= 4;
            for (unsigned k = 0; k < 8; k++)
                *sample(hle, ipos + k) = h[k / 2];
        }
    }

#if defined(__aarch64__) && S == 1
    /* Keep short tails, unaligned output and wrapped reads on the scalar path. */
    const unsigned samples = sizeof(hle->alist_buffer) / sizeof(int16_t);
    while (count >= 8 && pitch <= 0x20000 && ipos <= samples - 24 &&
           !(opos & 1) && opos <= samples - 8) {
        const uint8_t *src = hle->alist_buffer + 2 * (ipos & ~1u);
        uint32_t phase = pitch_accu + ((ipos & 1u) << 16);
        int16x8_t out = resample_eight(src, phase, pitch);
        vst1q_s16((int16_t *)hle->alist_buffer + opos, vrev32q_s16(out));
        pitch_accu += 8 * pitch;
        ipos += pitch_accu >> 16;
        pitch_accu &= 0xffff;
        opos += 8;
        count -= 8;
    }
#endif

    while (count != 0) {
        /* The inputs of eight samples are read before any of the eight is written, which
         * shows when input and output overlap. */
        int16_t out[8];
        unsigned n = (count < 8) ? count : 8;

        for (unsigned i = 0; i < n; i++) {
            const int16_t* lut = RESAMPLE_LUT + ((pitch_accu & 0xfc00) >> 8);

            /* VMULF rounds each lane before the two saturating VADD reductions. */
            int16_t taps[4];
            for (unsigned k = 0; k < 4; k++)
                taps[k] = clamp_s16(vmulf(*sample(hle, ipos + k), lut[k]));
            out[i] = clamp_s16(clamp_s16(taps[0] + taps[2]) + clamp_s16(taps[1] + taps[3]));

            pitch_accu += pitch;
            ipos += (pitch_accu >> 16);
            pitch_accu &= 0xffff;
        }
        for (unsigned i = 0; i < n; i++)
            *sample(hle, opos++) = out[i];
        count -= n;
    }

    alist_resample_save(hle, address, ipos, pitch_accu);
}

void alist_resample_zoh(
        struct hle_t* hle,
        uint16_t dmemo,
        uint16_t dmemi,
        uint16_t count,
        uint32_t pitch,
        uint32_t pitch_accu)
{
    /* The position is a byte address in 16.16 and moves by four times the pitch. Four samples
     * are read before they are written. */
    uint32_t pos  = ((uint32_t)dmemi << 16) | (pitch_accu & 0xffff);
    uint16_t opos = dmemo >> 1;
    int left = count;

    do {
        int16_t x[4];

        for (unsigned i = 0; i < 4; ++i) {
            x[i] = *sample(hle, pos >> 17);
            pos += pitch << 1;
        }
        for (unsigned i = 0; i < 4; ++i)
            *sample(hle, opos++) = x[i];

        left -= 8;
    } while (left > 0);
}

typedef unsigned int (*adpcm_predict_frame_t)(struct hle_t* hle,
                                              int16_t* dst, uint16_t dmemi, unsigned char scale);

static unsigned int adpcm_predict_frame_4bits(struct hle_t* hle,
                                              int16_t* dst, uint16_t dmemi, unsigned char scale)
{
    unsigned int i;
    unsigned int rshift = (scale < 12) ? 12 - scale : 0;

    for(i = 0; i < 8; ++i) {
        uint8_t byte = *alist_u8(hle, dmemi++);

        *(dst++) = adpcm_predict_sample(byte, 0xf0,  8, rshift);
        *(dst++) = adpcm_predict_sample(byte, 0x0f, 12, rshift);
    }

    return 8;
}

static unsigned int adpcm_predict_frame_2bits(struct hle_t* hle,
                                              int16_t* dst, uint16_t dmemi, unsigned char scale)
{
    unsigned int i;
    unsigned int rshift = (scale < 14) ? 14 - scale : 0;

    for(i = 0; i < 4; ++i) {
        uint8_t byte = *alist_u8(hle, dmemi++);

        *(dst++) = adpcm_predict_sample(byte, 0xc0,  8, rshift);
        *(dst++) = adpcm_predict_sample(byte, 0x30, 10, rshift);
        *(dst++) = adpcm_predict_sample(byte, 0x0c, 12, rshift);
        *(dst++) = adpcm_predict_sample(byte, 0x03, 14, rshift);
    }

    return 4;
}

/* Read one frame and its predictors. The book has room for eight predictors; higher
 * numbers read on into the DMEM behind it. */
static unsigned adpcm_read_frame(struct hle_t* hle, adpcm_predict_frame_t predict_frame,
                                 const int16_t* codebook, uint16_t codebook_dmem,
                                 uint16_t dmemi, int16_t* frame, int16_t* book)
{
    uint8_t code = *alist_u8(hle, dmemi);
    unsigned predictor = (code & 0xf) << 4;

    for (unsigned i = 0; i < 16; ++i)
        book[i] = (predictor < 16 * 8) ? codebook[predictor + i]
                                       : *alist_s16(hle, codebook_dmem + (predictor + i) * 2);

    return 1 + predict_frame(hle, frame, dmemi + 1, code >> 4);
}

void alist_adpcm(
        struct hle_t* hle,
        bool init,
        bool loop,
        bool two_bit_per_sample,
        uint16_t dmemo,
        uint16_t dmemi,
        uint16_t count,
        const int16_t* codebook,
        uint16_t codebook_dmem,
        uint32_t loop_address,
        uint32_t last_frame_address,
        int16_t* residual)
{
    int16_t last_frame[16];
    int16_t frame[2][16];
    int16_t book[2][16];
    unsigned now = 0;
    size_t i;

    adpcm_predict_frame_t predict_frame = (two_bit_per_sample)
        ? adpcm_predict_frame_2bits
        : adpcm_predict_frame_4bits;

    assert((count & 0x1f) == 0);

    if (init)
        memset(last_frame, 0, 16*sizeof(last_frame[0]));
    else
        dram_load_u16(hle, (uint16_t*)last_frame, ((loop) ? loop_address : last_frame_address) & ~7, 16);

    for(i = 0; i < 16; ++i, dmemo += 2)
        *alist_s16(hle, dmemo) = last_frame[i];

    if (count != 0)
        dmemi += adpcm_read_frame(hle, predict_frame, codebook, codebook_dmem, dmemi, frame[0], book[0]);

    while (count != 0) {
        /* The next frame is read before this one is written, which shows when input and
         * output overlap. */
        if (count > 32)
            dmemi += adpcm_read_frame(hle, predict_frame, codebook, codebook_dmem, dmemi,
                                      frame[now ^ 1], book[now ^ 1]);

        adpcm_compute_residuals(last_frame    , frame[now]    , book[now], last_frame + 14, 8);
        adpcm_compute_residuals(last_frame + 8, frame[now] + 8, book[now], last_frame + 6 , 8);

        for(i = 0; i < 16; ++i, dmemo += 2)
            *alist_s16(hle, dmemo) = last_frame[i];

        if (residual)
            memcpy(residual, frame[now], 4 * sizeof(frame[0][0]));

        now ^= 1;
        count -= 32;
    }

    dram_store_u16(hle, (uint16_t*)last_frame, last_frame_address & ~7, 16);
}


/* Eight tap FIR filter. The state in RDRAM is the last input block and, when smooth is
 * set, the coefficients, which are averaged with those of the preceding call. */
void alist_filter(
        struct hle_t* hle,
        bool init,
        bool smooth,
        uint16_t dmem,
        uint16_t count,
        int16_t* h,
        uint32_t address)
{
    int16_t *dst = (int16_t*)(hle->alist_buffer + dmem);
    int16_t state[16] = {0};
    int left = count;

    if (!init)
        dram_load_u16(hle, (uint16_t*)state, address & ~7, smooth ? 16 : 8);

    if (smooth) {
        for (unsigned i = 0; i < 8; ++i)
            state[8 + i] = h[i] = (h[i] + state[8 + i] + 1) >> 1;
    }

    do {
        int16_t x[16];

        memcpy(x, state, 8 * sizeof(x[0]));
        for (unsigned i = 0; i < 8; ++i)
            state[i] = x[8 + i] = dst[i^S];

        for (unsigned i = 0; i < 8; ++i) {
            int64_t accu = 0x4000;
            for (unsigned k = 0; k < 8; ++k)
                accu += (int32_t)h[k] * x[8 + i - k];
            accu >>= 15;
            dst[i^S] = (accu > 32767) ? 32767 : (accu < -32768) ? -32768 : accu;
        }

        dst += 8;
        left -= 16;
    } while (left > 0);

    dram_store_u16(hle, (uint16_t*)state, address & ~7, smooth ? 16 : 8);
}

void alist_polef(
        struct hle_t* hle,
        int16_t l1,
        int16_t l2,
        uint16_t dmemo,
        uint16_t dmemi,
        uint16_t count,
        uint16_t gain,
        int16_t* table,
        uint32_t address)
{
    int16_t *dst = (int16_t*)(hle->alist_buffer + dmemo);

    const int16_t* const h1 = table;
          int16_t* const h2 = table + 8;

    unsigned i;
    int16_t h2_before[8];

    count = align(count, 16);

    for(i = 0; i < 8; ++i) {
        h2_before[i] = h2[i];
        h2[i] = ((int32_t)h2[i] * (uint16_t)(gain << 2)) >> 16;
    }

    do
    {
        int16_t frame[8];

        for(i = 0; i < 8; ++i, dmemi += 2)
            frame[i] = *alist_s16(hle, dmemi);

        for(i = 0; i < 8; ++i) {
            int64_t accu = (int64_t)frame[i] * (int16_t)gain;
            accu += (int64_t)h1[i]*l1 + (int64_t)h2_before[i]*l2;
            for (unsigned k = 0; k < i; ++k)
                accu += (int32_t)h2[i - 1 - k] * frame[k];
            accu = (int32_t)accu >> 14; /* only the sum's low 32 bits are kept */
            dst[i^S] = (accu > 32767) ? 32767 : (accu < -32768) ? -32768 : accu;
        }

        l1 = dst[6^S];
        l2 = dst[7^S];

        dst += 8;
        count -= 16;
    } while (count != 0);

    dram_store_u32(hle, (uint32_t*)(dst - 4), address, 2);
}

/* Pole filter of the naudio command lists with MP3 support. Two effects of its
 * register use are kept: the start flag is tested after the command word was shifted
 * left by two, so gain bit 14 selects a cleared history, and the first pass writes
 * v30 to the block before the filtered one. v30 holds the first four lanes left by the
 * preceding command. */
void alist_polef_naudio(
        struct hle_t* hle,
        uint16_t dmem,
        uint16_t count,
        uint16_t gain,
        int16_t* table,
        int16_t* v30,
        uint32_t address)
{
    int16_t *dst = (int16_t*)(hle->alist_buffer + dmem);
    int16_t* const h2 = table + 8;
    const uint16_t scale = gain << 2;
    int16_t h2_before[8];
    int16_t before[8] = {0};
    int16_t l2;
    unsigned i;

    if (!(gain & 0x4000)) {
        memcpy(before, v30, 4 * sizeof(before[0]));
        dram_load_u16(hle, (uint16_t*)before + 4, address, 4);
    }
    for (i = 0; i < 8; ++i)
        dst[(int)(i^S) - 8] = before[i];
    l2 = before[7];

    for (i = 0; i < 8; ++i) {
        h2_before[i] = h2[i];
        h2[i] = ((int32_t)h2[i] * scale) >> 16;
    }

    for (; count != 0; count -= 16, dst += 8) {
        int16_t frame[8];

        for (i = 0; i < 8; ++i)
            frame[i] = dst[i^S];

        for (i = 0; i < 8; ++i) {
            int64_t accu = (int64_t)frame[i] * (int16_t)gain;
            accu += (int64_t)h2_before[i] * l2;
            for (unsigned k = 0; k < i; ++k)
                accu += (int32_t)h2[i - 1 - k] * frame[k];
            accu >>= 14;
            before[i] = (accu > 32767) ? 32767 : (accu < -32768) ? -32768 : accu;
        }
        for (i = 0; i < 8; ++i)
            dst[i^S] = before[i];

        l2 = before[7];
    }

    memcpy(v30, before, 4 * sizeof(before[0]));
    dram_store_u16(hle, (uint16_t*)before + 4, address, 4);
}

/* Two zeros and two poles. Every product is rounded and every addition saturates. */
void alist_iirf(
        struct hle_t* hle,
        bool init,
        uint16_t dmem,
        uint16_t count,
        const int16_t* table,
        int16_t* v30,
        uint32_t address)
{
    int16_t *dst = (int16_t*)(hle->alist_buffer + dmem);
    int16_t h[4] = {0}; /* x[-2], x[-1], y[-2], y[-1] */

    if (!init)
        dram_load_u16(hle, (uint16_t*)h, address, 4);

    for (unsigned i = 0; i < count / 2u; ++i) {
        int16_t x = dst[i^S];
        int16_t v = clamp_s16(clamp_s16(vmulf(x, table[0])) + clamp_s16(vmulf(h[1], table[1])));
        v = clamp_s16(v + clamp_s16(vmulf(h[0], table[0])));
        v = clamp_s16(v + clamp_s16(2 * clamp_s16(vmulf(h[2], table[9]))));
        v = clamp_s16(v + clamp_s16(2 * clamp_s16(vmulf(h[3], table[8]))));
        h[0] = h[1];
        h[1] = x;
        h[2] = h[3];
        h[3] = v;
        dst[i^S] = v;
    }

    for (unsigned i = 0; i < 4; ++i)
        v30[i] = clamp_s16(vmulf(dst[(count / 2u + i)^S], table[0]));
    dram_store_u16(hle, (uint16_t*)h, address, 4);
}

/* Perform a clamped gain, then attenuate it back by an amount */
void alist_overload(struct hle_t* hle, uint16_t dmem, int16_t count, int16_t gain, uint16_t attenuation)
{
    int16_t accu;
    int16_t * sample = (int16_t*)(hle->alist_buffer + dmem);

    while (count != 0)
    {
        accu = clamp_s16(*sample * gain);
        *sample = (accu * attenuation) >> 16;
        sample++;
        count --;
    }
}
