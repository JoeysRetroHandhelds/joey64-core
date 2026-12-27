/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - ai_controller.h                                         *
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

#ifndef M64P_DEVICE_RCP_AI_AI_CONTROLLER_H
#define M64P_DEVICE_RCP_AI_AI_CONTROLLER_H

#include <stddef.h>
#include <stdint.h>

#include "osal/preproc.h"

struct mi_controller;
struct ri_controller;
struct vi_controller;
struct audio_out_backend_interface;

enum ai_registers
{
    AI_DRAM_ADDR_REG,
    AI_LEN_REG,
    AI_CONTROL_REG,
    AI_STATUS_REG,
    AI_DACRATE_REG,
    AI_BITRATE_REG,
    AI_REGS_COUNT
};

struct ai_dma
{
    uint32_t address;
    uint32_t length;
    unsigned int duration;
};

enum { AI_DMA_FIFO_SIZE = 2 };

struct ai_controller
{
    uint32_t regs[AI_REGS_COUNT];
    struct ai_dma fifo[AI_DMA_FIFO_SIZE];
    unsigned int samples_format_changed;
    uint32_t last_read;
    uint32_t delayed_carry;
    float dma_modifier;

    struct mi_controller* mi;
    struct ri_controller* ri;
    struct vi_controller* vi;

    void* aout;
    const struct audio_out_backend_interface* iaout;
};

static osal_inline uint32_t ai_reg(uint32_t address)
{
    return (address & 0x1f) >> 2;
}

void init_ai(struct ai_controller* ai,
             struct mi_controller* mi,
             struct ri_controller* ri,
             struct vi_controller* vi,
             void* aout,
             const struct audio_out_backend_interface* iaout,
             float dma_modifier);

void poweron_ai(struct ai_controller* ai);

void read_ai_regs(void* opaque, uint32_t address, uint32_t* value);
void write_ai_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void ai_end_of_dma_event(void* opaque);

/* Joey64: sound handed over when it starts playing (ai_controller.c; N64_AUDIO_EARLY=0: off) */
void ai_early_vi(struct ai_controller* ai);         /* once a VI, after cp0_update_count */
void ai_early_saved(const struct ai_controller* ai); /* at any state save */
void ai_early_loaded(struct ai_controller* ai);     /* after any state load */
void ai_early_job(int ours);                        /* a state without the copy below; ours: run-ahead's or rollback's */
unsigned int ai_early_state_size(void);             /* what a run-ahead or rollback state keeps beside it: its own load must go on
                                                     * from exactly what had been sent, with the same lead, or sound is lost or doubled */
void ai_early_state_save(void* to);
void ai_early_state_load(const void* from);

#endif
