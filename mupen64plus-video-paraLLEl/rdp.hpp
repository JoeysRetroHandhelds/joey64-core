#ifndef PARALLEL_RDP_HPP
#define PARALLEL_RDP_HPP

#include "vulkan_headers.hpp"

#include <libretro.h>
#include <libretro_vulkan.h>
#include <memory>
#include <vector>

#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"

namespace RDP
{
bool init();
void deinit();
void begin_frame();

void process_commands();
void feed_commands(const uint32_t *words, unsigned pairs);
int pending_commands();
// Joey64 (run-ahead copy-on-write): smart sync tracks every RDRAM page the RDP draws; settle waits for what it drew
bool smart_on();
bool smart_drawing();
void smart_settle();
void dma_guard(uint32_t addr, uint32_t len); // async guard: a DMA into pages with RDP writes still to come waits
bool dma_guard_on();
void read_guard(uint32_t addr, uint32_t len); // N64_AGUARD_READ: a DMA read of drawn bytes still to land waits for their stamp
void dma_guard_end(); // N64_AGUARD_READ=1: a guarded DMA's copy is done (shuts again the pages it opened)
void ra_settle(); // run-ahead's take and put back: smart_settle, or a wait for all queued work (audit 3 M2)
void state_settle(); // before any other savestate, load or a hard reset: all queued work done and in RDRAM
void set_hidden_frame(int av);
void drop_pending_commands();
bool ra_prepare(unsigned slot);
void ra_state(bool restore, unsigned slot = 0);
void state_scissor_save(uint32_t *words); // the game's last SetScissor (2 words) for a savestate
void state_scissor_load(const uint32_t *words); // null: a state from before 1.11
void reset_scissor(); // a new game
extern const struct retro_hw_render_interface_vulkan *vulkan;

extern unsigned width;
extern unsigned height;
extern unsigned upscaling;
unsigned drawn_upscaling();
extern unsigned overscan;
extern unsigned downscaling_steps;
extern bool synchronous_wanted; // the option; synchronous is what runs (see apply_synchronous)
void apply_synchronous();
extern bool synchronous, divot_filter, gamma_dither, vi_aa, vi_scale, dither_filter, interlacing;
extern bool auto_texture_lod, native_texture_lod, native_tex_rect, super_sampled_read_back, super_sampled_dither;
extern bool frame_valid;
bool take_frame_valid();

void complete_frame();
void deinit();

void profile_refresh_begin();
void profile_refresh_end();
}

#endif
