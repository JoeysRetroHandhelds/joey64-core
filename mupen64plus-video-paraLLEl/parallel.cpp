#include "rdp.hpp"
#include "parallel.h"
#include "Gfx #1.3.h"
#include "m64p_config.h"
#include "m64p_types.h"
#include <stdlib.h>
#include <string.h>
#include <boolean.h>

extern "C" {
extern bool libretro_swap_buffer;

void parallelChangeWindow(void)
{
}

void parallelReadScreen2(void *dest, int *width, int *height, int front)
{
}

void parallelDrawScreen(void)
{
}

void parallelGetDllInfo(PLUGIN_INFO *PluginInfo)
{
	PluginInfo->Version = 0x0001;
	PluginInfo->Type = 2;
	strcpy(PluginInfo->Name, "paraLLEl-RDP");
	PluginInfo->NormalMemory = true;
	PluginInfo->MemoryBswaped = true;
}

void parallelSetRenderingCallback(void (*callback)(int))
{
}

int parallelInitiateGFX(GFX_INFO Gfx_Info)
{
	return true;
}

void parallelMoveScreen(int xpos, int ypos)
{
}

void parallelProcessDList(void)
{
}

void parallelProcessRDPList(void)
{
	RDP::process_commands();
}

// commands from memory of the caller's, two words a pair (arMLEt's wide_jit.h)
extern "C" void parallel_feed_rdp(const uint32_t *words, unsigned pairs)
{
	RDP::feed_commands(words, pairs);
}

extern "C" int parallel_pending_commands(void)
{
	return RDP::pending_commands();
}

extern "C" int parallel_smart_on(void)
{
	return RDP::smart_on() ? 1 : 0;
}

extern "C" void parallel_smart_settle(void)
{
	RDP::smart_settle();
}

extern "C" void parallel_dma_guard(uint32_t addr, uint32_t len)
{
	RDP::dma_guard(addr, len);
}

extern "C" void parallel_read_guard(uint32_t addr, uint32_t len)
{
	RDP::read_guard(addr, len);
}

extern "C" void parallel_dma_guard_end(void)
{
	RDP::dma_guard_end();
}

extern "C" void parallel_ra_settle(void)
{
	RDP::ra_settle();
}

extern "C" void parallel_state_settle(void)
{
	RDP::state_settle();
}

// Joey64 dev (2026-11-21): the host's N64_HASH_RAM calls this first, so its hash doesn't race the RDP's
// copy-back (async parallel-RDP writes RDRAM on a worker as the GPU finishes).
extern "C" __attribute__((visibility("default"))) void joey64_rdp_settle(void)
{
	RDP::ra_settle();
}

extern "C" void parallel_set_hidden_frame(int av)
{
	RDP::set_hidden_frame(av);
}

extern "C" void parallel_drop_pending_commands(void)
{
	RDP::drop_pending_commands();
}

extern "C" int parallel_ra_prepare(unsigned slot)
{
	return RDP::ra_prepare(slot);
}

extern "C" void parallel_ra_state(int restore)
{
	RDP::ra_state(restore != 0);
}

// One of several kept states (libretro.c, kept_slot): slot 1 to RDP::RaSlots - 1; 0 is run-ahead's own.
extern "C" void parallel_ra_state_slot(int restore, unsigned slot)
{
	RDP::ra_state(restore != 0, slot);
}

// savestates_rdp_scissor: a savestate's two words for the game's last SetScissor (null at a load: a state without them)
extern "C" void parallel_state_scissor(uint32_t *words, int restore)
{
	if (restore)
		RDP::state_scissor_load(words);
	else
		RDP::state_scissor_save(words);
}

void parallelRomClosed(void)
{
}

int parallelRomOpen(void)
{
	RDP::reset_scissor();
	return parallel_init();
}

void parallelUpdateScreen(void)
{
	RDP::complete_frame();
	libretro_swap_buffer = true;
}

void parallelShowCFB(void)
{
	parallelUpdateScreen();
}

void parallelViStatusChanged(void)
{
}

void parallelViWidthChanged(void)
{
}

void parallelFBWrite(unsigned int addr, unsigned int size)
{
}

void parallelFBRead(unsigned int addr)
{
}

void parallelFBGetFrameBufferInfo(void *pinfo)
{
}

m64p_error parallelPluginGetVersion(m64p_plugin_type *PluginType, int *PluginVersion, int *APIVersion,
		const char **PluginNamePtr, int *Capabilities)
{
	/* set version info */
	if (PluginType != NULL)
		*PluginType = M64PLUGIN_GFX;

	if (PluginVersion != NULL)
		*PluginVersion = 0x016304;

	if (APIVersion != NULL)
		*APIVersion = 0x020100;

	if (PluginNamePtr != NULL)
		*PluginNamePtr = "paraLLEl-RDP";

	if (Capabilities != NULL)
		*Capabilities = 0;

	return M64ERR_SUCCESS;
}

void parallel_set_vulkan_interface(const struct retro_hw_render_interface_vulkan *vulkan)
{
	RDP::vulkan = vulkan;
}

bool parallel_init()
{
	return RDP::init();
}

void parallel_deinit()
{
	RDP::deinit();
	RDP::vulkan = nullptr;
}

unsigned parallel_frame_width()
{
	return RDP::width;
}

unsigned parallel_frame_height()
{
	return RDP::height;
}

bool parallel_frame_is_valid()
{
	return RDP::take_frame_valid();
}

void parallel_begin_frame()
{
	RDP::begin_frame();
}

void parallel_set_synchronous_rdp(bool enable)
{
	RDP::synchronous_wanted = enable;
	RDP::apply_synchronous();
}

void parallel_set_divot_filter(bool enable)
{
	RDP::divot_filter = enable;
}

void parallel_set_gamma_dither(bool enable)
{
	RDP::gamma_dither = enable;
}

void parallel_set_vi_aa(bool enable)
{
	RDP::vi_aa = enable;
}

void parallel_set_vi_scale(bool enable)
{
	RDP::vi_scale = enable;
}

void parallel_set_dither_filter(bool enable)
{
	RDP::dither_filter = enable;
}

void parallel_set_interlacing(bool enable)
{
	RDP::interlacing = enable;
}

void parallel_profile_video_refresh_begin(void)
{
	RDP::profile_refresh_begin();
}

void parallel_profile_video_refresh_end(void)
{
	RDP::profile_refresh_end();
}

void parallel_set_upscaling(unsigned factor, bool super_sampled_read_back)
{
	RDP::upscaling = factor;
	RDP::super_sampled_read_back = super_sampled_read_back;
}

// Joey64: the upscale in effect, for arMLEt's N64_WIDE 2D (point sampling stays crisp at 2x and up)
extern "C" unsigned joey64_rdp_upscaling(void)
{
	return RDP::drawn_upscaling() & 15u; // across
}
extern "C" unsigned joey64_rdp_upscaling_down(void)
{
	return RDP::Upscale(RDP::drawn_upscaling()).y;
}

void parallel_set_super_sampled_read_back_dither(bool enable)
{
	RDP::super_sampled_dither = enable;
}

void parallel_set_downscaling_steps(unsigned steps)
{
	RDP::downscaling_steps = steps;
}

void parallel_set_native_texture_lod(bool enable, bool automatic)
{
	RDP::native_texture_lod = enable || automatic;
	RDP::auto_texture_lod = automatic;
}

void parallel_set_native_tex_rect(bool enable)
{
	RDP::native_tex_rect = enable;
}

void parallel_set_overscan_crop(unsigned pixels)
{
	RDP::overscan = pixels;
}

void parallel_get_geometry(struct retro_game_geometry *geom)
{
	geom->base_width = 640;
	geom->base_height = 480;
	geom->max_width = geom->base_width * RDP::Upscale(RDP::upscaling).x;
	geom->max_height = geom->base_height * RDP::Upscale(RDP::upscaling).y;
	geom->aspect_ratio = 4.0f / 3.0f;
}
}
