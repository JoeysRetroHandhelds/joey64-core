/* Copyright (c) 2020 Themaister
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#define NOMINMAX
#include "rdp_renderer.hpp"
#include "auto_texture_lod.hpp"
#include "joey_adreno.hpp"
#include "one_compile.hpp"
#include "joey_gpu_note.hpp"
#include "rdp_window.hpp"
#include "../../joey/rg353p_native.hpp"
#include "../../joey/zstd/zstd.h"
#include "rdp_device.hpp"
#include "logging.hpp"
#include "bitops.hpp"
#include "luts.hpp"
#include "timer.hpp"
#include <limits>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__) || defined(__ANDROID__)
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef PARALLEL_RDP_SHADER_DIR
#include "global_managers.hpp"
#include "os_filesystem.hpp"
#else
#include "shaders/slangmosh.hpp"
#include "sm8250.hpp"
#include "shaders/slangmosh_texpack.hpp"
#endif

namespace RDP
{
// Joey64 paged upscaled RDRAM: page and header sizes, as shaders/joey_upscale_pages.h has them.
static constexpr uint32_t JoeyUpPage = 16384;
static constexpr uint32_t JoeyUpHeader = 4096;

bool joey_gpu_time_on(); // Joey64 N64_GPU_TIME (rdp_device.cpp)
extern std::atomic<uint64_t> joey_wait_total_ns;
extern std::atomic<uint64_t> joey_slot_wait_total_ns;
extern thread_local bool joey_emulation_thread;
extern std::atomic<uint32_t> joey_flush_why[5], joey_submit_why[5]; // ten ideas #1/#3 counters, defined at maintain_queues
// Joey64 DEV N64_TILEMEM_LOG=1 (2026-12-12): the CPU-side upper bounds the tile buffers must hold per pass
// (stream.max_shaded_tiles in total, and the same bound split per static raster state, the tile_work_list slice each
// state gets), so the buffers can be sized to what passes need instead of 32768 x scale^2 per state.
// Per-pass working state: the Renderer's joey_pass (rdp_renderer.hpp); the helpers below take it as their first argument.
#define joey_tm_last_tiles (joey_pass.tm_last_tiles)
#define joey_tm_state_bound (joey_pass.tm_state_bound)
static unsigned joey_tile_cap_div = 1;
// Tile fit (on with a divided cap since 2026-12-14, N64_TILE_FIT=0 the old scissor reserve): with a divided cap, a pass flushes only when the next primitive's own tile count
// would not fit (checked before it is added), not when a whole scissor's worth might not (THPS2 at 2x on the O3P:
// 9375 -> 10426 passes and -1.1% with the scissor reserve).
static bool joey_tile_fit = false;
static bool joey_tile_rows = false;
static unsigned joey_tm_peak_total, joey_tm_peak_state, joey_tm_peak_states, joey_tm_passes, joey_tm_tilefull;
static uint64_t joey_tm_sum_total;
static std::chrono::steady_clock::time_point joey_tm_last_log;
static int joey_tm_on = -1;
static bool joey_tilemem_log_on()
{
	if (joey_tm_on < 0)
	{
		const char *e = getenv("N64_TILEMEM_LOG");
		joey_tm_on = (e && *e == '1') ? 1 : 0;
	}
	return joey_tm_on == 1;
}
// Joey64 DEV N64_FLUSH_STATS=1 (2026-12-11, Tennis plan step 5 M1): which call ends each drawn render pass, with the pass's
// primitives, logged every 2000 drawn passes. Tags: 1 flush_and_signal, 2 flush_and_signal_all, 3 skip-upscaled change,
// 4 run-ahead save/restore, 5 colour framebuffer change (address/width/format), 6 depth framebuffer address change,
// 7-10 need_flush (triangles full, a state cache full, span setups full, shaded tiles full), 11 idle flush,
// 12 TMEM range load from memory the pass writes, 13 TMEM load from memory the pass writes, 14 TMEM instance cap, 0 other.
// Set and read on the renderer thread only.
#define joey_flush_tag (joey_pass.flush_tag)
#define joey_need_flush_why (joey_pass.need_flush_why)
static bool joey_flush_stats_on()
{
	static const bool on = getenv("N64_FLUSH_STATS") && getenv("N64_FLUSH_STATS")[0] == '1';
	return on;
}
static uint64_t joey_fs_count[15], joey_fs_prims[15], joey_fs_total;
static void joey_flush_stats_pass(JoeyPass &joey_pass, unsigned prims)
{
	int t = (joey_flush_tag >= 0 && joey_flush_tag < 15) ? joey_flush_tag : 0;
	joey_fs_count[t]++;
	joey_fs_prims[t] += prims;
	if (++joey_fs_total % 2000 == 0)
	{
		char buf[480];
		int n = snprintf(buf, sizeof(buf), "flush stats: %llu drawn passes; tag:passes/avg prims", (unsigned long long)joey_fs_total);
		for (int k = 0; k < 15 && n > 0 && n < (int)sizeof(buf); k++)
			if (joey_fs_count[k])
				n += snprintf(buf + n, sizeof(buf) - n, " %d:%llu/%.0f", k, (unsigned long long)joey_fs_count[k],
				              double(joey_fs_prims[k]) / double(joey_fs_count[k]));
		LOGI("%s\n", buf);
	}
}
// ... and only where the device takes timestamps, else each pass would log "not supported". Without hostQueryReset the
// query pool resets each query in the command buffer (ten ideas #8, 2026-12-05: Vulkan 1.1 Malis, PowerVR GE8300).
static bool joey_gpu_time_on(Vulkan::Device *dev)
{
	static const bool on = joey_gpu_time_on() && dev->get_gpu_properties().limits.timestampComputeAndGraphics;
	return on;
}
Renderer::Renderer(CommandProcessor &processor_)
	: processor(processor_)
{
	active_submissions = 0;
}

Renderer::~Renderer()
{
	// Drop what is still queued (pipelines built ahead), then stop the worker
	// before the counters it uses go away.
	pipeline_worker_stop.store(true, std::memory_order_release);
	for (auto &t : prebuild_threads)
		if (t.joinable())
			t.join();
	pipeline_worker.reset();
}

static void tag_texpack_bank(Vulkan::Device *device, const TexpackShaderBank *bank)
{
	if (bank)
	{
		device->tag_program(bank->ubershader, "texpack.ubershader");
		device->tag_program(bank->rasterizer, "texpack.rasterizer");
		device->tag_program(bank->ubershader_img, "texpack.ubershader_img");
		device->tag_program(bank->rasterizer_img, "texpack.rasterizer_img");
	}
}

void Renderer::set_texpack(const TexpackShaderBank *bank, Vulkan::BufferHandle texels,
                           Vulkan::LinearHostImageHandle image, bool image_programs_only)
{
	pack_image_programs_only = image_programs_only;
	tag_texpack_bank(device, bank);
	if (texpack_bank != bank || !(image || image_programs_only))
		typed_pack_image = typed_pack_blocks = nullptr;
	texpack_bank = bank;
	if (bank && (image || image_programs_only) && !typed_pack_image && pack_raster && texel_data)
		init_pack_image(*bank);
	// Replacement texture rasterizers require one 64-lane group per tile.
	if (half_tile_bank)
		shader_bank = bank ? stock_bank : half_tile_bank.get();
	texpack_texels = std::move(texels);
	texpack_image = std::move(image);
}

Vulkan::Program *Renderer::image_rasterizer() const
{
	return typed_pack_image ? typed_pack_image : texpack_bank->rasterizer_img;
}

// With a pack only the draws that can read a replaced tile take the pack's rasterizer: the others get the ordinary one, and
// passes that compare no depth leave its read out as without a pack. N64_RDP_PACK_PLAIN=0: every draw takes the pack's.
static bool pack_plain()
{
	static const bool on = [] { const char *e = getenv("N64_RDP_PACK_PLAIN"); return !(e && e[0] == '0'); }();
	return on;
}

// The tiles shading.h reads: the draw's own, the next one for a second texel, any of the eight with mip levels.
uint32_t Renderer::pack_tile_bits(const TriangleSetup &setup, const StaticRasterizationState &state) const
{
	const auto flags = state.flags;
	if ((flags & RASTERIZATION_FILL_BIT) ||
	    !(flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_USES_TEXEL0_BIT | RASTERIZATION_USES_TEXEL1_BIT |
	               RASTERIZATION_USES_PIPELINED_TEXEL1_BIT)))
		return 0;
	if (flags & RASTERIZATION_TEX_LOD_ENABLE_BIT)
	{
		for (auto &r : tile_replace)
			if (r.bits[3])
				return RASTERIZATION_DITHER_PACK_TILE_BIT;
		return 0;
	}

	const unsigned tile = setup.tile & 7;
	const bool first = tile_replace[tile].bits[3] != 0;
	const bool next = tile_replace[(tile + 1) & 7].bits[3] != 0;
	if (!first && !next)
		return 0;
	if (!typed_pack_image || (flags & (RASTERIZATION_USES_LOD_BIT | RASTERIZATION_COPY_BIT)))
		return RASTERIZATION_DITHER_PACK_TILE_BIT;

	// Match shading.h. A pipelined fetch advances the coordinates on the first tile.
	const bool pipe = flags & RASTERIZATION_USES_PIPELINED_TEXEL1_BIT;
	const bool rep0 = (flags & RASTERIZATION_USES_TEXEL0_BIT) && first;
	const bool rep1 = (pipe || (flags & RASTERIZATION_USES_TEXEL1_BIT)) &&
	                  !(flags & RASTERIZATION_CONVERT_ONE_BIT) && (pipe ? first : next);

	// Only this 1x image program can use bits 30 and 29 of constant 7. When the
	// format is known, omit the unused TMEM path from the specialized pipeline.
	uint32_t bits = RASTERIZATION_DITHER_PACK_TILE_BIT;
	if ((flags & RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT) && state.texture_fmt != uint32_t(TextureFormat::YUV))
		bits |= (rep0 ? 1u << 30 : 0u) | (rep1 ? 1u << 29 : 0u);
	return bits;
}

void Renderer::set_tile_replace(uint32_t tile, bool present, uint32_t offset, uint32_t size, uint32_t orig, bool mips)
{
	// Packed into the upper 20 bits of the tile's slo/shi/tlo/thi; layout in shaders/load_tile_info.h.
	if (memo_on) memo_dirty |= 1u << (tile & 7);
	auto &r = tile_replace[tile & 7];
	if (!present)
	{
		memset(&r, 0, sizeof(r));
		return;
	}
	const uint32_t w = (size & 0xffff) - 1, h = (size >> 16) - 1;
	const uint32_t ow = (orig & 0xffff) - 1, oh = (orig >> 16) - 1;
	r.bits[0] = (offset & 0xfffff) << 12;
	r.bits[1] = (((offset >> 20) & 0xff) | ((w & 0xfff) << 8)) << 12;
	r.bits[2] = ((h & 0xfff) | ((ow & 0xff) << 12)) << 12;
	r.bits[3] = (((ow >> 8) & 3) | ((oh & 0x3ff) << 2) | (1u << 12) | (mips ? 1u << 13 : 0u)) << 12;
}

void Renderer::set_shader_bank(const ShaderBank *bank)
{
	stock_bank = shader_bank = bank;
#ifndef PARALLEL_RDP_SHADER_DIR
	const auto &gpu = device->get_gpu_properties();
	ge8300 = gpu.vendorID == 0x1010 && strcmp(gpu.deviceName, "PowerVR Rogue GE8300") == 0;
	if (!ge8300 || caps.ubershader || debug_channel ||
	    !caps.supports_small_integer_arithmetic || caps.no_storage_8bit || caps.no_storage_16bit ||
	    caps.subgroup_depth_blend || ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8)
		return;

	// An 8x8 workgroup runs slowly on this GPU. Keep every tile and buffer stride
	// intact, and switch both consumers and the indirect dispatch dimensions together.
#include "../../joey/ge8300.inc"
	auto program = [&](Vulkan::Program *original, const uint32_t *code, size_t size) {
		auto layout = original->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
		return device->request_program(code, size, &layout);
	};
	if (caps.upscaling != 1 || caps.scale.any() || texpack_bank || getenv("N64_GE8300_FULL_TILE"))
	{
		auto *full = program(bank->rasterizer, ge8300_full_rasterizer, sizeof(ge8300_full_rasterizer));
		if (full)
		{
			full_tile_bank.reset(new ShaderBank(*bank));
			full_tile_bank->rasterizer = full;
			shader_bank = full_tile_bank.get();
			device->tag_program(full, "joey.ge8300.full_rasterizer");
		}
		return;
	}
	auto *r = program(bank->rasterizer, ge8300_rasterizer, sizeof(ge8300_rasterizer));
	auto *d = program(bank->depth_blend, ge8300_depth_blend, sizeof(ge8300_depth_blend));
	auto *c = program(bank->clear_indirect_buffer, ge8300_clear_indirect_buffer, sizeof(ge8300_clear_indirect_buffer));
	if (!r || !d || !c)
		return;
	// These shortcuts prepare and consume full 64-lane tiles, including rectangle setup.
	rg353_program = overlay_program = texel_program = lod_program = nullptr;
	half_tile_bank.reset(new ShaderBank(*bank));
	half_tile_bank->rasterizer = r;
	half_tile_bank->depth_blend = d;
	half_tile_bank->clear_indirect_buffer = c;
	shader_bank = half_tile_bank.get();
	device->tag_program(r, "joey.ge8300.rasterizer");
	device->tag_program(d, "joey.ge8300.depth_blend");
	device->tag_program(c, "joey.ge8300.clear_indirect_buffer");
	LOGI("GE8300: native raster and depth use 8x4 groups.\n");
#endif
}

// Dev N64_TILE_PACK_SLACK: 0 when unset or not a positive number (init and the bases read it the same way).
static uint32_t joey_pack_slack()
{
	static const uint32_t s = [] { const char *e = getenv("N64_TILE_PACK_SLACK"); const int v = e ? atoi(e) : 0; return v > 0 ? uint32_t(v) : 0u; }();
	return s;
}

// Joey64 (2026-12-12): a buffer the driver couldn't allocate (out of GPU memory at a big upscale: malisx2 at 8x on a
// 2 GB RG353P) is null; naming it crashed (SIGSEGV in Device::set_name from init_buffers). Now the renderer reports
// it isn't supported and the frontend tries the next smaller upscale.
static bool joey_named(Vulkan::Device &device, const Vulkan::BufferHandle &buffer, const char *name)
{
	if (!buffer)
	{
		LOGE("parallel-RDP: no GPU memory for %s.\n", name);
		return false;
	}
	device.set_name(*buffer, name);
	return true;
}

// The device's memory in bytes, 0 when it isn't known.
static uint64_t device_ram()
{
#if defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
	const long phys_pages = sysconf(_SC_PHYS_PAGES), page_size = sysconf(_SC_PAGESIZE);
	if (phys_pages > 0 && page_size > 0)
		return uint64_t(phys_pages) * uint64_t(page_size);
#endif
	return 0;
}

// How many render passes can be on their way to the GPU before the next one waits for the oldest (bind_stream_instance).
// Games that draw many small passes in a picture run out of 32 (Mario Tennis with four players on an Adreno 610 at 1x:
// 49.6 to 55.2 fps with 64, for 25 MB). Upscaled with 3 GB of memory or less it stays at 32.
// N64_RDP_PASS_SLOTS=<32 to 64> sets it; the staging readback ring is sized for 32, so nothing raises it there.
const char *Renderer::init_pass_slots(const RendererOptions &options)
{
	num_sync_states = Limits::NumSyncStates;
	if (incoherent.staging_readback)
		return " (staging readback)";
	const char *env = getenv("N64_RDP_PASS_SLOTS");
	if (env && *env)
	{
		num_sync_states = std::min(std::max(unsigned(strtoul(env, nullptr, 0)), Limits::NumSyncStates), Limits::MaxSyncStates);
		return " (N64_RDP_PASS_SLOTS)";
	}
	// A device sold with 3 GB reports less than that, one with 4 GB about 3.6 GB.
	const uint64_t ram = device_ram();
	if (options.upscaling.up() && ram && ram <= (uint64_t(3) << 30))
		return " (little memory)";
	num_sync_states = Limits::MaxSyncStates;
	return "";
}

bool Renderer::init_renderer(const RendererOptions &options)
{
	if (options.upscaling.samples() == 0)
		return false;
	if (!options.upscaling.up() && options.super_sampled_readback)
		return false;

	// Buffers are sized for it below, before init_caps.
	caps.no_storage_8bit = options.no_storage_8bit || options.no_storage_16bit;
	caps.no_storage_16bit = options.no_storage_16bit;

	caps.max_width = options.upscaling.x * Limits::MaxWidth;
	caps.max_height = options.upscaling.y * Limits::MaxHeight;
	caps.max_tiles_x = options.upscaling.x * ImplementationConstants::MaxTilesX;
	caps.max_tiles_y = options.upscaling.y * ImplementationConstants::MaxTilesY;
	caps.max_num_tile_instances = options.upscaling.samples() * Limits::MaxTileInstances;
	// Joey64 N64_TILE_CAP_DIV=<n> (2026-12-14, memory cuts): the per-tile shaded buffers (colour, depth, coverage,
	// shade alpha: 352 MB at 4x) and the tile work list are sized by this cap, worst case for every pass; 18 games at 4x
	// peaked at 34% of it (tilepk-rp5). Divided by n, never below one full grid of tiles; the flush then keeps room for
	// the tiles the current scissor allows (joey_tile_reserve) instead of a full grid, and a scissor change that wouldn't
	// fit flushes first (set_scissor_state).
	// Halved by default from 2x up (2026-12-14: 8 games x 2 rounds at 4x, speed within 1%, -176 MB); N64_TILE_CAP_DIV=1 is
	// the old cap. 1x keeps the full cap: THPS2 at 1x ran 2.5% slower halved (more cap flushes) for about 11 MB.
	{
		const char *e = getenv("N64_TILE_CAP_DIV");
		const unsigned div = e ? unsigned(std::max(1, atoi(e))) : (options.upscaling.up() ? 2u : 1u);
		const unsigned grid = caps.max_tiles_x * caps.max_tiles_y;
		if (div > 1)
		{
			// The second processor shares the game's tile settings. It can be
			// starting on another thread while the game is using them.
			if (!options.shaders_only && !processor.is_second())
			{
				joey_tile_cap_div = div;
				const char *f = getenv("N64_TILE_FIT");
				joey_tile_fit = !(f && f[0] == '0');
				// Full 2x with tile fit and supersampled readback. Set 0 for the box bound.
				const char *rows = getenv("N64_RDP_TILE_ROWS");
				joey_tile_rows = !(rows && rows[0] == '0');
			}
			caps.max_num_tile_instances = std::max(grid, caps.max_num_tile_instances / div);
			LOGI("tile cap: %u tile instances a pass (divided by %u, grid %u)%s.\n", caps.max_num_tile_instances, div, grid,
			     joey_tile_fit ? ", flush when the next primitive won't fit" : "");
		}
	}

	BuildParts *parts = options.shaders_only ? &build_parts : nullptr;
	std::atomic_uint *failed = options.shaders_only ? &pipelines_failed : nullptr;
#ifdef PARALLEL_RDP_SHADER_DIR
	pipeline_worker.reset(new WorkerThread<Vulkan::DeferredPipelineCompile, PipelineExecutor>(
			Granite::Global::create_thread_context(), { device, &pipelines_done, &pipeline_worker_stop, &pipeline_worker_may_idle, &cbef_early_key, parts, failed }));
#else
	pipeline_worker.reset(new WorkerThread<Vulkan::DeferredPipelineCompile, PipelineExecutor>(
			{ device, &pipelines_done, &pipeline_worker_stop, &pipeline_worker_may_idle, &cbef_early_key, parts, failed }));
#endif

#ifdef PARALLEL_RDP_SHADER_DIR
	if (!GRANITE_FILESYSTEM()->get_backend("rdp"))
		GRANITE_FILESYSTEM()->register_protocol("rdp", std::make_unique<Granite::OSFilesystem>(PARALLEL_RDP_SHADER_DIR));
	device->get_shader_manager().add_include_directory("builtin://shaders/inc");
#endif

	if (options.shaders_only)
	{
		init_pass_size(options);
		return (!options.upscaling.up() || init_internal_upscaling_factor(options)) && init_caps();
	}

	const char *slots_why = init_pass_slots(options);
	VkDeviceSize slot_bytes = 0;
	// Dev: N64_RDP_PASS_SLOTS_FAIL=<n>: slot number n gets no memory.
	const char *fail_env = getenv("N64_RDP_PASS_SLOTS_FAIL");
	const unsigned fail_at = fail_env ? unsigned(strtoul(fail_env, nullptr, 0)) : 0;
	for (unsigned i = 0; i < num_sync_states; i++)
	{
		const VkDeviceSize bytes = i + 1 == fail_at ? 0 : buffer_instances[i].init(*device);
		if (!bytes)
		{
			// No memory left. Past the fewest it needs it does without the extra ones, and gives those it got back for the
			// buffers still to come; short of them this renderer can't run.
			LOGW("Render pass slots: no memory for number %u of %u.\n", i + 1, num_sync_states);
			if (i < Limits::NumSyncStates)
				return false;
			while (i > Limits::NumSyncStates)
				buffer_instances[--i] = {};
			device->wait_idle(); // only then does their memory go back to the driver
			num_sync_states = Limits::NumSyncStates;
			slots_why = " (out of memory)";
			slot_bytes = 0;
			for (unsigned n = 0; n < num_sync_states; n++)
				slot_bytes += buffer_instances[n].bytes;
			break;
		}
		slot_bytes += bytes;
	}
	LOGI("Render pass slots: %u%s, %u KiB of buffers.\n", num_sync_states, slots_why, unsigned(slot_bytes / 1024));
	bind_stream_instance();

	if (const char *env = getenv("RDP_DEBUG"))
		debug_channel = strtoul(env, nullptr, 0) != 0;
	if (const char *env = getenv("RDP_DEBUG_X"))
		filter_debug_channel_x = strtol(env, nullptr, 0);
	if (const char *env = getenv("RDP_DEBUG_Y"))
		filter_debug_channel_y = strtol(env, nullptr, 0);

	{
		Vulkan::BufferCreateInfo info = {};
		info.size = Limits::MaxTMEMInstances * 0x1000;
		info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
		             (texel_data_wanted() ? VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT : 0);
		info.domain = Vulkan::BufferDomain::Device;
		info.misc = Vulkan::BUFFER_MISC_ZERO_INITIALIZE_BIT;
		tmem_instances = device->create_buffer(info);
		if (!joey_named(*device, tmem_instances, "tmem-instances")) return false;
		stream.tmem_upload_infos.reserve(Limits::MaxTMEMInstances);
	}

	{
		Vulkan::BufferCreateInfo info = {};
		info.size = options.upscaling.y * Limits::MaxSpanSetups * sizeof(SpanSetup);
		info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
		             (texel_data_wanted() ? VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT : 0);
		info.domain = Vulkan::BufferDomain::Device;
		info.misc = Vulkan::BUFFER_MISC_ZERO_INITIALIZE_BIT;
		span_setups = device->create_buffer(info);
		if (!joey_named(*device, span_setups, "span-setups")) return false;
	}

	init_blender_lut();
	init_pass_size(options);
	if (!init_buffers(options))
		return false;
	// The super-sampled write masks: a buffer of their own, bound at set 0 binding 9 of every depth_blend, ubershader and
	// SSAA resolve dispatch (1x too: the shaders declare it, so it is made here for every factor, before
	// init_internal_upscaling_factor, which 1x never calls), so the upscaled colour buffer fits a 128 MB storage buffer
	// range at 4x. They were the tail of the colour buffer, past that range on Adreno 6xx/7xx.
	if (!joey_write_mask)
	{
		Vulkan::BufferCreateInfo mask_info;
		mask_info.domain = Vulkan::BufferDomain::Device;
		mask_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		mask_info.misc = Vulkan::BUFFER_MISC_ZERO_INITIALIZE_BIT;
		mask_info.size = 2 * Limits::MaxWidth * Limits::MaxHeight / 8;
		joey_write_mask = device->create_buffer(mask_info);
		if (!joey_named(*device, joey_write_mask, "write-mask")) return false;
	}

	if (options.upscaling.up() && !init_internal_upscaling_factor(options))
		return false;
    if (!joey_rg353p_native(options.upscaling.larger()))
        return init_caps();
    if (!init_caps()) return false;
    if (caps.upscaling != 1) return true;
    memo_on = true;
    memo_dirty = 255;
    LOGI("RG353P native renderer active at 1x\n");
    rg353_init();
    lodGate = true;
    if (!lod_program && caps.upscaling == 1 &&
        !caps.ubershader && caps.supports_small_integer_arithmetic && !caps.no_storage_8bit && !caps.no_storage_16bit)
    {
        static const uint32_t code[] = {
#include "../../joey/lod.inc"
        };
        Vulkan::ResourceLayout layout = {};
        layout.sets[0].storage_buffer_mask = 0x1fff;
        layout.sets[1].storage_buffer_mask = 1;
        layout.sets[2].uniform_buffer_mask = 1;
        for (unsigned b = 0; b < 13; b++) layout.sets[0].array_size[b] = 1;
        layout.sets[1].array_size[0] = layout.sets[2].array_size[0] = 1;
        layout.spec_constant_mask = 0xff;
        lod_program = device->request_program(code, sizeof(code), &layout);
        if (lod_program) device->tag_program(lod_program, "joey.rg353.lod");
    }

    if (caps.upscaling == 1 && !wide_tmem)
    {
        static const uint32_t code[] = {
#include "../../joey/wide_tmem.inc"
        };
        Vulkan::ResourceLayout layout = {};
        layout.sets[0].storage_buffer_mask = 7;
        layout.sets[1].uniform_buffer_mask = 1;
        for (unsigned b = 0; b < 3; b++) layout.sets[0].array_size[b] = 1;
        layout.sets[1].array_size[0] = 1;
        layout.spec_constant_mask = 1;
        layout.push_constant_size = 4;
        wide_tmem = device->request_program(code, sizeof(code), &layout);
        if (wide_tmem) device->tag_program(wide_tmem, "joey.rg353.tmem");
    }

    {

    if (caps.upscaling == 1 && !rgba_tmem)
    {
        static const uint32_t code[] = {
#include "../../joey/rgba_tmem.inc"
        };
        Vulkan::ResourceLayout layout = {};
        layout.sets[0].storage_buffer_mask = 7;
        layout.sets[1].uniform_buffer_mask = 1;
        for (unsigned b = 0; b < 3; b++) layout.sets[0].array_size[b] = 1;
        layout.sets[1].array_size[0] = 1;
        layout.spec_constant_mask = 1;
        layout.push_constant_size = 4;
        rgba_tmem = device->request_program(code, sizeof(code), &layout);
        if (rgba_tmem) device->tag_program(rgba_tmem, "joey.rg353.rgba");
    }
    }

    rect_enabled = true;
    if (!texel_program && caps.upscaling == 1 &&
        !caps.ubershader && caps.supports_small_integer_arithmetic && !caps.no_storage_8bit && !caps.no_storage_16bit)
    {
        static const uint32_t code[] = {
#include "../../joey/texel.inc"
        };
        Vulkan::ResourceLayout layout = {};
        layout.sets[0].storage_buffer_mask = 0x1fff;
        layout.sets[1].storage_buffer_mask = 1;
        layout.sets[2].uniform_buffer_mask = 1;
        for (unsigned b = 0; b < 13; b++) layout.sets[0].array_size[b] = 1;
        layout.sets[1].array_size[0] = layout.sets[2].array_size[0] = 1;
        layout.spec_constant_mask = 0xff;
        texel_program = device->request_program(code, sizeof(code), &layout);
        if (texel_program) device->tag_program(texel_program, "joey.rg353.rect");
    }

    rg353_bin_init();
    overlay_init();
    return true;
}

void Renderer::set_device(Vulkan::Device *device_)
{
	device = device_;
}

void Renderer::set_validation_interface(ValidationInterface *iface)
{
	validation_iface = iface;
}

bool Renderer::init_caps()
{
	auto &features = device->get_device_features();

	if (const char *timestamp = getenv("PARALLEL_RDP_BENCH"))
	{
		caps.timestamp = strtol(timestamp, nullptr, 0);
		LOGI("Enabling timestamps = %d\n", caps.timestamp);
	}

	if (const char *ubershader = getenv("PARALLEL_RDP_UBERSHADER"))
	{
		caps.ubershader = strtol(ubershader, nullptr, 0) > 0;
		LOGI("Overriding ubershader = %d\n", int(caps.ubershader));
	}

	if (const char *force_sync = getenv("PARALLEL_RDP_FORCE_SYNC_SHADER"))
	{
		caps.force_sync = strtol(force_sync, nullptr, 0) > 0;
		LOGI("Overriding force sync shader = %d\n", int(caps.force_sync));
	}

	bool allow_subgroup = true;
	if (const char *subgroup = getenv("PARALLEL_RDP_SUBGROUP"))
	{
		allow_subgroup = strtol(subgroup, nullptr, 0) > 0;
		LOGI("Allow subgroups = %d\n", int(allow_subgroup));
	}
	else
	{
		// AIR X Pro: the proprietary compiler crashes in libllvm-qgl when
		// building a 2x pipeline at startup (Killer Instinct Gold). The RP5
		// driver (0x802ea000) and Turnip on the same GPU do not need this.
		const auto &gpu = device->get_gpu_properties();
		if (features.driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR &&
		    gpu.driverVersion == 0x8030d000 && strcmp(gpu.deviceName, "Adreno (TM) 650") == 0 &&
		    caps.scale.x == 2 && caps.scale.y == 2)
		{
			allow_subgroup = false;
			LOGI("Adreno 650 driver 0x8030d000: avoiding subgroup shaders at 2x.\n");
		}
	}

	bool allow_small_types = true;
	bool forces_small_types = false;
	if (const char *small_type = getenv("PARALLEL_RDP_SMALL_TYPES"))
	{
		allow_small_types = strtol(small_type, nullptr, 0) > 0;
		forces_small_types = true;
		LOGI("Allow small types = %d.\n", int(allow_small_types));
	}

	if (caps.no_storage_16bit)
		LOGI("16-bit storage for SSBOs is not used, falling back to 32-bit storage.\n");
	else if (!features.vk11_features.storageBuffer16BitAccess)
	{
		LOGE("16-bit storage for SSBOs is not supported! This is a minimum requirement for paraLLEl-RDP.\n");
		return false;
	}

	if (caps.no_storage_8bit)
	{
		LOGI("8-bit storage for SSBOs is not used, falling back to 16/32-bit storage.\n");
		allow_small_types = false;
		forces_small_types = true;
	}
	else if (!features.vk12_features.storageBuffer8BitAccess)
	{
		LOGE("8-bit storage for SSBOs is not supported! This is a minimum requirement for paraLLEl-RDP.\n");
		return false;
	}

	// Driver workarounds here for 8/16-bit integer support.
	if (features.supports_driver_properties && !forces_small_types)
	{
		if (features.driver_id == VK_DRIVER_ID_AMD_PROPRIETARY_KHR)
		{
			LOGW("Current proprietary AMD driver is known to be buggy with 8/16-bit integer arithmetic, disabling support for time being.\n");
			allow_small_types = false;
		}
		else if (features.driver_id == VK_DRIVER_ID_AMD_OPEN_SOURCE_KHR ||
		         features.driver_id == VK_DRIVER_ID_MESA_RADV_KHR)
		{
			LOGW("Current open-source AMD drivers are known to be slightly faster without 8/16-bit integer arithmetic.\n");
			allow_small_types = false;
		}
		else if (features.driver_id == VK_DRIVER_ID_NVIDIA_PROPRIETARY_KHR)
		{
			LOGW("Current NVIDIA driver is known to be slightly faster without 8/16-bit integer arithmetic.\n");
			allow_small_types = false;
		}
		else if (features.driver_id == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS_KHR)
		{
			LOGW("Current proprietary Intel Windows driver is tested to perform much better without 8/16-bit integer support.\n");
			allow_small_types = false;
		}
		else if (features.driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR)
		{
			LOGW("Current proprietary Qcom driver is known to be buggy with 8/16-bit integer arithmetic, disabling support for time being.\n");
			allow_small_types = false;
		}

		// Intel ANV *must* use small integer arithmetic, or it doesn't pass test suite.
	}

	if (!allow_small_types)
	{
		caps.supports_small_integer_arithmetic = false;
	}
	else if (features.enabled_features.shaderInt16 && features.vk12_features.shaderInt8)
	{
		LOGI("Enabling 8 and 16-bit integer arithmetic support for more efficient shaders!\n");
		caps.supports_small_integer_arithmetic = true;
	}
	else
	{
		LOGW("Device does not support 8 and 16-bit integer arithmetic support. Falling back to 32-bit arithmetic everywhere.\n");
		caps.supports_small_integer_arithmetic = false;
	}

	uint32_t subgroup_size = features.vk11_props.subgroupSize;

	const VkSubgroupFeatureFlags required =
			VK_SUBGROUP_FEATURE_BALLOT_BIT |
			VK_SUBGROUP_FEATURE_BASIC_BIT |
			VK_SUBGROUP_FEATURE_VOTE_BIT |
			VK_SUBGROUP_FEATURE_ARITHMETIC_BIT;

	caps.subgroup_tile_binning =
			allow_subgroup &&
			(features.vk11_props.subgroupSupportedOperations & required) == required &&
			(features.vk11_props.subgroupSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0 &&
			can_support_minimum_subgroup_size(32) && subgroup_size <= 64;

	caps.subgroup_depth_blend =
			caps.super_sample_readback &&
			allow_subgroup &&
			(features.vk11_props.subgroupSupportedOperations & required) == required &&
			(features.vk11_props.subgroupSupportedOperations & VK_SHADER_STAGE_COMPUTE_BIT) != 0;

	// Qualcomm's Adreno 830 driver draws edges wrong with the merged write marks of the general blender (one state
	// group of five states, 1.7% of a 4x picture). The fixed programs merge them right.
	subgroup_merge = caps.subgroup_depth_blend;
	if (features.driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR &&
	    joey_adreno_model(device->get_gpu_properties().deviceName) == 830)
		caps.subgroup_depth_blend = false;

	return true;
}

int Renderer::resolve_shader_define(const char *name, const char *define) const
{
	if (strcmp(define, "DEBUG_ENABLE") == 0)
		return int(debug_channel);
	else if (strcmp(define, "UBERSHADER") == 0)
		return int(caps.ubershader);
	else if (strcmp(define, "SMALL_TYPES") == 0)
		return int(caps.supports_small_integer_arithmetic);
	else if (strcmp(define, "NO_STORAGE_8BIT") == 0)
		return int(caps.no_storage_8bit);
	else if (strcmp(define, "NO_STORAGE_16BIT") == 0)
		return int(caps.no_storage_16bit);
	else if (strcmp(define, "SUBGROUP") == 0)
	{
		if (strcmp(name, "tile_binning_combined") == 0)
			return int(caps.subgroup_tile_binning);
		else if (strcmp(name, "depth_blend") == 0 || strcmp(name, "ubershader") == 0)
			return int(caps.subgroup_depth_blend);
		else
			return 0;
	}
	else
		return 0;
}

// N64_RDP_TILE_COVER_SLOW_AT=<factors> as N64_RDP_LEAN_AT: at these scales the tile cover works for a processor that is slow
// beside its GPU: passes don't end early while the GPU is idle, the hide list rests below 25 jobs per 100 primitives, and
// a frame's passes that had nothing to leave out aren't looked at for 16 frames. The three switches of their own still count.
static const char *cover_slow_env(const char *name, const char *value, unsigned x, unsigned y)
{
	const char *own = getenv(name), *at = getenv("N64_RDP_TILE_COVER_SLOW_AT");
	return own ? own : at && *at && joey_scale_listed(at, x, y) ? value : nullptr;
}

// Joey64 (ten ideas #3): primitives a render pass takes before a forced flush, by the scale drawn at (joey/pass_size.h):
// N64_RDP_MAX_PRIMS=<n> (a multiple of 32, at most Limits::MaxPrimitives; 256, upstream's, unless set), or 992 with the lean
// binning at the scales in N64_RDP_LEAN_AT. The app sets both by GPU (GpuRules). Before init_buffers, which sizes by it.
void Renderer::init_pass_size(const RendererOptions &options)
{
	const char *at = getenv("N64_RDP_LEAN_AT"), *hide_env = getenv("N64_RDP_TILE_HIDE");
	const bool can_lean = !caps.ubershader && hide_env && atoi(hide_env) >= 1 &&
	                      ImplementationConstants::TileWidth == 8 && ImplementationConstants::TileHeight == 8;
	pass_size = joey_pass_size(at, getenv("N64_RDP_MAX_PRIMS"), getenv("N64_RDP_LEAN_BIN"),
	                           cover_slow_env("N64_RDP_IDLE_PRIMS", "0", options.upscaling.x, options.upscaling.y),
	                           getenv("N64_RDP_TIGHT_BIN"), options.upscaling.x, options.upscaling.y, Limits::MaxPrimitives, can_lean);
	LOGI("parallel-RDP: %u primitives a pass at %ux%u%s%s\n", pass_size.prims, options.upscaling.x, options.upscaling.y,
	     at && *at ? ", N64_RDP_LEAN_AT=" : "", at && *at ? at : "");
	if (pass_size.lean && !pass_size.idle)
		LOGI("parallel-RDP: a pass doesn't end early while the GPU is idle\n");
	if (pass_size.idle)
		LOGI("parallel-RDP: a pass ends at %u primitives while the GPU is idle\n", pass_size.idle);
	if (pass_size.tight)
		LOGI("parallel-RDP: tight tile word spacing (N64_RDP_TIGHT_BIN)\n");
}

// Joey64 (2026-12-11): span setups a pass takes before a forced flush. Upstream's 32K for passes of up to 512 primitives
// (unchanged behaviour at 256 and 512); the whole buffer (Limits::MaxSpanSetups, 64K) above that, so a 992-primitive pass
// ends on the triangle count rather than the span buffer.
unsigned Renderer::max_span_setups() const
{
	return pass_size.prims > 512 ? Limits::MaxSpanSetups : std::min(Limits::MaxSpanSetups, 32u * 1024u);
}

bool Renderer::init_buffers(const RendererOptions &options)
{
	Vulkan::BufferCreateInfo info = {};
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	info.domain = Vulkan::BufferDomain::Device;
	info.misc = Vulkan::BUFFER_MISC_ZERO_INITIALIZE_BIT;

	static_assert((Limits::MaxPrimitives % 32) == 0, "MaxPrimitives must be divisble by 32.");
	static_assert(Limits::MaxPrimitives < (32 * 32), "MaxPrimitives must be less than 1024 (group_mask shifts by the group count).");

	info.size = sizeof(uint32_t) *
	            (pass_size.prims / 32) *
	            (caps.max_width / ImplementationConstants::TileWidth) *
	            (caps.max_height / ImplementationConstants::TileHeight);

	tile_binning_buffer = device->create_buffer(info);
	if (!joey_named(*device, tile_binning_buffer, "tile-binning-buffer")) return false;

	info.size = sizeof(uint32_t) *
	            (caps.max_width / ImplementationConstants::TileWidth) *
	            (caps.max_height / ImplementationConstants::TileHeight);

	tile_binning_buffer_coarse = device->create_buffer(info);
	if (!joey_named(*device, tile_binning_buffer_coarse, "tile-binning-buffer-coarse")) return false;

	if (!caps.ubershader)
	{
		info.size = sizeof(uint32_t) *
		            (pass_size.prims / 32) *
		            (caps.max_width / ImplementationConstants::TileWidth) *
		            (caps.max_height / ImplementationConstants::TileHeight);

		per_tile_offsets = device->create_buffer(info);
		if (!joey_named(*device, per_tile_offsets, "per-tile-offsets")) return false;

		{
			const char *e = getenv("N64_TILE_PACK");
			joey_work_packed = !(e && *e == '0');
			const VkDeviceSize a = device->get_gpu_properties().limits.minStorageBufferOffsetAlignment;
			joey_work_align = uint32_t(std::max<VkDeviceSize>(1, (a + sizeof(TileRasterWork) - 1) / sizeof(TileRasterWork)));
		}
		if (joey_work_packed)
		{
			// Dev N64_TILE_PACK_SLACK=<n> (n >= 1): room for n times each state's bound plus 64 (joey_write_work_bases).
			const VkDeviceSize s = joey_pack_slack();
			// With slack an empty state still takes s * 1 + 64 entries (its bound is at least 1), so the n states add up to
			// s * (bound + n) + n * (align + 64): sized for that, the clamp never cuts a state short (was s * bound).
			const VkDeviceSize n = Limits::MaxStaticRasterizationStates;
			info.size = sizeof(TileRasterWork) * (s ? s * (caps.max_num_tile_instances + n) + n * (joey_work_align + 64)
			                                        : caps.max_num_tile_instances + n * joey_work_align);
		}
		else
			info.size = sizeof(TileRasterWork) * Limits::MaxStaticRasterizationStates * caps.max_num_tile_instances;
		LOGI("tile work list: %s, %.1f MB, bases uniform%s\n", joey_work_packed ? "packed" : "64 full slices", double(info.size) / (1024.0 * 1024.0),
		     getenv("N64_BASES_XFER") && getenv("N64_BASES_XFER")[0] == '1' ? " + old transfer" : "");
		tile_work_list = device->create_buffer(info);
		if (!joey_named(*device, tile_work_list, "tile-work-list")) return false;

		// The dispatch entries and, after them, each state's start in the tile work list (.x; joey_write_work_bases;
		// entry 0's .w is the binning's instance counter). Made here so a failed allocation is a failed init, not a
		// crash on the first frame; ensure_command_buffer clears it once.
		Vulkan::BufferCreateInfo indirect_info = {};
		indirect_info.size = 2 * 4 * sizeof(uint32_t) * Limits::MaxStaticRasterizationStates;
		indirect_info.domain = Vulkan::BufferDomain::Device;
		indirect_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		indirect_dispatch_buffer = device->create_buffer(indirect_info);
		joey_indirect_cleared = false;
		if (!joey_named(*device, indirect_dispatch_buffer, "indirect-dispatch-buffer")) return false;

		info.size = sizeof(uint32_t) *
		            caps.max_num_tile_instances *
		            ImplementationConstants::TileWidth *
		            ImplementationConstants::TileHeight;
		per_tile_shaded_color = device->create_buffer(info);
		if (!joey_named(*device, per_tile_shaded_color, "per-tile-shaded-color")) return false;
		per_tile_shaded_depth = device->create_buffer(info);
		if (!joey_named(*device, per_tile_shaded_depth, "per-tile-shaded-depth")) return false;

		info.size = sizeof(uint8_t) *
		            caps.max_num_tile_instances *
		            ImplementationConstants::TileWidth *
		            ImplementationConstants::TileHeight;
		per_tile_shaded_shaded_alpha = device->create_buffer(info);
		// Without 8-bit storage, coverage and shade alpha share one 16-bit
		// element in the coverage buffer (rasterizer.comp).
		if (caps.no_storage_16bit)
			info.size *= sizeof(uint32_t);
		else if (caps.no_storage_8bit)
			info.size *= sizeof(uint16_t);
		per_tile_shaded_coverage = device->create_buffer(info);
		if (!joey_named(*device, per_tile_shaded_coverage, "per-tile-shaded-coverage")) return false;
		if (!joey_named(*device, per_tile_shaded_shaded_alpha, "per-tile-shaded-shaded-alpha")) return false;
	}
	return true;
}

void Renderer::init_blender_lut()
{
	Vulkan::BufferCreateInfo info = {};
	info.size = sizeof(blender_lut);
	info.domain = Vulkan::BufferDomain::Device;
	info.usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;

	blender_divider_lut_buffer = device->create_buffer(info, blender_lut);
	device->set_name(*blender_divider_lut_buffer, "blender-divider-lut-buffer");

	Vulkan::BufferViewCreateInfo view = {};
	view.buffer = blender_divider_lut_buffer.get();
	view.format = VK_FORMAT_R8_UINT;
	view.range = info.size;
	blender_divider_buffer = device->create_buffer_view(view);
}

void Renderer::message(const std::string &tag, uint32_t code, uint32_t x, uint32_t y, uint32_t, uint32_t num_words,
                       const Vulkan::DebugChannelInterface::Word *words)
{
	if (filter_debug_channel_x >= 0 && x != uint32_t(filter_debug_channel_x))
		return;
	if (filter_debug_channel_y >= 0 && y != uint32_t(filter_debug_channel_y))
		return;

	enum Code
	{
		ASSERT_EQUAL = 0,
		ASSERT_NOT_EQUAL = 1,
		ASSERT_LESS_THAN = 2,
		ASSERT_LESS_THAN_EQUAL = 3,
		GENERIC = 4,
		HEX = 5
	};

	switch (Code(code))
	{
	case ASSERT_EQUAL:
		LOGE("ASSERT TRIPPED FOR (%u, %u), line %d, %d == %d failed.\n",
		     x, y, words[0].s32, words[1].s32, words[2].s32);
		break;

	case ASSERT_NOT_EQUAL:
		LOGE("ASSERT TRIPPED FOR (%u, %u), line %d, %d != %d failed.\n",
		     x, y, words[0].s32, words[1].s32, words[2].s32);
		break;

	case ASSERT_LESS_THAN:
		LOGE("ASSERT TRIPPED FOR (%u, %u), line %d, %d < %d failed.\n",
		     x, y, words[0].s32, words[1].s32, words[2].s32);
		break;

	case ASSERT_LESS_THAN_EQUAL:
		LOGE("ASSERT TRIPPED FOR (%u, %u), line %d, %d <= %d failed.\n",
		     x, y, words[0].s32, words[1].s32, words[2].s32);
		break;

	case GENERIC:
		switch (num_words)
		{
		case 1:
			LOGI("(%u, %u), line %d.\n", x, y, words[0].s32);
			break;

		case 2:
			LOGI("(%u, %u), line %d: (%d).\n", x, y, words[0].s32, words[1].s32);
			break;

		case 3:
			LOGI("(%u, %u), line %d: (%d, %d).\n", x, y, words[0].s32, words[1].s32, words[2].s32);
			break;

		case 4:
			LOGI("(%u, %u), line %d: (%d, %d, %d).\n", x, y,
					words[0].s32, words[1].s32, words[2].s32, words[3].s32);
			break;

		default:
			LOGE("Unknown number of generic parameters: %u\n", num_words);
			break;
		}
		break;

	case HEX:
		switch (num_words)
		{
		case 1:
			LOGI("(%u, %u), line %d.\n", x, y, words[0].s32);
			break;

		case 2:
			LOGI("(%u, %u), line %d: (0x%x).\n", x, y, words[0].s32, words[1].s32);
			break;

		case 3:
			LOGI("(%u, %u), line %d: (0x%x, 0x%x).\n", x, y, words[0].s32, words[1].s32, words[2].s32);
			break;

		case 4:
			LOGI("(%u, %u), line %d: (0x%x, 0x%x, 0x%x).\n", x, y,
			     words[0].s32, words[1].s32, words[2].s32, words[3].s32);
			break;

		default:
			LOGE("Unknown number of generic parameters: %u\n", num_words);
			break;
		}
		break;

	default:
		LOGE("Unexpected message code: %u\n", code);
		break;
	}
}

// False when the device has no memory left for one of them.
bool Renderer::RenderBuffers::init(Vulkan::Device &device, Vulkan::BufferDomain domain,
                                   RenderBuffers *borrow)
{
	triangle_setup = create_buffer(device, domain,
	                               sizeof(TriangleSetup) * Limits::MaxPrimitives,
	                               borrow ? &borrow->triangle_setup : nullptr);
	if (!triangle_setup.buffer)
		return false;
	device.set_name(*triangle_setup.buffer, "triangle-setup");

	attribute_setup = create_buffer(device, domain,
	                                sizeof(AttributeSetup) * Limits::MaxPrimitives,
	                                borrow ? &borrow->attribute_setup: nullptr);
	if (!attribute_setup.buffer)
		return false;
	device.set_name(*attribute_setup.buffer, "attribute-setup");

	derived_setup = create_buffer(device, domain,
	                              sizeof(DerivedSetup) * Limits::MaxPrimitives,
	                              borrow ? &borrow->derived_setup : nullptr);
	if (!derived_setup.buffer)
		return false;
	device.set_name(*derived_setup.buffer, "derived-setup");

	scissor_setup = create_buffer(device, domain,
	                              sizeof(ScissorState) * Limits::MaxPrimitives,
	                              borrow ? &borrow->scissor_setup : nullptr);
	if (!scissor_setup.buffer)
		return false;
	device.set_name(*scissor_setup.buffer, "scissor-state");

	static_raster_state = create_buffer(device, domain,
	                                    sizeof(StaticRasterizationState) * Limits::MaxStaticRasterizationStates,
	                                    borrow ? &borrow->static_raster_state : nullptr);
	if (!static_raster_state.buffer)
		return false;
	device.set_name(*static_raster_state.buffer, "static-raster-state");

	depth_blend_state = create_buffer(device, domain,
	                                  sizeof(DepthBlendState) * Limits::MaxDepthBlendStates,
	                                  borrow ? &borrow->depth_blend_state : nullptr);
	if (!depth_blend_state.buffer)
		return false;
	device.set_name(*depth_blend_state.buffer, "depth-blend-state");

	tile_info_state = create_buffer(device, domain,
	                                sizeof(TileInfo) * Limits::MaxTileInfoStates,
	                                borrow ? &borrow->tile_info_state : nullptr);
	if (!tile_info_state.buffer)
		return false;
	device.set_name(*tile_info_state.buffer, "tile-info-state");

	state_indices = create_buffer(device, domain,
	                              sizeof(InstanceIndices) * Limits::MaxPrimitives,
	                              borrow ? &borrow->state_indices : nullptr);
	if (!state_indices.buffer)
		return false;
	device.set_name(*state_indices.buffer, "state-indices");

	span_info_offsets = create_buffer(device, domain,
	                                  sizeof(SpanInfoOffsets) * Limits::MaxPrimitives,
	                                  borrow ? &borrow->span_info_offsets : nullptr);
	if (!span_info_offsets.buffer)
		return false;
	device.set_name(*span_info_offsets.buffer, "span-info-offsets");

	span_info_jobs = create_buffer(device, domain,
	                               sizeof(SpanInterpolationJob) * Limits::MaxSpanSetups,
	                               borrow ? &borrow->span_info_jobs : nullptr);
	if (!span_info_jobs.buffer)
		return false;
	device.set_name(*span_info_jobs.buffer, "span-info-jobs");

	if (!borrow)
	{
		Vulkan::BufferViewCreateInfo info = {};
		info.buffer = span_info_jobs.buffer.get();
		info.format = VK_FORMAT_R16G16B16A16_UINT;
		info.range = span_info_jobs.buffer->get_create_info().size;
		span_info_jobs_view = device.create_buffer_view(info);
		if (!span_info_jobs_view)
			return false;
	}
	return true;
}

Renderer::MappedBuffer Renderer::RenderBuffers::create_buffer(
		Vulkan::Device &device, Vulkan::BufferDomain domain, VkDeviceSize size,
		Renderer::MappedBuffer *borrow)
{
	Vulkan::BufferCreateInfo info = {};
	info.domain = domain;

	if (domain == Vulkan::BufferDomain::Device || domain == Vulkan::BufferDomain::LinkedDeviceHostPreferDevice)
	{
		info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
		             VK_BUFFER_USAGE_TRANSFER_DST_BIT |
		             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
		             VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
	}
	else if (borrow && borrow->is_host)
	{
		return *borrow;
	}
	else
	{
		info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	}

	info.size = size;
	Renderer::MappedBuffer buffer;
	buffer.buffer = device.create_buffer(info);
	buffer.is_host = buffer.buffer && device.map_host_buffer(*buffer.buffer, 0) != nullptr;
	return buffer;
}

bool Renderer::texel_data_wanted()
{
	static const bool on = [] { const char *e = getenv("N64_RDP_TEXEL_DATA"); return e && e[0] == '1'; }();
	return on;
}

bool Renderer::init_texel_data()
{
	texel_data = false;
	const bool shaders_only = !span_setups; // no buffers to view: the answer alone
	// Above native only with N64_RDP_TEXEL_DATA_UP=1 (dev, 2026-12-22): the native pass and the upscaled passes that keep
	// the bank's rasterizer; the grouped upscaled ones (init_snap) keep storage buffers.
	const char *up = getenv("N64_RDP_TEXEL_DATA_UP");
	if (caps.upscaling != 1 && !(up && up[0] == '1'))
		return false;
	if (shaders_only)
		return texel_data = true;
	bool ok = true;
	const VkDeviceSize most = device->get_gpu_properties().limits.maxTexelBufferElements;
	auto view = [&](const Vulkan::BufferHandle &buffer, VkFormat format) {
		if (buffer->get_create_info().size / (format == VK_FORMAT_R16_UINT ? 2 : 16) > most)
			ok = false;
		Vulkan::BufferViewCreateInfo info = {};
		info.buffer = buffer.get();
		info.format = format;
		info.range = buffer->get_create_info().size;
		auto v = device->create_buffer_view(info);
		ok = ok && v;
		return v;
	};
	for (unsigned i = 0; i < num_sync_states; i++)
	{
		auto &b = buffer_instances[i];
		b.gpu.texel_triangle = view(b.gpu.triangle_setup.buffer, VK_FORMAT_R32G32B32A32_UINT);
		b.gpu.texel_attribute = view(b.gpu.attribute_setup.buffer, VK_FORMAT_R32G32B32A32_SINT);
		b.gpu.texel_derived = view(b.gpu.derived_setup.buffer, VK_FORMAT_R32G32B32A32_UINT);
		b.gpu.texel_offsets = view(b.gpu.span_info_offsets.buffer, VK_FORMAT_R32G32B32A32_SINT);
		b.gpu.texel_tile = view(b.gpu.tile_info_state.buffer, VK_FORMAT_R32G32B32A32_UINT);
	}
	texel_spans = view(span_setups, VK_FORMAT_R32G32B32A32_SINT);
	texel_tmem_instances = view(tmem_instances, VK_FORMAT_R16_UINT);
	Vulkan::BufferViewCreateInfo info = {};
	info.buffer = tmem;
	info.format = VK_FORMAT_R16_UINT;
	info.range = tmem->get_create_info().size;
	texel_tmem = device->create_buffer_view(info);
	texel_data = ok && texel_tmem;
	return texel_data;
}

VkDeviceSize Renderer::RenderBuffersUpdater::init(Vulkan::Device &device)
{
	if (!gpu.init(device, Vulkan::BufferDomain::LinkedDeviceHostPreferDevice, nullptr) ||
	    !cpu.init(device, Vulkan::BufferDomain::Host, &gpu))
	{
		cpu = {};
		gpu = {};
		return 0;
	}

	bytes = 0;
	auto add = [&](const MappedBuffer &g, const MappedBuffer &c) {
		bytes += g.buffer->get_create_info().size;
		if (c.buffer.get() != g.buffer.get())
			bytes += c.buffer->get_create_info().size;
	};
	add(gpu.triangle_setup, cpu.triangle_setup);
	add(gpu.attribute_setup, cpu.attribute_setup);
	add(gpu.derived_setup, cpu.derived_setup);
	add(gpu.scissor_setup, cpu.scissor_setup);
	add(gpu.static_raster_state, cpu.static_raster_state);
	add(gpu.depth_blend_state, cpu.depth_blend_state);
	add(gpu.tile_info_state, cpu.tile_info_state);
	add(gpu.state_indices, cpu.state_indices);
	add(gpu.span_info_offsets, cpu.span_info_offsets);
	add(gpu.span_info_jobs, cpu.span_info_jobs);
	return bytes;
}

bool Renderer::init_internal_upscaling_factor(const RendererOptions &options)
{
	const unsigned factor = options.upscaling.larger();
	if (!device || !rdram || !hidden_rdram)
	{
		LOGE("Renderer is not initialized.\n");
		return false;
	}

	caps.upscaling = factor;
	caps.scale = options.upscaling;
	use_planes = factor > 1 && !caps.scale.any() && use_sample_planes(device->get_gpu_properties().deviceName);
	caps.super_sample_readback = options.super_sampled_readback;
	caps.super_sample_readback_dither = options.super_sampled_readback_dither;
	joey_up_retry = 0;
	joey_up_cooldown = 0;
	joey_up_refilled = false;
	// Dev: refuse the first N growth allocations, leaving startup allocations alone.
	const char *fail = getenv("N64_UPSCALE_FAIL_GROW");
	joey_up_test_failures = fail ? unsigned(std::max(0, atoi(fail))) : 0;

	if (factor == 1)
	{
		upscaling_multisampled_hidden_rdram.reset();
		upscaling_reference_rdram.reset();
		upscaling_multisampled_rdram.reset();
		joey_up_header.clear();
		joey_up_pages = joey_up_cap = joey_up_used = 0;
		joey_up_dirty = false;
		joey_up_flat = false;
		return true;
	}

	Vulkan::BufferCreateInfo info;
	info.domain = Vulkan::BufferDomain::Device;
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	info.misc = Vulkan::BUFFER_MISC_ZERO_INITIALIZE_BIT;

	info.size = rdram_size;
	if (!options.shaders_only)
	{
		upscaling_reference_rdram = device->create_buffer(info);
		if (!joey_named(*device, upscaling_reference_rdram, "reference-rdram")) return false;
	}

	// Paged (joey_upscale_pages.h): the colour and hidden buffers start with a pool of slots and grow as passes write
	// new RDRAM pages (joey_upscale_map / joey_upscale_flush).
	const unsigned samples = caps.scale.samples();
	joey_up_hidden_entry = uint32_t(hidden_rdram->get_create_info().size / (rdram_size / 2));
	joey_up_pages = uint32_t(rdram_size / JoeyUpPage);
	const VkDeviceSize range = device->get_gpu_properties().limits.maxStorageBufferRange;
	{
		const VkDeviceSize by_color = range > JoeyUpHeader ?
		                              (range - JoeyUpHeader) / (VkDeviceSize(samples) * JoeyUpPage) : 1;
		const VkDeviceSize by_hidden = range / joey_up_hidden_entry > JoeyUpHeader / 2 ?
		                               (range / joey_up_hidden_entry - JoeyUpHeader / 2) / (VkDeviceSize(samples) * (JoeyUpPage / 2)) : 1;
		joey_up_cap_max = uint32_t(std::max<VkDeviceSize>(1, std::min<VkDeviceSize>({ VkDeviceSize(joey_up_pages + 1), by_color, by_hidden })));
	}
	// Flat (each sample's plane plain RDRAM, no header or scratch slot, no page lookups in the shaders; the CPU keeps page p
	// at slot p + 1 so the paged code paths work unchanged) unless memory is short or a flat buffer doesn't fit the
	// storage buffer range: the page lookups cost Adreno 6xx 10-13% at 2x (RP5 650, Duo Lite 610). Short = the flat
	// copies would take more than a sixteenth of the device's RAM (with 8 MB RDRAM and 16-bit hidden entries: 2x about
	// 48 MB, 4x 192 MB, so 4x pages below about 3 GB), or the flat allocation fails. A 4x colour buffer is exactly 128 MB,
	// so it fits Adreno 6xx/7xx's 128 MB range; 8x (512 MB) fits only larger ranges (Adreno 8xx, Mali).
	// Dev: N64_UPSCALE_PAGED=1 always pages, =0 always flat (even past the range).
	const VkDeviceSize flat_color = VkDeviceSize(samples) * joey_up_pages * JoeyUpPage;
	const VkDeviceSize flat_hidden = VkDeviceSize(samples) * joey_up_pages * (JoeyUpPage / 2) * joey_up_hidden_entry;
	const VkDeviceSize flat_bytes = flat_color + flat_hidden;
	const bool flat_fits = flat_color <= range && flat_hidden <= range;
	const char *paged_env = getenv("N64_UPSCALE_PAGED");
	const bool paged_forced = paged_env && *paged_env;
	const uint64_t ram = device_ram();
	joey_up_flat = paged_forced ? paged_env[0] == '0' : flat_fits && !(ram && flat_bytes > ram / 16);
	if (options.shaders_only)
		return true;
	const uint32_t paged_cap_max = joey_up_cap_max;
	for (;;)
	{
		joey_up_header.assign(JoeyUpHeader / 4, 0);
		joey_up_used = 1;
		uint32_t start_cap;
		if (joey_up_flat)
		{
			joey_up_cap_max = joey_up_pages + 1;
			for (uint32_t page = 0; page < joey_up_pages; page++)
				joey_up_header[1 + page] = joey_up_used++;
			start_cap = joey_up_cap_max;
		}
		else
		{
			joey_up_cap_max = paged_cap_max;
			// Dev: N64_UPSCALE_START=<slots> starts the pool at that many slots.
			const char *start_env = getenv("N64_UPSCALE_START");
			start_cap = std::min<uint32_t>(joey_up_cap_max, 129);
			if (start_env && atoi(start_env) > 0)
				start_cap = std::min<uint32_t>(joey_up_cap_max, std::max<uint32_t>(uint32_t(atoi(start_env)), joey_up_used));
		}
		if (joey_up_create(start_cap))
			break;
		if (!joey_up_flat || paged_forced)
			return false;
		LOGE("upscaled RDRAM: the flat %.1f MB failed, paging instead\n", double(flat_bytes) / (1024.0 * 1024.0));
		joey_up_flat = false;
	}

	{
		// On the queue that draws: nothing waits for this, so on the graphics queue it could run after the first
		// drawing whenever that queue was sent later, and put the empty page table over the one in use (every page
		// then shares one slot: a scrambled picture).
		auto cmd = device->request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
		cmd->fill_buffer(*upscaling_multisampled_hidden_rdram,
		                 caps.no_storage_16bit ? 0x00000003u : caps.no_storage_8bit ? 0x00030003u : 0x03030303u);
		// The flat layout has no header: its colour buffer starts with sample 0's RDRAM.
		joey_up_header[0] = joey_up_cap;
		if (!joey_up_flat)
			device->get_device_table().vkCmdUpdateBuffer(cmd->get_command_buffer(), upscaling_multisampled_rdram->get_buffer(), 0,
			                                             (1 + joey_up_pages) * sizeof(uint32_t), joey_up_header.data());
		cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
		             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		             VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
		device->submit(cmd);
	}
	joey_up_dirty = false;
	if (use_planes)
		LOGI("SM8250 sample-major upscale %ux\n", unsigned(factor));
	else
		LOGI("Snap interleaved words scale=%u\n",unsigned(caps.upscaling));
    LOGI("upscaled RDRAM %s: %u of %u slots of 16 KB a sample at the start (%u pages mapped), colour %.1f MB + hidden %.1f MB, "
	     "up to %u slots (flat %.1f MB, RAM %.0f MB, range %.0f MB%s)\n", joey_up_flat ? "flat" : "paged", joey_up_cap, joey_up_pages + 1,
	     joey_up_used - 1, double(upscaling_multisampled_rdram->get_create_info().size) / (1024.0 * 1024.0),
	     double(upscaling_multisampled_hidden_rdram->get_create_info().size) / (1024.0 * 1024.0), joey_up_cap_max,
	     double(flat_bytes) / (1024.0 * 1024.0), double(ram) / (1024.0 * 1024.0), double(range) / (1024.0 * 1024.0),
	     flat_fits ? "" : ", flat doesn't fit");

	return true;
}

// Flat: page p is at slot p + 1 on the CPU (every page mapped), and at plane offset p * 16 KB with no header on the GPU.
VkDeviceSize Renderer::joey_up_color_offset(unsigned s, uint32_t slot) const
{
	if (joey_up_flat)
		return (VkDeviceSize(s) * joey_up_pages + slot - 1) * JoeyUpPage;
	return JoeyUpHeader + (VkDeviceSize(s) * joey_up_cap + slot) * JoeyUpPage;
}

VkDeviceSize Renderer::joey_up_hidden_offset(unsigned s, uint32_t slot) const
{
	if (joey_up_flat)
		return (VkDeviceSize(s) * joey_up_pages + slot - 1) * (JoeyUpPage / 2) * joey_up_hidden_entry;
	return (JoeyUpHeader / 2 + (VkDeviceSize(s) * joey_up_cap + slot) * (JoeyUpPage / 2)) * joey_up_hidden_entry;
}

// The colour (zero-initialised) and hidden buffers at cap slots a sample, made into the members (the caller keeps the old
// handles to copy from). The hidden buffer's contents are the caller's to set.
bool Renderer::joey_up_create(uint32_t cap)
{
	const unsigned samples = caps.scale.samples();
	Vulkan::BufferCreateInfo info;
	info.domain = Vulkan::BufferDomain::Device;
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.misc = Vulkan::BUFFER_MISC_ZERO_INITIALIZE_BIT;

	// Flat: plain RDRAM planes, no header or scratch slot (cap is joey_up_pages + 1 slots on the CPU side). The
	// super-sampled write masks are joey_write_mask, no longer this buffer's tail.
	info.size = joey_up_flat ? VkDeviceSize(samples) * joey_up_pages * JoeyUpPage : JoeyUpHeader + VkDeviceSize(samples) * cap * JoeyUpPage;

	upscaling_multisampled_rdram = device->create_buffer(info);
	// Dev: N64_OOM_TEST=<factor> fails this allocation at that upscale and above, as a driver out of memory does.
	if (const char *e = getenv("N64_OOM_TEST"))
		if (*e && caps.upscaling >= unsigned(atoi(e)))
			upscaling_multisampled_rdram.reset();
	if (!joey_named(*device, upscaling_multisampled_rdram, "multisampled-rdram")) return false;

	info.misc = 0;
	info.size = joey_up_flat ? VkDeviceSize(samples) * joey_up_pages * (JoeyUpPage / 2) * joey_up_hidden_entry :
	            (JoeyUpHeader / 2 + VkDeviceSize(samples) * cap * (JoeyUpPage / 2)) * joey_up_hidden_entry;
	upscaling_multisampled_hidden_rdram = device->create_buffer(info);
	if (!joey_named(*device, upscaling_multisampled_hidden_rdram, "multisampled-hidden-rdram")) return false;
	joey_up_cap = cap;
	return true;
}

// Marks the RDRAM pages under [addr, addr + bytes) (wrapping at the end of RDRAM) as written upscaled, handing each new
// page the next slot. CPU side only: joey_upscale_flush puts it on the GPU.
void Renderer::joey_upscale_map(uint32_t addr, uint32_t bytes)
{
	if (!upscaling_multisampled_rdram || bytes == 0 || joey_up_pages == 0 || joey_up_retry)
		return;
	const uint32_t first = (addr & (rdram_size - 1)) / JoeyUpPage;
	const uint32_t last = uint32_t(((addr & (rdram_size - 1)) + uint64_t(bytes) - 1) / JoeyUpPage);
	const uint32_t count = std::min(last - first + 1, joey_up_pages);
	static bool full_logged;
	for (uint32_t i = 0; i < count; i++)
	{
		const uint32_t page = (first + i) % joey_up_pages;
		if (joey_up_header[1 + page] != 0)
			continue;
		if (joey_up_used >= joey_up_cap_max)
		{
			// Only when nearly all of RDRAM is drawn upscaled under a small storage buffer range: the page shares the
			// scratch slot.
			if (!full_logged)
				LOGE("upscaled RDRAM pages: all %u slots taken, page 0x%x shares the scratch slot\n", joey_up_cap_max, page * JoeyUpPage);
			full_logged = true;
			continue;
		}
		joey_up_header[1 + page] = joey_up_used++;
		joey_up_dirty = true;
	}
}

// Grows the buffers when more slots are handed out than they hold (copying every sample's plane over), and writes the
// header, in cmd. Runs before any GPU use of the upscaled buffers after joey_upscale_map.
void Renderer::joey_upscale_flush(Vulkan::CommandBuffer &cmd, uint32_t retry)
{
	if ((!joey_up_dirty && !retry) || !upscaling_multisampled_rdram)
		return;
	joey_up_dirty = false;

	cmd.barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
	            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);

	if (joey_up_used > joey_up_cap || retry)
	{
		const unsigned samples = caps.scale.samples();
		const uint32_t old_cap = joey_up_cap;
		Vulkan::BufferHandle old_color = upscaling_multisampled_rdram;
		Vulkan::BufferHandle old_hidden = upscaling_multisampled_hidden_rdram;
		const uint32_t needed = retry ? retry : joey_up_used;
		const uint32_t new_cap = (retry || joey_up_cooldown) ? needed :
		                         std::min(joey_up_cap_max, std::max(old_cap * 2, needed));
		auto grow = [&](uint32_t slots) {
			if (joey_up_test_failures)
			{
				--joey_up_test_failures;
				LOGI("upscaled RDRAM test: refusing %u slots\n", slots);
				return false;
			}
			if (joey_up_create(slots))
				return true;
			// The hidden allocation may have failed after the colour allocation succeeded.
			upscaling_multisampled_rdram = old_color;
			upscaling_multisampled_hidden_rdram = old_hidden;
			return false;
		};
		if (!grow(new_cap) && (needed == new_cap || !grow(needed)))
		{
			// Never publish an out-of-range slot. Discard this picture at scanout, when the
			// command buffer has been submitted and it is safe to reclaim temporary storage.
			if (!retry)
				joey_up_retry = needed;
			else
			{
				// A persistent shortage must not drain the whole GPU on every frame.
				joey_up_cooldown = 30;
				LOGE("upscaled RDRAM: still short after reclaim (%u -> %u slots, %u samples), holding picture\n",
				     old_cap, needed, samples);
			}
			for (auto &slot : joey_up_header)
				if (&slot != &joey_up_header[0] && slot >= old_cap)
					slot = 0;
			joey_up_used = old_cap;
		}
		else
		{
			// The new pages may be for a framebuffer drawn during a shortage.
			// Give it a redraw before showing it, even when VI fetch got the memory.
			if (joey_up_cooldown)
				joey_up_refilled = true;
			joey_up_cooldown = 0;
			cmd.fill_buffer(*upscaling_multisampled_hidden_rdram,
			                caps.no_storage_16bit ? 0x00000003u : caps.no_storage_8bit ? 0x00030003u : 0x03030303u);
			cmd.barrier(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
			            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
			const VkDeviceSize plane = VkDeviceSize(old_cap) * JoeyUpPage;
			const VkDeviceSize hidden_plane = VkDeviceSize(old_cap) * (JoeyUpPage / 2) * joey_up_hidden_entry;
			const VkDeviceSize hidden_header = (JoeyUpHeader / 2) * joey_up_hidden_entry;
			if (use_planes)
			{
				for (unsigned i = 0; i < samples; i++)
				{
				    cmd.copy_buffer(*upscaling_multisampled_rdram, joey_up_color_offset(i, 0),
				                    *old_color, JoeyUpHeader + i * plane, plane);
				    cmd.copy_buffer(*upscaling_multisampled_hidden_rdram, joey_up_hidden_offset(i, 0),
				                    *old_hidden, hidden_header + i * hidden_plane, hidden_plane);
				}
			}
			else
			{
				cmd.copy_buffer(*upscaling_multisampled_rdram, JoeyUpHeader,
				                *old_color, JoeyUpHeader, plane * samples);
				cmd.copy_buffer(*upscaling_multisampled_hidden_rdram, hidden_header,
				                *old_hidden, hidden_header, hidden_plane * samples);
			}
			LOGI("upscaled RDRAM pages: %u -> %u slots of 16 KB a sample (%u pages written), colour %.1f MB + hidden %.1f MB\n",
			     old_cap, joey_up_cap, joey_up_used - 1,
			     double(upscaling_multisampled_rdram->get_create_info().size) / (1024.0 * 1024.0),
			     double(upscaling_multisampled_hidden_rdram->get_create_info().size) / (1024.0 * 1024.0));
		}
	}

	joey_up_header[0] = joey_up_cap;
	device->get_device_table().vkCmdUpdateBuffer(cmd.get_command_buffer(), upscaling_multisampled_rdram->get_buffer(), 0,
	                                             (1 + joey_up_pages) * sizeof(uint32_t), joey_up_header.data());
	cmd.barrier(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
	            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
}

void Renderer::retry_upscale_growth()
{
	joey_up_refilled = false;
	if (!joey_up_retry)
		return;
	const uint32_t needed = joey_up_retry;
	joey_up_retry = 0;
	if (joey_up_cooldown)
	{
		--joey_up_cooldown;
		return;
	}
	LOGI("upscaled RDRAM: retrying %u -> %u slots after reclaim, holding picture\n", joey_up_cap, needed);
	auto cmd = device->request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
	joey_upscale_flush(*cmd, needed);
	device->submit(cmd);
}

uint32_t Renderer::joey_up_run(uint32_t addr, uint32_t bytes, uint32_t &first_slot) const
{
	const uint32_t first = (addr & (rdram_size - 1)) / JoeyUpPage;
	const uint32_t last = uint32_t(((addr & (rdram_size - 1)) + uint64_t(bytes ? bytes : 1) - 1) / JoeyUpPage);
	first_slot = joey_up_header[1 + first % joey_up_pages];
	uint32_t n = 1;
	while (first + n <= last && first + n < joey_up_pages && first_slot != 0 &&
	       joey_up_header[1 + first + n] == first_slot + n)
		n++;
	return n;
}

void Renderer::set_rdram(Vulkan::Buffer *buffer, uint8_t *host_rdram, size_t offset, size_t size, bool coherent)
{
	rdram = buffer;
	rdram_offset = offset;
	rdram_size = size;
	is_host_coherent = coherent;
	device->set_name(*rdram, "rdram");

	if (!is_host_coherent)
	{
		assert(rdram_offset == 0);
		incoherent.host_rdram = host_rdram;

		// If we're not host coherent (missing VK_EXT_external_memory_host),
		// we need to create a staging RDRAM buffer which is used for the real RDRAM uploads.
		// RDRAM may be uploaded in a masked way (if GPU has pending writes), or direct copy (if no pending writes are outstanding).
		Vulkan::BufferCreateInfo info = {};
		info.size = size;
		info.domain = Vulkan::BufferDomain::Host;
		info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		incoherent.staging_rdram = device->create_buffer(info);
		device->set_name(*incoherent.staging_rdram, "staging-rdram");

		const auto div_round_up = [](size_t a, size_t b) -> size_t { return (a + b - 1) / b; };

		if (!rdram->get_allocation().is_host_allocation())
		{
			// If we cannot map RDRAM, we need a staging readback buffer.
			Vulkan::BufferCreateInfo readback_info = {};
			readback_info.domain = Vulkan::BufferDomain::CachedCoherentHostPreferCached;
			// Sized for that many passes on their way: init_pass_slots, which runs after this, takes no more here.
			readback_info.size = rdram_size * Limits::NumSyncStates;
			readback_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
			incoherent.staging_readback = device->create_buffer(readback_info);
			device->set_name(*incoherent.staging_readback, "staging-readback");
			incoherent.staging_readback_pages = div_round_up(readback_info.size, ImplementationConstants::IncoherentPageSize);
		}

		{
			// Reading the GPU copy back is only cheap in cached memory, and only
			// safe to compare without extra flushes in coherent memory.
			const VkMemoryPropertyFlags cached_coherent =
					VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
			const auto &allocation = rdram->get_allocation();
			incoherent.compare_before_upload = allocation.is_host_allocation() &&
					(device->get_memory_properties().memoryTypes[allocation.get_memory_type()].propertyFlags &
					 cached_coherent) == cached_coherent;
			// PARALLEL_RDP_FULL_RDRAM_UPLOAD=1: upload every page whole, as before.
			if (const char *env = getenv("PARALLEL_RDP_FULL_RDRAM_UPLOAD"))
				if (strtol(env, nullptr, 0) > 0)
					incoherent.compare_before_upload = false;
			LOGI("RDRAM upload: %s.\n", incoherent.compare_before_upload ?
			     "only pages that differ" : "every page whole");
		}

		incoherent.page_to_direct_copy.clear();
		incoherent.page_to_masked_copy.clear();
		incoherent.page_to_pending_readback.clear();

		auto packed_pages = div_round_up(size, ImplementationConstants::IncoherentPageSize * 32);
		incoherent.num_pages = div_round_up(size, ImplementationConstants::IncoherentPageSize);

		incoherent.page_to_direct_copy.resize(packed_pages);
		incoherent.page_to_masked_copy.resize(packed_pages);
		incoherent.page_to_pending_readback.resize(packed_pages);
		incoherent.pending_writes_for_page.reset(new std::atomic_uint32_t[incoherent.num_pages]);
		for (unsigned i = 0; i < incoherent.num_pages; i++)
			incoherent.pending_writes_for_page[i].store(0);
	}
	else
	{
		incoherent = {};
	}
}

void Renderer::set_hidden_rdram(Vulkan::Buffer *buffer)
{
	hidden_rdram = buffer;
	device->set_name(*hidden_rdram, "hidden-rdram");
}

void Renderer::set_tmem(Vulkan::Buffer *buffer)
{
	tmem = buffer;
	device->set_name(*tmem, "tmem");
}

void Renderer::flush_and_signal(bool sync_full)
{
	{ joey_flush_tag = 1; flush_queues(sync_full); }
	if (sync_full)
		cover_place = 0;
	submit_to_queue();
	assert(!stream.cmd);
}

void Renderer::flush_and_signal_all()
{
	{ joey_flush_tag = 2; flush_queues(); }
	submit_to_queue();
	assert(!stream.cmd);
}

void Renderer::set_skip_upscaled(bool skip)
{
	// A pass already queued keeps the setting it was recorded under.
	if (skip != skip_upscaled)
	{ joey_flush_tag = 3; flush_queues(); }
	skip_upscaled = skip;
}

void Renderer::ra_copy(Vulkan::Buffer &dst, Vulkan::Buffer &src)
{
	// Its own command buffer, after everything recorded so far (submitted first) on the same queue.
	auto cmd = device->request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
	cmd->barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
	             VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
	             VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
	cmd->copy_buffer(dst, src);
	Vulkan::JoeyGpuNote::work().kept.fetch_add(1, std::memory_order_relaxed);
	cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
	             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
	             VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
	             VK_ACCESS_2_TRANSFER_READ_BIT);
	device->submit(cmd);
}

bool Renderer::ra_prepare(unsigned slot)
{
	RaSaved saved;
	auto make = [&](Vulkan::BufferHandle &h, const Vulkan::Buffer &like) {
		Vulkan::BufferCreateInfo info = {};
		info.size = like.get_create_info().size;
		info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		info.domain = Vulkan::BufferDomain::Device;
		h = device->create_buffer(info);
	};
	make(saved.hidden_rdram, *hidden_rdram);
	make(saved.tmem, *tmem);
	if (!saved.hidden_rdram || !saved.tmem)
		return false;
	ra_saved[slot] = std::move(saved);
	return true;
}

void Renderer::ra_state(bool restore, unsigned slot)
{
	RaSaved &saved = ra_saved[slot];
	auto &saved_cpu = ra_saved_cpu[slot];
	if (restore && !saved.valid)
		return;
	// Everything queued so far goes to the GPU first, so the copies see (or replace) all of it.
	{ joey_flush_tag = 4; flush_queues(); }
	submit_to_queue();

	// Nothing drawn, loaded or uploaded since the last copy: both sides still hold the same (2026-12-25). It also must not
	// copy then: a copy only goes to the GPU with the next real submit, so in a stretch without drawing (GoldenEye's black
	// screens) four a frame piled up, and the first draw after it sent them all at once: 2446 in one submit, more than
	// Android lets a GPU work on (Adreno 735 and 740: device lost). N64_RA_COPY_ALWAYS=1 (dev): as before.
	static const bool always = getenv("N64_RA_COPY_ALWAYS") && atoi(getenv("N64_RA_COPY_ALWAYS")) == 1;
	const bool same = !always && saved.valid && saved.work == stream_work;

	if (!restore)
	{
		// A triangle's noise seed is base_primitive_index + its place in its pass, and each pass adds its count,
		// so after the flush this is the count however passes are cut.
		saved.primitive_index = base_primitive_index;
		saved_cpu.constants = constants;
		saved_cpu.fb_state = fb;
		memcpy(saved_cpu.tiles, tiles, sizeof(tiles));
		saved_cpu.scissor_state = stream.scissor_state;
		saved_cpu.static_raster_state = stream.static_raster_state;
		saved_cpu.depth_blend_state = stream.depth_blend_state;
		if (!same)
		{
			ra_copy(*saved.hidden_rdram, *hidden_rdram);
			ra_copy(*saved.tmem, *tmem);
		}
		// Not the upscaled copy (64 MB at 4x, two copies a frame cost a quarter of the frame rate on the Thor):
		// it only feeds the picture, and update_upscaled_domain_pre rewrites its samples from the 1x RDRAM and
		// hidden bits wherever the put-back RDRAM differs from what the extra frames left.
		saved.valid = true;
		ra_any_valid = true;
		saved.work = stream_work;
	}
	else
	{
		base_primitive_index = saved.primitive_index;
		constants = saved_cpu.constants;
		fb = saved_cpu.fb_state;
		memcpy(tiles, saved_cpu.tiles, sizeof(tiles));
	memo_dirty = 255;
		stream.scissor_state = saved_cpu.scissor_state;
		stream.static_raster_state = saved_cpu.static_raster_state;
		stream.depth_blend_state = saved_cpu.depth_blend_state;
		if (!same)
		{
			ra_copy(*hidden_rdram, *saved.hidden_rdram);
			ra_copy(*tmem, *saved.tmem);
			stream_work++; // the RDP's own buffers changed: no other slot holds the same any more
		}
		saved.work = stream_work;
	}
}

void Renderer::set_color_framebuffer(uint32_t addr, uint32_t width, FBFormat fmt)
{
	if (fb.addr != addr || fb.width != width || fb.fmt != fmt)
		{ joey_flush_tag = 5; flush_queues(); }

	fb.addr = addr;
	fb.width = width;
	fb.fmt = fmt;
}

void Renderer::set_depth_framebuffer(uint32_t addr)
{
	if (fb.depth_addr != addr)
		{ joey_flush_tag = 6; flush_queues(); }

	fb.depth_addr = addr;
}

void Renderer::set_scissor_state(const ScissorState &state)
{
	if (joey_tile_cap_div > 1 && !joey_tile_fit && stream.max_shaded_tiles &&
	    stream.max_shaded_tiles + joey_tile_reserve(state) > caps.max_num_tile_instances)
	{
		joey_flush_why[4].fetch_add(1, std::memory_order_relaxed);
		{ joey_flush_tag = 10; flush_queues(); }
	}
	stream.scissor_state = state;
}

unsigned Renderer::joey_tile_reserve(const ScissorState &s) const
{
	const unsigned grid = caps.max_tiles_x * caps.max_tiles_y;
	if (joey_tile_cap_div <= 1)
		return grid;
	if (joey_tile_fit)
		return 0; // the next primitive is checked against the cap before it is added
	// The same clip as compute_conservative_max_num_tiles / joey_binned_tiles, one tile wider and taller each way for
	// fill/copy rectangles' extra pixel and an X range clamped onto the scissor's edge.
	const int sx = int(caps.scale.x), sy = int(caps.scale.y);
	const int x0 = sx * (int(s.xlo) >> 2), x1 = sx * ((int(s.xhi) + 3) >> 2);
	const int y0 = sy * (int(s.ylo) >> 2), y1 = sy * ((int(s.yhi) + 3) >> 2);
	const unsigned tx = unsigned(std::max(0, x1 / int(ImplementationConstants::TileWidth) - x0 / int(ImplementationConstants::TileWidth))) + 3;
	const unsigned ty = unsigned(std::max(0, y1 / int(ImplementationConstants::TileHeight) - y0 / int(ImplementationConstants::TileHeight))) + 3;
	return std::min(grid, std::min(tx, caps.max_tiles_x) * std::min(ty, caps.max_tiles_y));
}

void Renderer::set_static_rasterization_state(const StaticRasterizationState &state)
{
	stream.static_raster_state = state;
}

void Renderer::set_depth_blend_state(const DepthBlendState &state)
{
	stream.depth_blend_state = state;
}

void Renderer::draw_flat_primitive(TriangleSetup &setup)
{
	draw_shaded_primitive(setup, {});
}

static int normalize_dzpix(int dz)
{
	if (dz >= 0x8000)
		return 0x8000;
	else if (dz == 0)
		return 1;

	unsigned bit = 31 - Util::leading_zeroes(dz);
	return 1 << (bit + 1);
}

static uint16_t dz_compress(int dz)
{
	int val = 0;
	if (dz & 0xff00)
		val |= 8;
	if (dz & 0xf0f0)
		val |= 4;
	if (dz & 0xcccc)
		val |= 2;
	if (dz & 0xaaaa)
		val |= 1;
	return uint16_t(val);
}

static void encode_rgb(uint8_t *rgba, uint32_t color)
{
	rgba[0] = uint8_t(color >> 24);
	rgba[1] = uint8_t(color >> 16);
	rgba[2] = uint8_t(color >> 8);
}

static void encode_alpha(uint8_t *rgba, uint32_t color)
{
	rgba[3] = uint8_t(color);
}

void Renderer::build_combiner_constants(DerivedSetup &setup, unsigned cycle) const
{
	auto &comb = stream.static_raster_state.combiner[cycle];
	auto &output = setup.constants[cycle];

	switch (comb.rgb.muladd)
	{
	case RGBMulAdd::Env:
		encode_rgb(output.muladd, constants.env_color);
		break;

	case RGBMulAdd::Primitive:
		encode_rgb(output.muladd, constants.primitive_color);
		break;

	default:
		break;
	}

	switch (comb.rgb.mulsub)
	{
	case RGBMulSub::Env:
		encode_rgb(output.mulsub, constants.env_color);
		break;

	case RGBMulSub::Primitive:
		encode_rgb(output.mulsub, constants.primitive_color);
		break;

	case RGBMulSub::ConvertK4:
		// Need to decode this specially since it's a 9-bit value.
		encode_rgb(output.mulsub, uint32_t(constants.convert[4]) << 8);
		break;

	case RGBMulSub::KeyCenter:
		output.mulsub[0] = constants.key_center[0];
		output.mulsub[1] = constants.key_center[1];
		output.mulsub[2] = constants.key_center[2];
		break;

	default:
		break;
	}

	switch (comb.rgb.mul)
	{
	case RGBMul::Primitive:
		encode_rgb(output.mul, constants.primitive_color);
		break;

	case RGBMul::Env:
		encode_rgb(output.mul, constants.env_color);
		break;

	case RGBMul::PrimitiveAlpha:
		encode_rgb(output.mul, 0x01010101 * ((constants.primitive_color) & 0xff));
		break;

	case RGBMul::EnvAlpha:
		encode_rgb(output.mul, 0x01010101 * ((constants.env_color) & 0xff));
		break;

	case RGBMul::PrimLODFrac:
		encode_rgb(output.mul, 0x01010101 * constants.prim_lod_frac);
		break;

	case RGBMul::ConvertK5:
		// Need to decode this specially since it's a 9-bit value.
		encode_rgb(output.mul, uint32_t(constants.convert[5]) << 8);
		break;

	case RGBMul::KeyScale:
		output.mul[0] = constants.key_scale[0];
		output.mul[1] = constants.key_scale[1];
		output.mul[2] = constants.key_scale[2];
		break;

	default:
		break;
	}

	switch (comb.rgb.add)
	{
	case RGBAdd::Primitive:
		encode_rgb(output.add, constants.primitive_color);
		break;

	case RGBAdd::Env:
		encode_rgb(output.add, constants.env_color);
		break;

	default:
		break;
	}

	switch (comb.alpha.muladd)
	{
	case AlphaAddSub::PrimitiveAlpha:
		encode_alpha(output.muladd, constants.primitive_color);
		break;

	case AlphaAddSub::EnvAlpha:
		encode_alpha(output.muladd, constants.env_color);
		break;

	default:
		break;
	}

	switch (comb.alpha.mulsub)
	{
	case AlphaAddSub::PrimitiveAlpha:
		encode_alpha(output.mulsub, constants.primitive_color);
		break;

	case AlphaAddSub::EnvAlpha:
		encode_alpha(output.mulsub, constants.env_color);
		break;

	default:
		break;
	}

	switch (comb.alpha.mul)
	{
	case AlphaMul::PrimitiveAlpha:
		encode_alpha(output.mul, constants.primitive_color);
		break;

	case AlphaMul::EnvAlpha:
		encode_alpha(output.mul, constants.env_color);
		break;

	case AlphaMul::PrimLODFrac:
		encode_alpha(output.mul, constants.prim_lod_frac);
		break;

	default:
		break;
	}

	switch (comb.alpha.add)
	{
	case AlphaAddSub::PrimitiveAlpha:
		encode_alpha(output.add, constants.primitive_color);
		break;

	case AlphaAddSub::EnvAlpha:
		encode_alpha(output.add, constants.env_color);
		break;

	default:
		break;
	}
}

DerivedSetup Renderer::build_derived_attributes(const AttributeSetup &attr) const
{
	DerivedSetup setup = {};
	if (constants.use_prim_depth)
	{
		setup.dz = constants.prim_dz;
		setup.dz_compressed = dz_compress(setup.dz);
	}
	else
	{
		int dzdx = attr.dzdx >> 16;
		int dzdy = attr.dzdy >> 16;
		int dzpix = (dzdx < 0 ? (~dzdx & 0x7fff) : dzdx) + (dzdy < 0 ? (~dzdy & 0x7fff) : dzdy);
		dzpix = normalize_dzpix(dzpix);
		setup.dz = dzpix;
		setup.dz_compressed = dz_compress(dzpix);
	}

	build_combiner_constants(setup, 0);
	build_combiner_constants(setup, 1);

	setup.fog_color[0] = uint8_t(constants.fog_color >> 24);
	setup.fog_color[1] = uint8_t(constants.fog_color >> 16);
	setup.fog_color[2] = uint8_t(constants.fog_color >> 8);
	setup.fog_color[3] = uint8_t(constants.fog_color >> 0);

	setup.blend_color[0] = uint8_t(constants.blend_color >> 24);
	setup.blend_color[1] = uint8_t(constants.blend_color >> 16);
	setup.blend_color[2] = uint8_t(constants.blend_color >> 8);
	setup.blend_color[3] = uint8_t(constants.blend_color >> 0);

	setup.fill_color = constants.fill_color;
	setup.min_lod = constants.min_level;

	for (unsigned i = 0; i < 4; i++)
		setup.convert_factors[i] = int16_t(constants.convert[i]);

	for (unsigned i = 0; i < 3; i++)
		setup.key_width[i] = constants.key_width[i];

	return setup;
}

static constexpr unsigned SUBPIXELS_Y = 4;

static int32_t clamp_int32(int64_t v)
{
	if (v < std::numeric_limits<int32_t>::min())
		return std::numeric_limits<int32_t>::min();
	else if (v > std::numeric_limits<int32_t>::max())
		return std::numeric_limits<int32_t>::max();
	else
		return int32_t(v);
}

// Edge X (in samples, 15 fraction bits) n sub-scanlines from its base. Across and down apart: as span_setup.comp's
// edge_step, so a tile is binned exactly where a span reaches it.
static int64_t edge_step(int64_t n, int64_t slope, Upscale scale)
{
	if (scale.x == scale.y)
		return n * slope;
	const auto floor_div = [](int64_t v, int64_t d) { return v >= 0 ? v / d : ~(~v / d); };
	const int64_t lines = floor_div(n, scale.y);
	return lines * (slope * scale.x) + (n - lines * scale.y) * floor_div(slope * scale.x, scale.y);
}

static std::pair<int32_t, int32_t> interpolate_x(const TriangleSetup &setup, int y, bool flip, Upscale scale)
{
	// Interpolate in 64-bit so we are guaranteed to catch any overflow scenario.
	// Signed: through unsigned arithmetic a negative YH (top edge above the screen) became a large positive base line,
	// so X came out wrong and the tile count could be 0 (libretro parallel-n64 5c3fd3b).
	int64_t yh_interpolation_base = int(setup.yh) & ~int(SUBPIXELS_Y - 1);
	int64_t ym_interpolation_base = setup.ym;
	yh_interpolation_base *= scale.y;
	ym_interpolation_base *= scale.y;

	int64_t xh = int(scale.x) * setup.xh + edge_step(y - yh_interpolation_base, setup.dxhdy, scale);
	int64_t xm = int(scale.x) * setup.xm + edge_step(y - yh_interpolation_base, setup.dxmdy, scale);
	int64_t xl = int(scale.x) * setup.xl + edge_step(y - ym_interpolation_base, setup.dxldy, scale);
	if (y < int(scale.y) * setup.ym)
		xl = xm;

	int64_t xh_shifted = xh >> 15;
	int64_t xl_shifted = xl >> 15;

	int64_t xleft, xright;
	if (flip)
	{
		xleft = xh_shifted;
		xright = xl_shifted;
	}
	else
	{
		xleft = xl_shifted;
		xright = xh_shifted;
	}

	return { clamp_int32(xleft), clamp_int32(xright) };
}

// A native-resolution primitive's range, widened to whole N64 pixels of n samples (or sub-lines): the tiles binning.h's
// bin_primitive gives it when a pixel can lie across two of them.
template <typename T>
static void joey_whole_pixels(T &lo, T &hi, int n)
{
	lo = std::max<T>(lo, 0) / n * n;
	hi = std::max<T>(hi, 0) / n * n + n - 1;
}

// 2x only. Bound each 8-pixel tile row separately, as bin_primitive does.
static unsigned joey_row_bound(const TriangleSetup &setup, const ScissorState &sc, Upscale scale, unsigned box)
{
	const int top = std::max(8 * (int(sc.ylo) >> 2), 2 * int(setup.yh));
	const int bottom = std::min(8 * ((int(sc.yhi) + 3) >> 2), 2 * int(setup.yl)) - 1;
	const int lo = 2 * (int(sc.xlo) >> 2), hi = 2 * ((int(sc.xhi) + 3) >> 2) - 1;
	if (bottom < top || hi < lo || top < 0 || lo < 0 || top / 32 == bottom / 32)
		return box;
	const bool flip = (setup.flags & TRIANGLE_SETUP_FLIP_BIT) != 0;
	unsigned count = 0;
	// Each tile spans 32 sublines. On each side of ym both edges are linear.
	// Sample the endpoints of both pieces, falling back on any binner overflow.
	const int ym = 2 * int(setup.ym);
	for (int y = top; y <= bottom; y = (y | 31) + 1)
	{
		const int last = std::min(y | 31, bottom);
		int left = 4094, right = -4094;
		auto sample = [&](int line) {
			auto x = interpolate_x(setup, line, flip, scale);
			if (x.first < -4094 || x.first > 4094 || x.second < -4094 || x.second > 4094)
				return false;
			left = std::min(left, x.first);
			right = std::max(right, x.second);
			return true;
		};
		if (!sample(y) || !sample(last) || (ym > y && ym <= last && (!sample(ym - 1) || !sample(ym))))
			return box;
		left = std::max(lo, std::min(hi, left));
		right = std::max(lo, std::min(hi, right));
		count += unsigned(std::max(1, right / 8 - left / 8 + 1));
	}
	return count;
}

unsigned Renderer::compute_conservative_max_num_tiles(const TriangleSetup &setup) const
{
	if (setup.yl <= setup.yh)
		return 0;

	const int sx = int(caps.scale.x), sy = int(caps.scale.y);
	int start_y = setup.yh & ~(SUBPIXELS_Y - 1);
	int end_y = (setup.yl - 1) | (SUBPIXELS_Y - 1);

	start_y = std::max(int(stream.scissor_state.ylo), start_y);
	end_y = std::min(int(stream.scissor_state.yhi) - 1, end_y);
	start_y *= sy;
	end_y *= sy;

	// Y is clipped out, exit early.
	if (end_y < start_y)
		return 0;

	bool flip = (setup.flags & TRIANGLE_SETUP_FLIP_BIT) != 0;

	auto upper = interpolate_x(setup, start_y, flip, caps.scale);
	auto lower = interpolate_x(setup, end_y, flip, caps.scale);
	auto mid = upper;
	auto mid1 = upper;

	int ym = sy * setup.ym;
	if (ym > start_y && ym < end_y)
	{
		mid = interpolate_x(setup, ym, flip, caps.scale);
		mid1 = interpolate_x(setup, ym - 1, flip, caps.scale);
	}

	// Robustness, check if we overflow the X rasterizer precision.
	// After shifting down, we should have 12 bits signed.
	// If we detect any overflow here we need to assume X range is scissor rect.
	// This really should never happen, but it's possible to write tests that intentionally trigger weird
	// overflow behavior that needs to be specially handled.
	// There might be freak scenarios where we cannot detect overflow since we're only sampling at 4 scanlines
	// and we have ~32 overflows happening at once,
	// So we need to interpolate in 64-bit to make this work.

	auto start_x = std::min(std::min(upper.first, lower.first), std::min(mid.first, mid1.first));
	auto end_x = std::max(std::max(upper.second, lower.second), std::max(mid.second, mid1.second));

	auto max_range_x = std::max(std::abs(start_x), std::abs(end_x));
	// Effective X range is [-2048, 2047], but just make it [-2047, 2047] to match binning shader.
	// If we interpolate X to something outside that range,
	// we must assume the entire X range will be covered.
	if (max_range_x > 2047 * sx)
	{
		start_x = 0;
		end_x = 0x7fffffff;
	}

	start_x = std::max(start_x, sx * (int(stream.scissor_state.xlo) >> 2));
	end_x = std::min(end_x, sx * ((int(stream.scissor_state.xhi) + 3) >> 2) - 1);

	if (end_x < start_x)
		return 0;

	if (caps.scale.any() && (setup.flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) != 0)
	{
		joey_whole_pixels(start_x, end_x, sx);
		joey_whole_pixels(start_y, end_y, sy * int(SUBPIXELS_Y));
	}

	start_x /= ImplementationConstants::TileWidth;
	end_x /= ImplementationConstants::TileWidth;
	start_y /= (SUBPIXELS_Y * ImplementationConstants::TileHeight);
	end_y /= (SUBPIXELS_Y * ImplementationConstants::TileHeight);

	return (end_x - start_x + 1) * (end_y - start_y + 1);
}

// Joey64 (packed tile work list): the tiles the binning shader can give this primitive, by its own rules (binning.h
// bin_primitive), which differ from compute_conservative_max_num_tiles at the edges: fill/copy rectangles reach one
// pixel further right (x_bias 4), Y is clipped at the scissor's last pixel rather than its last sub-line, and an X range
// outside the scissor is clamped onto its edge (one tile) instead of dropped. The 64 full slices never noticed; packed,
// a state's slice is its bound, so an undercount spills into the next state (F-Zero X's HUD at 1x).
unsigned Renderer::joey_binned_tiles(const TriangleSetup &setup) const
{
	const int sx = int(caps.scale.x), sy = int(caps.scale.y);
	const int lo_y = sy * (int(stream.scissor_state.ylo) >> 2);
	const int hi_y = sy * ((int(stream.scissor_state.yhi) + 3) >> 2) - 1;
	int start_y = std::max(lo_y * int(SUBPIXELS_Y), sy * int(setup.yh));
	int end_y = std::min(hi_y * int(SUBPIXELS_Y) + int(SUBPIXELS_Y - 1), sy * int(setup.yl) - 1);
	if (end_y < start_y)
		return 0;

	const bool flip = (setup.flags & TRIANGLE_SETUP_FLIP_BIT) != 0;
	const int ym0 = std::min(std::max(sy * int(setup.ym) - 1, start_y), end_y);
	const int ym1 = std::min(std::max(sy * int(setup.ym), start_y), end_y);
	auto a = interpolate_x(setup, start_y, flip, caps.scale);
	auto b = interpolate_x(setup, end_y, flip, caps.scale);
	auto c = interpolate_x(setup, ym0, flip, caps.scale);
	auto d = interpolate_x(setup, ym1, flip, caps.scale);
	int64_t x0 = std::min(std::min(a.first, b.first), std::min(c.first, d.first));
	int64_t x1 = std::max(std::max(a.second, b.second), std::max(c.second, d.second));

	const int x_bias = (setup.flags & TRIANGLE_SETUP_FILL_COPY_RASTER_BIT) != 0 ? 4 : 3;
	const int64_t sx0 = sx * (int(stream.scissor_state.xlo) >> 2);
	const int64_t sx1 = sx * ((int(stream.scissor_state.xhi) + x_bias) >> 2) - 1;
	if (std::max(std::abs(x0), std::abs(x1)) > 2047 * sx)
	{
		x0 = sx0;
		x1 = sx1;
	}
	x0 = std::min(std::max(x0, sx0), sx1);
	x1 = std::min(std::max(x1, sx0), sx1);
	if (x1 < x0)
		return 0;
	if (caps.scale.any() && (setup.flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) != 0)
	{
		joey_whole_pixels(x0, x1, sx);
		joey_whole_pixels(start_y, end_y, sy * int(SUBPIXELS_Y));
	}

	const int64_t tx0 = std::max<int64_t>(x0, 0) / ImplementationConstants::TileWidth;
	const int64_t tx1 = std::max<int64_t>(x1, 0) / ImplementationConstants::TileWidth;
	const int ty0 = std::max(start_y, 0) / int(SUBPIXELS_Y * ImplementationConstants::TileHeight);
	const int ty1 = std::max(end_y, 0) / int(SUBPIXELS_Y * ImplementationConstants::TileHeight);
	return unsigned((tx1 - tx0 + 1) * (ty1 - ty0 + 1));
}

// Joey64 DEV N64_DBOX_STATS=1 (2026-12-11, joey64-notes reviews/tennis-dispatch-plan-2026-12-11.md step 2): the
// depth-blend dispatch covers every 8x8 tile of the framebuffer each render pass, and a tile no primitive was binned to
// returns after one load. These counters say how many of those workgroups lie outside the union of the pass's primitive
// rectangles (the same conservative X/Y range compute_conservative_max_num_tiles bins with, here at 1x in pixels, padded
// by a pixel), i.e. what a dispatch limited to that union would skip. CPU only; logged every 1000 depth-blend dispatches.
static bool joey_dbox_stats_on()
{
	static const bool on = getenv("N64_DBOX_STATS") && getenv("N64_DBOX_STATS")[0] == '1';
	return on;
}
// Joey64 N64_DBOX=1 (step 3 of the same plan; off in the core unless set, Joey64 sets it on every GPU): the depth-blend dispatch covers only the workgroups inside that union
// (the shader takes the first tile from the high 16 bits of fb_width / fb_height); a pass with no primitive skips it.
// Exact by construction: a tile outside the union has no binned primitive and returned at once before.
static bool joey_dbox_on()
{
	static const bool on = getenv("N64_DBOX") && getenv("N64_DBOX")[0] == '1';
	return on;
}
#define joey_box_x0 (joey_pass.box_x0)
#define joey_box_y0 (joey_pass.box_y0)
#define joey_box_x1 (joey_pass.box_x1)
#define joey_box_y1 (joey_pass.box_y1)
#define joey_box_any (joey_pass.box_any)
static void joey_box_reset(JoeyPass &joey_pass) { joey_box_any = false; }
static void joey_box_add(JoeyPass &joey_pass, const TriangleSetup &setup, const ScissorState &scissor)
{
	if (setup.yl <= setup.yh)
		return;
	int start_y = std::max(int(scissor.ylo), int(setup.yh & ~(SUBPIXELS_Y - 1)));
	int end_y = std::min(int(scissor.yhi) - 1, int((setup.yl - 1) | (SUBPIXELS_Y - 1)));
	if (end_y < start_y)
		return;
	bool flip = (setup.flags & TRIANGLE_SETUP_FLIP_BIT) != 0;
	auto upper = interpolate_x(setup, start_y, flip, Upscale());
	auto lower = interpolate_x(setup, end_y, flip, Upscale());
	auto mid = upper, mid1 = upper;
	if (setup.ym > start_y && setup.ym < end_y)
	{
		mid = interpolate_x(setup, setup.ym, flip, Upscale());
		mid1 = interpolate_x(setup, setup.ym - 1, flip, Upscale());
	}
	int start_x = std::min(std::min(upper.first, lower.first), std::min(mid.first, mid1.first));
	int end_x = std::max(std::max(upper.second, lower.second), std::max(mid.second, mid1.second));
	if (std::max(std::abs(start_x), std::abs(end_x)) > 2047)
	{
		start_x = 0;
		end_x = 0x7fffffff;
	}
	start_x = std::max(start_x, int(scissor.xlo) >> 2);
	end_x = std::min(end_x, ((int(scissor.xhi) + 3) >> 2) - 1);
	if (end_x < start_x)
		return;
	int x0 = start_x - 1, x1 = end_x + 1, y0 = start_y / int(SUBPIXELS_Y) - 1, y1 = end_y / int(SUBPIXELS_Y) + 1;
	if (!joey_box_any)
	{
		joey_box_x0 = x0; joey_box_y0 = y0; joey_box_x1 = x1; joey_box_y1 = y1;
		joey_box_any = true;
	}
	else
	{
		joey_box_x0 = std::min(joey_box_x0, x0); joey_box_y0 = std::min(joey_box_y0, y0);
		joey_box_x1 = std::max(joey_box_x1, x1); joey_box_y1 = std::max(joey_box_y1, y1);
	}
}
// The box in workgroups of a depth-blend dispatch at the given scale, clipped to its grid; false when empty.
static bool joey_box_tiles(JoeyPass &joey_pass, Upscale scale, unsigned grid_w, unsigned grid_h, unsigned &tx0, unsigned &ty0, unsigned &tx1, unsigned &ty1)
{
	if (!joey_box_any)
		return false;
	int sx = int(scale.x), sy = int(scale.y);
	int ax0 = std::max(0, joey_box_x0) * sx / 8, ay0 = std::max(0, joey_box_y0) * sy / 8;
	int ax1 = ((joey_box_x1 + 1) * sx - 1) / 8, ay1 = ((joey_box_y1 + 1) * sy - 1) / 8;
	ax1 = std::min(ax1, int(grid_w) - 1);
	ay1 = std::min(ay1, int(grid_h) - 1);
	if (ax1 < ax0 || ay1 < ay0)
		return false;
	tx0 = unsigned(ax0); ty0 = unsigned(ay0); tx1 = unsigned(ax1); ty1 = unsigned(ay1);
	return true;
}
static uint64_t joey_dbox_disp, joey_dbox_disp_up, joey_dbox_full, joey_dbox_box, joey_dbox_states, joey_dbox_prims;

static bool combiner_accesses_texel0(const CombinerInputs &inputs)
{
	return inputs.rgb.muladd == RGBMulAdd::Texel0 ||
	       inputs.rgb.mulsub == RGBMulSub::Texel0 ||
	       inputs.rgb.mul == RGBMul::Texel0 ||
	       inputs.rgb.add == RGBAdd::Texel0 ||
	       inputs.rgb.mul == RGBMul::Texel0Alpha ||
	       inputs.alpha.muladd == AlphaAddSub::Texel0Alpha ||
	       inputs.alpha.mulsub == AlphaAddSub::Texel0Alpha ||
	       inputs.alpha.mul == AlphaMul::Texel0Alpha ||
	       inputs.alpha.add == AlphaAddSub::Texel0Alpha;
}

static bool combiner_accesses_lod_frac(const CombinerInputs &inputs)
{
	return inputs.rgb.mul == RGBMul::LODFrac || inputs.alpha.mul == AlphaMul::LODFrac;
}

static bool combiner_accesses_texel1(const CombinerInputs &inputs)
{
	return inputs.rgb.muladd == RGBMulAdd::Texel1 ||
	       inputs.rgb.mulsub == RGBMulSub::Texel1 ||
	       inputs.rgb.mul == RGBMul::Texel1 ||
	       inputs.rgb.add == RGBAdd::Texel1 ||
	       inputs.rgb.mul == RGBMul::Texel1Alpha ||
	       inputs.alpha.muladd == AlphaAddSub::Texel1Alpha ||
	       inputs.alpha.mulsub == AlphaAddSub::Texel1Alpha ||
	       inputs.alpha.mul == AlphaMul::Texel1Alpha ||
	       inputs.alpha.add == AlphaAddSub::Texel1Alpha;
}

static bool combiner_uses_texel0(const StaticRasterizationState &state)
{
	// Texel0 can be safely used in cycle0 of CYCLE2 mode, or in cycle1 (only cycle) of CYCLE1 mode.
	if ((state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0)
	{
		// In second cycle, Texel0 and Texel1 swap around ...
		return combiner_accesses_texel0(state.combiner[0]) ||
		       combiner_accesses_texel1(state.combiner[1]);
	}
	else
		return combiner_accesses_texel0(state.combiner[1]);
}

static bool combiner_uses_texel1(const StaticRasterizationState &state)
{
	// Texel1 can be safely used in cycle0 of CYCLE2 mode, and never in cycle1 mode.
	// Texel0 can be safely accessed in cycle1, which is an alias due to pipelining.
	if ((state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0)
	{
		return combiner_accesses_texel1(state.combiner[0]) ||
		       combiner_accesses_texel0(state.combiner[1]);
	}
	else
		return false;
}

static bool combiner_uses_pipelined_texel1(const StaticRasterizationState &state)
{
	// If you access Texel1 in cycle1 mode, you end up reading the next pixel's color for whatever reason.
	if ((state.flags & RASTERIZATION_MULTI_CYCLE_BIT) == 0)
		return combiner_accesses_texel1(state.combiner[1]);
	else
		return false;
}

static bool combiner_uses_lod_frac(const StaticRasterizationState &state)
{
	if ((state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0)
		return combiner_accesses_lod_frac(state.combiner[0]) || combiner_accesses_lod_frac(state.combiner[1]);
	else
		return false;
}

void Renderer::deduce_noise_state()
{
	auto &state = stream.static_raster_state;
	state.flags &= ~(RASTERIZATION_NEED_NOISE_BIT | RASTERIZATION_NEED_NOISE_DUAL_BIT);

	// Figure out if we need to seed noise variable for this primitive.
	if ((state.dither & 3) == 2 || ((state.dither >> 2) & 3) == 2)
	{
		state.flags |= RASTERIZATION_NEED_NOISE_BIT;
		return;
	}

	if ((state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) != 0)
		return;

	if ((state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0)
		if (state.combiner[0].rgb.muladd == RGBMulAdd::Noise)
			state.flags |= RASTERIZATION_NEED_NOISE_BIT;

	if (state.combiner[1].rgb.muladd == RGBMulAdd::Noise)
		state.flags |= RASTERIZATION_NEED_NOISE_BIT;

	// If both cycles use noise, they need to observe different values.
	if ((state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0 &&
	    state.combiner[0].rgb.muladd == RGBMulAdd::Noise &&
	    state.combiner[1].rgb.muladd == RGBMulAdd::Noise)
		state.flags |= RASTERIZATION_NEED_NOISE_DUAL_BIT;

	if ((state.flags & (RASTERIZATION_ALPHA_TEST_BIT | RASTERIZATION_ALPHA_TEST_DITHER_BIT)) ==
	    (RASTERIZATION_ALPHA_TEST_BIT | RASTERIZATION_ALPHA_TEST_DITHER_BIT))
	{
		state.flags |= RASTERIZATION_NEED_NOISE_BIT;
	}
}

static RGBMulAdd normalize_combiner(RGBMulAdd muladd)
{
	switch (muladd)
	{
	case RGBMulAdd::Noise:
	case RGBMulAdd::Texel0:
	case RGBMulAdd::Texel1:
	case RGBMulAdd::Combined:
	case RGBMulAdd::One:
	case RGBMulAdd::Shade:
		return muladd;

	default:
		return RGBMulAdd::Zero;
	}
}

static RGBMulSub normalize_combiner(RGBMulSub mulsub)
{
	switch (mulsub)
	{
	case RGBMulSub::Combined:
	case RGBMulSub::Texel0:
	case RGBMulSub::Texel1:
	case RGBMulSub::Shade:
	case RGBMulSub::ConvertK4:
		return mulsub;

	default:
		return RGBMulSub::Zero;
	}
}

static RGBMul normalize_combiner(RGBMul mul)
{
	switch (mul)
	{
	case RGBMul::Combined:
	case RGBMul::CombinedAlpha:
	case RGBMul::Texel0:
	case RGBMul::Texel1:
	case RGBMul::Texel0Alpha:
	case RGBMul::Texel1Alpha:
	case RGBMul::Shade:
	case RGBMul::ShadeAlpha:
	case RGBMul::LODFrac:
	case RGBMul::ConvertK5:
		return mul;

	default:
		return RGBMul::Zero;
	}
}

static RGBAdd normalize_combiner(RGBAdd add)
{
	switch (add)
	{
	case RGBAdd::Texel0:
	case RGBAdd::Texel1:
	case RGBAdd::Combined:
	case RGBAdd::One:
	case RGBAdd::Shade:
		return add;

	default:
		return RGBAdd::Zero;
	}
}

static AlphaAddSub normalize_combiner(AlphaAddSub addsub)
{
	switch (addsub)
	{
	case AlphaAddSub::CombinedAlpha:
	case AlphaAddSub::Texel0Alpha:
	case AlphaAddSub::Texel1Alpha:
	case AlphaAddSub::ShadeAlpha:
	case AlphaAddSub::One:
		return addsub;

	default:
		return AlphaAddSub::Zero;
	}
}

static AlphaMul normalize_combiner(AlphaMul mul)
{
	switch (mul)
	{
	case AlphaMul::LODFrac:
	case AlphaMul::Texel0Alpha:
	case AlphaMul::Texel1Alpha:
	case AlphaMul::ShadeAlpha:
		return mul;

	default:
		return AlphaMul::Zero;
	}
}

static void normalize_combiner(CombinerInputsRGB &comb)
{
	comb.muladd = normalize_combiner(comb.muladd);
	comb.mulsub = normalize_combiner(comb.mulsub);
	comb.mul = normalize_combiner(comb.mul);
	comb.add = normalize_combiner(comb.add);
}

static void normalize_combiner(CombinerInputsAlpha &comb)
{
	comb.muladd = normalize_combiner(comb.muladd);
	comb.mulsub = normalize_combiner(comb.mulsub);
	comb.mul = normalize_combiner(comb.mul);
	comb.add = normalize_combiner(comb.add);
}

static void normalize_combiner(CombinerInputs &comb)
{
	normalize_combiner(comb.rgb);
	normalize_combiner(comb.alpha);
}

StaticRasterizationState Renderer::normalize_static_state(StaticRasterizationState state)
{
	if ((state.flags & RASTERIZATION_FILL_BIT) != 0)
	{
		state = {};
		state.flags = RASTERIZATION_FILL_BIT;
		return state;
	}

	if ((state.flags & RASTERIZATION_COPY_BIT) != 0)
	{
		auto flags = state.flags &
		             (RASTERIZATION_COPY_BIT |
		              RASTERIZATION_TLUT_BIT |
		              RASTERIZATION_TLUT_TYPE_BIT |
		              RASTERIZATION_USES_TEXEL0_BIT |
		              RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT |
		              RASTERIZATION_TEX_LOD_ENABLE_BIT |
		              RASTERIZATION_DETAIL_LOD_ENABLE_BIT |
		              RASTERIZATION_PERSPECTIVE_CORRECT_BIT |
		              RASTERIZATION_ALPHA_TEST_BIT);

		auto fmt = state.texture_fmt;
		auto siz = state.texture_size;
		state = {};
		state.flags = flags;
		state.texture_fmt = fmt;
		state.texture_size = siz;
		return state;
	}

	if ((state.flags & (RASTERIZATION_MULTI_CYCLE_BIT | RASTERIZATION_USES_PIPELINED_TEXEL1_BIT)) == 0)
		state.flags &= ~(RASTERIZATION_BILERP_1_BIT | RASTERIZATION_CONVERT_ONE_BIT);

	normalize_combiner(state.combiner[0]);
	normalize_combiner(state.combiner[1]);
	return state;
}

void Renderer::deduce_static_texture_state(unsigned tile, unsigned max_lod_level)
{
	auto &state = stream.static_raster_state;
	state.flags &= ~RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT;
	state.texture_size = 0;
	state.texture_fmt = 0;

	if ((state.flags & RASTERIZATION_FILL_BIT) != 0)
		return;

	auto fmt = tiles[tile].meta.fmt;
	auto siz = tiles[tile].meta.size;

	if ((state.flags & RASTERIZATION_COPY_BIT) == 0)
	{
		// If all tiles we sample have the same fmt and size (common case), we can use a static variant.
		bool uses_texel0 = combiner_uses_texel0(state);
		bool uses_texel1 = combiner_uses_texel1(state);
		bool uses_pipelined_texel1 = combiner_uses_pipelined_texel1(state);
		bool uses_lod_frac = combiner_uses_lod_frac(state);

		if (uses_texel1 && (state.flags & RASTERIZATION_CONVERT_ONE_BIT) != 0)
			uses_texel0 = true;

		state.flags &= ~(RASTERIZATION_USES_TEXEL0_BIT |
		                 RASTERIZATION_USES_TEXEL1_BIT |
		                 RASTERIZATION_USES_PIPELINED_TEXEL1_BIT |
		                 RASTERIZATION_USES_LOD_BIT);
		if (uses_texel0)
			state.flags |= RASTERIZATION_USES_TEXEL0_BIT;
		if (uses_texel1)
			state.flags |= RASTERIZATION_USES_TEXEL1_BIT;
		if (uses_pipelined_texel1)
			state.flags |= RASTERIZATION_USES_PIPELINED_TEXEL1_BIT;
		if (uses_lod_frac || (state.flags & RASTERIZATION_TEX_LOD_ENABLE_BIT) != 0)
			state.flags |= RASTERIZATION_USES_LOD_BIT;

		if (!uses_texel0 && !uses_texel1 && !uses_pipelined_texel1)
			return;

		bool use_lod = (state.flags & RASTERIZATION_TEX_LOD_ENABLE_BIT) != 0;
		bool use_detail = (state.flags & RASTERIZATION_DETAIL_LOD_ENABLE_BIT) != 0;

		bool uses_physical_texel1 = uses_texel1 &&
		                            ((state.flags & RASTERIZATION_CONVERT_ONE_BIT) == 0 ||
		                             (state.flags & RASTERIZATION_BILERP_1_BIT) != 0);

		if (!use_lod)
			max_lod_level = uses_physical_texel1 ? 1 : 0;
		if (use_detail)
			max_lod_level++;
		max_lod_level = std::min(max_lod_level, 7u);

		for (unsigned i = 1; i <= max_lod_level; i++)
		{
			auto &t = tiles[(tile + i) & 7].meta;
			if (t.fmt != fmt)
				return;
			if (t.size != siz)
				return;
		}
	}

	// We have a static format.
	state.flags |= RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT;
	state.texture_fmt = uint32_t(fmt);
	state.texture_size = uint32_t(siz);
}

void Renderer::fixup_triangle_setup(TriangleSetup &setup) const
{
	// If YM is lower than the first sub-scanline we rasterize, we will never observe YM at all.
	// To account for this, fixup here so that YM is out of range.
	// No known content actually triggers this, but some public tests triggered it.
	int start_y = setup.yh & ~(SUBPIXELS_Y - 1);
	if (setup.ym < start_y)
		setup.ym = std::numeric_limits<int16_t>::max();

	if ((stream.static_raster_state.flags & RASTERIZATION_INTERLACE_FIELD_BIT) != 0)
	{
		setup.flags |= (stream.static_raster_state.flags & RASTERIZATION_INTERLACE_FIELD_BIT) ?
		               TRIANGLE_SETUP_INTERLACE_FIELD_BIT : 0;
		setup.flags |= (stream.static_raster_state.flags & RASTERIZATION_INTERLACE_KEEP_ODD_BIT) ?
		               TRIANGLE_SETUP_INTERLACE_KEEP_ODD_BIT : 0;
	}

	// Span size is inclusive, not exclusive.
	// Rasterization is based on X range directly.
	if ((stream.static_raster_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) != 0)
		setup.flags |= TRIANGLE_SETUP_FILL_COPY_RASTER_BIT;
}

void Renderer::validate_draw_state() const
{
	if ((stream.static_raster_state.flags & RASTERIZATION_FILL_BIT) != 0)
	{
		if (fb.fmt == FBFormat::I4)
		{
			validation_iface->report_rdp_crash(ValidationError::Fill4bpp,
			                                   "Attempted to use Fill mode on 4bpp surface.");
		}

		if ((stream.depth_blend_state.flags & DEPTH_BLEND_DEPTH_TEST_BIT) != 0)
		{
			validation_iface->report_rdp_crash(ValidationError::FillDepthTest,
			                                   "Attempted to use Fill mode with depth test.");
		}

		if ((stream.depth_blend_state.flags & DEPTH_BLEND_IMAGE_READ_ENABLE_BIT) != 0)
		{
			validation_iface->report_rdp_crash(ValidationError::FillImageReadEnable,
			                                   "Attempted to use Fill mode with image read enable.");
		}

		if ((stream.depth_blend_state.flags & DEPTH_BLEND_DEPTH_UPDATE_BIT) != 0 &&
		    !constants.use_prim_depth)
		{
			validation_iface->report_rdp_crash(ValidationError::FillDepthWrite,
			                                   "Attempted to use Fill mode with depth write enabled.");
		}
	}
	else if ((stream.static_raster_state.flags & RASTERIZATION_COPY_BIT) != 0)
	{
		if (fb.fmt == FBFormat::RGBA8888)
		{
			validation_iface->report_rdp_crash(ValidationError::Copy32bpp,
			                                   "Attempted to use Copy mode on 32bpp surface.");
		}
	}
}

// Joey64 dev log (env N64_RDP_RECTLOG=<count>; report 431, 2026-12-06): one line for each of the first <count> texture
// rectangles (flip setup) drawing a tile with a pack replacement: position (N64 pixels), s/t and their steps, the tile's
// coordinates (before fixup_triangle_setup; triangles with vertical edges also pass the filter), mask/shift/clamp/mirror, format, the replacement and original sizes, cycle type and filter bits. To see
// how Paper Mario's HUD star bar is drawn piece by piece where the pack's version shows lines between the pieces.
// Off: one test of a static per textured rectangle.
static int joey_rectlog_left()
{
	static int n = [] {
		const char *e = getenv("N64_RDP_RECTLOG");
		return e && *e ? int(strtol(e, nullptr, 0)) : 0;
	}();
	return n;
}
static int joey_rectlog_count;

void Renderer::draw_shaded_primitive(TriangleSetup &setup, const AttributeSetup &attr)
{
	if (validation_iface)
		validate_draw_state();

	if ((setup.flags & TRIANGLE_SETUP_FLIP_BIT) && setup.dxhdy == 0 && setup.dxmdy == 0 && setup.dxldy == 0 &&
	    joey_rectlog_count < joey_rectlog_left())
	{
		const unsigned ti = setup.tile & 7;
		const uint32_t flags = stream.static_raster_state.flags;
		for (unsigned k = 0; k < 2; k++)
		{
			const unsigned i = (ti + k) & 7;
			if (k == 1 && !(flags & RASTERIZATION_MULTI_CYCLE_BIT))
				break;
			if (!tile_replace[i].bits[3])
				continue;
			const auto &r = tile_replace[i].bits;
			const unsigned w = ((r[1] >> 20) & 0xfff) + 1, h = ((r[2] >> 12) & 0xfff) + 1;
			const unsigned ow = (((r[2] >> 24) & 0xff) | (((r[3] >> 12) & 3) << 8)) + 1, oh = ((r[3] >> 14) & 0x3ff) + 1;
			const TileInfo &t = tiles[i];
			LOGI("rectlog %d: tile %u%s x %.2f-%.2f y %.2f-%.2f s %.3f t %.3f dsdx %.4f dtdy %.4f | tile s %.2f-%.2f t %.2f-%.2f"
			     " mask %u/%u shift %u/%u clamp %d/%d mirror %d/%d fmt %d siz %d | rep %ux%u orig %ux%u | %s bilerp %d/%d mid %d\n",
			     joey_rectlog_count, i, k ? " (tile+1)" : "",
			     double(setup.xh >> 13) / 4.0, double(setup.xl >> 13) / 4.0, double(setup.yh) / 4.0, double(setup.yl) / 4.0,
			     double(attr.s >> 16) / 32.0, double(attr.t >> 16) / 32.0, double(attr.dsdx >> 11) / 1024.0,
			     double(attr.dtdy >> 11) / 1024.0,
			     double(t.size.slo & 0xfff) / 4.0, double(t.size.shi & 0xfff) / 4.0, double(t.size.tlo & 0xfff) / 4.0,
			     double(t.size.thi & 0xfff) / 4.0, t.meta.mask_s, t.meta.mask_t, t.meta.shift_s, t.meta.shift_t,
			     int((t.meta.flags & TILE_INFO_CLAMP_S_BIT) != 0), int((t.meta.flags & TILE_INFO_CLAMP_T_BIT) != 0),
			     int((t.meta.flags & TILE_INFO_MIRROR_S_BIT) != 0), int((t.meta.flags & TILE_INFO_MIRROR_T_BIT) != 0),
			     int(t.meta.fmt), int(t.meta.size), w, h, ow, oh,
			     (flags & RASTERIZATION_COPY_BIT) ? "copy" : (flags & RASTERIZATION_MULTI_CYCLE_BIT) ? "2cycle" : "1cycle",
			     int((flags & RASTERIZATION_BILERP_0_BIT) != 0), int((flags & RASTERIZATION_BILERP_1_BIT) != 0),
			     int((flags & RASTERIZATION_SAMPLE_MID_TEXEL_BIT) != 0));
			joey_rectlog_count++;
		}
	}

	if (auto_texture_lod && caps.upscaling > 1 && ordinary_mip(stream.static_raster_state, tiles, setup.tile) &&
	    balanced_footprint(attr, (stream.static_raster_state.flags & RASTERIZATION_PERSPECTIVE_CORRECT_BIT) != 0))
		setup.flags &= ~TRIANGLE_SETUP_NATIVE_LOD_BIT;

	fixup_triangle_setup(setup);

	unsigned num_tiles = compute_conservative_max_num_tiles(setup);
	// Packed: the shader's own count where it's higher (joey_binned_tiles), in the pass total too, so the flush on
	// max_shaded_tiles still keeps the whole pass inside the list.
	if ((joey_work_packed || joey_tile_fit) && !caps.ubershader)
		num_tiles = std::max(num_tiles, joey_binned_tiles(setup));
	if (joey_tile_rows && joey_tile_fit && !caps.ubershader && caps.scale.x == 2 && caps.scale.y == 2 && ssrb_live() &&
		num_tiles >= 24 && !(setup.flags & TRIANGLE_SETUP_FILL_COPY_RASTER_BIT) &&
		(setup.dxhdy || setup.dxldy || setup.dxmdy))
		num_tiles = joey_row_bound(setup, stream.scissor_state, caps.scale, num_tiles);

	// With fit, reserve the conservative count (optionally tightened for sloping triangles), plus a row
	// and a column of slack, so a primitive can never write past the cap.
	if (joey_tile_fit && !caps.ubershader && stream.max_shaded_tiles &&
	    stream.max_shaded_tiles + num_tiles + caps.max_tiles_x + caps.max_tiles_y >
	    caps.max_num_tile_instances)
	{
		joey_flush_why[4].fetch_add(1, std::memory_order_relaxed);
		{ joey_flush_tag = 10; flush_queues(); }
	}
	if (joey_dbox_stats_on() || joey_dbox_on())
		joey_box_add(joey_pass, setup, stream.scissor_state);

#if 0
	// Don't exit early, throws off seeding of noise channels.
	if (!num_tiles)
		return;
#endif

	if (!caps.ubershader)
		stream.max_shaded_tiles += num_tiles;
	joey_tm_last_tiles = num_tiles;

	update_deduced_height(setup);
	stream.span_info_offsets.add(allocate_span_jobs(setup));
	stream.triangle_setup.add(setup);

	if (constants.use_prim_depth)
	{
		auto tmp_attr = attr;
		tmp_attr.z = constants.prim_depth;
		tmp_attr.dzdx = 0;
		tmp_attr.dzde = 0;
		tmp_attr.dzdy = 0;
		stream.attribute_setup.add(tmp_attr);
	}
	else
	{
		stream.attribute_setup.add(attr);
	}

	const auto derived = build_derived_attributes(attr);
	stream.derived_setup.add(derived);
	if (hide_program && !hide_rest && !skip_hide_add)
	{
		const auto t0 = hide_time ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
		const bool pd = constants.use_prim_depth;
		hide.add(setup, pd ? constants.prim_depth : attr.z, pd ? 0 : attr.dzdx, pd ? 0 : attr.dzde, pd ? 0 : attr.dzdy, derived,
		         stream.static_raster_state.flags, stream.depth_blend_state, stream.scissor_state, fb.width,
		         unsigned(stream.triangle_setup.size() - 1));
		if (hide_time)
			hide_count[3] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
		hide_count[4]++;
		hide_pass_prims++;
	}
	if (cover_on())
	{
		const auto t0 = hide_time ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
		const bool pd = constants.use_prim_depth;
		cover.note(setup, pd ? constants.prim_depth : attr.z, pd ? 0 : attr.dzdx, pd ? 0 : attr.dzde, pd ? 0 : attr.dzdy,
		          stream.static_raster_state.flags, stream.depth_blend_state, stream.scissor_state,
		          fb.fmt == FBFormat::RGBA5551 || fb.fmt == FBFormat::RGBA8888,
		          unsigned(stream.triangle_setup.size() - 1));
		if (hide_time)
			cover_count[2] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
		cover_count[3]++;
	}
	stream.scissor_setup.add(stream.scissor_state);

	deduce_static_texture_state(setup.tile & 7, setup.tile >> 3);
	deduce_noise_state();

	InstanceIndices indices = {};
	auto raster_state = normalize_static_state(stream.static_raster_state);
	// Joey64: z is only read by depth_blend for Z compare and Z update; without both the rasterizer leaves it out.
	// PARALLEL_RDP_ZSKIP=1 turns the z skip on (off by default; the host sets it per GPU: on Adreno and Bifrost Malis, off on
	// Valhall, where Yoshi's Story lost 5.6% on the G57). PARALLEL_RDP_ZLATE=1 (dev, off by default: no gain on any GPU
	// measured). Both off builds the stock pipelines.
	static const bool zskip = [] {
		const char *e = getenv("PARALLEL_RDP_ZSKIP");
		bool on = e && e[0] == '1';
		LOGI("z left out without Z compare/update: %s\n", on ? "on" : "off");
		return on;
	}();
	static const bool zlate = [] {
		const char *e = getenv("PARALLEL_RDP_ZLATE");
		bool on = e && e[0] == '1';
		LOGI("z interpolated after shading: %s\n", on ? "on" : "off");
		return on;
	}();
	if ((raster_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) == 0)
	{
		if ((stream.depth_blend_state.flags & (DEPTH_BLEND_DEPTH_TEST_BIT | DEPTH_BLEND_DEPTH_UPDATE_BIT)) == 0)
		{
			if (zskip)
				raster_state.dither |= RASTERIZATION_DITHER_Z_UNUSED_BIT;
		}
		else if (zlate && (raster_state.flags & (RASTERIZATION_USES_TEXEL1_BIT | RASTERIZATION_USES_PIPELINED_TEXEL1_BIT)) == 0)
		{
			// Not for two texels: malioc (Mali-G52) keeps those at 64 registers either way, and the late z costs three loads.
			raster_state.dither |= RASTERIZATION_DITHER_Z_LATE_BIT;
		}
	}

    if (((texel_program && rect_enabled) ||
         (native_strip && fb.fmt == FBFormat::RGBA5551 && fb.addr != fb.depth_addr &&
          // Non-AA bit 0 samples (x,y). A .75 trailing edge includes that last pixel.
          ((setup.xl & 32767) == 24576) && ((setup.yl & 3) == 3) &&
          !(stream.scissor_state.xhi & 3) && !(stream.scissor_state.yhi & 3))) &&
        !texpack_bank && !debug_channel)
    {
        const auto &rs = stream.static_raster_state;
        const auto &db = stream.depth_blend_state;
        const auto &sc = stream.scissor_state;
        const auto &t = tiles[setup.tile & 7];
        const auto &m = t.meta;
        const auto &blend = db.blend_cycles[0];
        uint32_t comb[2];
        memcpy(comb, &rs.combiner[1], sizeof(comb));
        // One-cycle CI8, TLUT RGBA, texel0 pass-through, alpha test against
        // blend color and both dither sources from the stock pixel noise.
        if (rs.flags == 0x3186c010u && rs.dither == 10 &&
            comb[0] == 0x011f0f0fu && comb[1] == 0x01070707u &&
            db.flags == (DEPTH_BLEND_DITHER_ENABLE_BIT | DEPTH_BLEND_IMAGE_READ_ENABLE_BIT | DEPTH_BLEND_FORCE_BLEND_BIT) &&
            db.coverage_mode == CoverageMode::Zap &&
            blend.blend_1a == BlendMode1A::PixelColor && blend.blend_1b == BlendMode1B::PixelAlpha &&
            blend.blend_2a == BlendMode2A::MemoryColor && blend.blend_2b == BlendMode2B::InvPixelAlpha &&
            (setup.flags & ~(TRIANGLE_SETUP_DISABLE_UPSCALING_BIT | TRIANGLE_SETUP_NATIVE_LOD_BIT)) == TRIANGLE_SETUP_FLIP_BIT &&
            !setup.xh && !setup.dxhdy && !setup.dxmdy && !setup.dxldy &&
            setup.xm == setup.xl && setup.xl > 0 && setup.xl <= (1023 << 15) &&
            setup.yh >= 0 && !(setup.yh & 3) && setup.yl > setup.yh && setup.yl <= 4096 &&
            sc.xlo == 0 && sc.ylo <= setup.yh &&
            !attr.s && !attr.t && attr.dsdx == (1<<21) && !attr.dtdx && !attr.dsde &&
            attr.dtde == (1<<21) && !attr.dsdy && attr.dtdy == (1<<21) &&
            m.size == TextureSize::Bpp8 && m.fmt == TextureFormat::CI &&
            !m.shift_s && !m.shift_t && !m.offset && !(m.stride & 7) && m.stride < 512 &&
            !t.size.slo && !t.size.tlo)
        {
            unsigned width = std::min((setup.xl+32767)>>15, (int(sc.xhi)+3)>>2);
            unsigned y0 = unsigned(setup.yh)>>2;
            int rows = ((std::min(int(setup.yl),int(sc.yhi))+3)>>2) - int(y0);
            if (width && rows > 0 && rows < 64 &&
                (!(m.flags & TILE_INFO_CLAMP_S_BIT) || (t.size.shi >> 2) >= width-1) &&
                (!(m.flags & TILE_INFO_CLAMP_T_BIT) || (t.size.thi >> 2) >= unsigned(rows-1)) &&
                (!m.mask_s || (m.mask_s <= 15 && (1u << m.mask_s) >= width)) &&
                (!m.mask_t || (m.mask_t <= 15 && (1u << m.mask_t) >= unsigned(rows))))
            {
                uint32_t bits = width | (y0 << 10) | (unsigned(rows) << 20) | ((m.stride >> 3) << 26);
                if (native_strip)
                    raster_state.dither |= 64u; // CI8 marker in the pipeline key, not the framebuffer dither.
                else
                    indices.padding[0] = uint8_t(constants.blend_color);
                memcpy(indices.padding+1,&bits,4);
                if (++rect_count == 1)
                    LOGI("RG353 rect count %u width %u rows %d stride %u\n",rect_count,width,rows,m.stride);
            }
        }
    }

    if (texel_program && (indices.padding[1] || indices.padding[2] || indices.padding[3] || indices.padding[4]))
        raster_state.texture_fmt |= 0x80000000u;
    // Integral AA rectangle, one-cycle indexed texture and exact horizontal filtering.
    // Preserve the original fallback for any other scissor, gradient, state or blend.
    if (native_strip && !texpack_bank && !debug_channel && fb.fmt == FBFormat::RGBA5551 &&
        fb.addr != fb.depth_addr && stream.static_raster_state.flags == 0x2184c0d4u)
    {
        const auto &rs = stream.static_raster_state;
        const auto &db = stream.depth_blend_state;
        const auto &m = db.blend_cycles[0];
        const auto &sc = stream.scissor_state;
        const auto &t = tiles[0];
        uint32_t comb[2];
        memcpy(comb, &rs.combiner[1], sizeof(comb));
        const int rows = (setup.yl - setup.yh) >> 2;
        if (rs.dither == 3 && comb[0] == 0x05030f01u && comb[1] == 0x05030701u &&
            db.flags == (DEPTH_BLEND_DITHER_ENABLE_BIT | DEPTH_BLEND_AA_BIT) &&
            db.coverage_mode == CoverageMode::Clamp && m.blend_1a == BlendMode1A::PixelColor &&
            m.blend_1b == BlendMode1B::PixelAlpha && m.blend_2a == BlendMode2A::BlendColor &&
            m.blend_2b == BlendMode2B::InvPixelAlpha && setup.tile == 0 &&
            (setup.flags & ~(TRIANGLE_SETUP_DISABLE_UPSCALING_BIT | TRIANGLE_SETUP_NATIVE_LOD_BIT)) == TRIANGLE_SETUP_FLIP_BIT &&
            !setup.dxhdy && !setup.dxmdy && !setup.dxldy && setup.xm == setup.xl &&
            setup.xh >= 0 && setup.xh < setup.xl && setup.xl < (512 << 15) && !((setup.xh | setup.xl) & 32767) &&
            setup.yh >= 0 && setup.yh < 1024 && rows > 0 && rows < 64 && !((setup.yh | setup.yl) & 3) &&
            sc.xlo <= (setup.xh >> 13) && sc.xhi >= (setup.xl >> 13) &&
            sc.ylo <= setup.yh && sc.yhi >= setup.yl &&
            !(attr.s & 65535) && attr.s >= 0 && attr.s < (512 << 21) && !attr.t &&
            attr.dsdx == (1<<21) && !attr.dtdx && !attr.dsde && attr.dtde == (1<<21) &&
            !attr.dsdy && attr.dtdy == (1<<21) && t.meta.size == TextureSize::Bpp8 &&
            t.meta.fmt == TextureFormat::CI && !t.meta.shift_t && !(t.size.tlo & 3))
        {
            uint32_t bounds = unsigned(setup.xh >> 15) | (unsigned(setup.xl >> 15) << 9) |
                              (unsigned(setup.yh >> 2) << 18) | (unsigned(rows) << 26);
            memcpy(indices.padding + 1, &bounds, 4);
            raster_state.dither |= 128u;
            if (native_math && derived.blend_color[3] == 3)
            {
                const auto &k = derived.constants[1];
                bool exact = true;
                for (unsigned i = 0; i < 4; ++i)
                    exact &= k.mulsub[i] == 0 && k.mul[i] == 255 && k.add[i] == 1;
                if (exact)
                {
                    raster_state.dither |= 32u;
                    if (!math_seen)
                        LOGI("native CI8 arithmetic eligible\n");
                    math_seen = true;
                }
            }
            if (!horizontal_seen)
                LOGI("native horizontal CI8 eligible\n");
            horizontal_seen = true;
        }
    }
	if (texpack_bank && !caps.ubershader && pack_plain())
		raster_state.dither |= pack_tile_bits(setup, raster_state);
    indices.static_index = stream.static_raster_state_cache.add(raster_state);
    if (!use_planes && !caps.ubershader && indices.static_index < Limits::MaxStaticRasterizationStates)
        stream.snap_states[indices.static_index] |= ((setup.flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) ? 1 : 2)
                                                 | ((stream.depth_blend_state.flags & DEPTH_BLEND_MULTI_CYCLE_BIT) ? 4 : 0);
	if (!caps.ubershader && indices.static_index < Limits::MaxStaticRasterizationStates)
		stream.state_tiles[indices.static_index] += joey_tm_last_tiles;
	if (joey_tilemem_log_on() && indices.static_index < Limits::MaxStaticRasterizationStates)
		joey_tm_state_bound[indices.static_index] += joey_tm_last_tiles;
	// Packed fallback only. Byte 3 is otherwise unused here (texel_program
	// requires native storage). The ordinary pixel loop retains draw order.
	if (native_blend && !texel_program && !texpack_bank && !debug_channel &&
	    fb.fmt == FBFormat::RGBA5551 && fb.addr != fb.depth_addr &&
	    !(raster_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT | RASTERIZATION_MULTI_CYCLE_BIT)))
	{
		const auto &db = stream.depth_blend_state;
		const auto &m = db.blend_cycles[0];
		if (m.blend_1a == BlendMode1A::PixelColor && m.blend_1b == BlendMode1B::PixelAlpha &&
		    m.blend_2b == BlendMode2B::InvPixelAlpha)
		{
			if (db.flags == (DEPTH_BLEND_DITHER_ENABLE_BIT | DEPTH_BLEND_AA_BIT) &&
			    db.coverage_mode == CoverageMode::Clamp && m.blend_2a == BlendMode2A::BlendColor)
				indices.padding[0] = 1;
			if (db.flags == (DEPTH_BLEND_DITHER_ENABLE_BIT | DEPTH_BLEND_FORCE_BLEND_BIT | DEPTH_BLEND_IMAGE_READ_ENABLE_BIT) &&
			    db.coverage_mode == CoverageMode::Zap && m.blend_2a == BlendMode2A::MemoryColor)
				indices.padding[0] = 2;
			native_prims += indices.padding[0] != 0;
			if (indices.padding[0] && !(blend_seen & indices.padding[0]))
			{
				blend_seen |= indices.padding[0];
				LOGI("native blend eligible %u\n", unsigned(indices.padding[0]));
			}
		}
	}
	// Joey64: 2D and other primitives drawn at native resolution are shaded once an N64 pixel. The depth blend of an
	// upscaled pass reads their dither by sample (memory_interfacing.h); in a pass at 1x these bits do nothing.
	DepthBlendState blend_state = stream.depth_blend_state;
	const auto &shade_state = stream.static_raster_state;
	const bool native_size = (setup.flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) != 0 &&
	                         (shade_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) == 0;
	if (fine_dither && native_size)
		blend_state.flags |= fine_dither_flags();
	if (seen_frame)
	{
		DepthBlendState seen = stream.depth_blend_state;
		if (native_size)
			seen.flags |= fine_dither_flags();
		seen_fine.add(seen.flags);
		if (fb.fmt == FBFormat::RGBA5551 && fb.addr != fb.depth_addr &&
		    !(shade_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)))
			seen_fine.simple |= simple_blend_of(seen) != 0;
	}
	if (simple_blend && fb.fmt == FBFormat::RGBA5551 && fb.addr != fb.depth_addr &&
	    !(shade_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)))
	{
		indices.padding[0] = simple_blend_of(blend_state);
		simple_prims += indices.padding[0] != 0;
	}
	indices.depth_blend_index = stream.depth_blend_state_cache.add(blend_state);
	indices.tile_instance_index = uint8_t(stream.tmem_upload_infos.size());
    if (!memo_on)
    {
	for (unsigned i = 0; i < 8; i++)
	{
		if (tile_replace[i].bits[3])
		{
			// Joey64 texture packs: the replacement rides in the tile's unused coordinate bits.
			TileInfo t = tiles[i];
			t.size.slo |= tile_replace[i].bits[0];
			t.size.shi |= tile_replace[i].bits[1];
			t.size.tlo |= tile_replace[i].bits[2];
			t.size.thi |= tile_replace[i].bits[3];
			indices.tile_indices[i] = stream.tile_info_state_cache.add(t);
		}
		else
			indices.tile_indices[i] = stream.tile_info_state_cache.add(tiles[i]);
	}
    }
    else
    {
        static_assert(sizeof(indices.tile_indices) == sizeof(memo_tiles), "tile layout");
        memcpy(indices.tile_indices, memo_tiles, sizeof(memo_tiles));
        unsigned pending = memo_dirty;
        while (pending)
        {
            unsigned i = unsigned(__builtin_ctz(pending));
            pending &= pending - 1;
		if (tile_replace[i].bits[3])
		{
			// Joey64 texture packs: the replacement rides in the tile's unused coordinate bits.
			TileInfo t = tiles[i];
			t.size.slo |= tile_replace[i].bits[0];
			t.size.shi |= tile_replace[i].bits[1];
			t.size.tlo |= tile_replace[i].bits[2];
			t.size.thi |= tile_replace[i].bits[3];
			indices.tile_indices[i] = stream.tile_info_state_cache.add(t);
		}
		else
			indices.tile_indices[i] = stream.tile_info_state_cache.add(tiles[i]);
        }
        if (memo_dirty)
            memcpy(memo_tiles, indices.tile_indices, sizeof(memo_tiles));
        memo_hits += 8 - __builtin_popcount(memo_dirty);
        memo_dirty = 0;
        if (memo_draws < 1024 && ++memo_draws == 1024)
            LOGI("RG353 tilememo pass %u hits %llu\n",memo_draws,(unsigned long long)memo_hits);
    }
	if (rg353_program)
    {
        const auto n = stream.state_indices.size();
        if (n == 0)
        {
            rg353_prefix = 0;
            rg353_repeated = false;
        }
        // The first state is always index zero. Reject a later occurrence
        // outside the prefix because rasterization is skipped by state.
        if (indices.static_index == 0)
        {
            const auto &db = stream.depth_blend_state;
            if (rg353_prefix == n &&
                db.flags == (DEPTH_BLEND_AA_BIT | DEPTH_BLEND_DITHER_ENABLE_BIT) &&
                db.coverage_mode == CoverageMode::Clamp &&
                db.blend_cycles[0].blend_1a == BlendMode1A::PixelColor)
                ++rg353_prefix;
            else
                rg353_repeated = true;
        }
    }
    if (rg353_bin) rg353_cover(setup, unsigned(stream.state_indices.size()));
    if (overlay_program && stream.state_indices.size() == 0)
        memset(fused_tiles, 0, sizeof(fused_tiles));
    if (overlay_program && (raster_state.texture_fmt & 0x80000000u))
        fused_tiles[indices.static_index] += joey_tm_last_tiles;
    // Capture the assigned state before upload. Reading mapped memory here can stall the CPU.
    if (depth_variant != ExactDepth::Disabled)
    {
        static_assert(sizeof(blend_state) == 16, "depth state layout");
        depth_key.add(unsigned(stream.state_indices.size()), (unsigned(raster_state.flags) >> 12) & 3,
                      indices.depth_blend_index, &blend_state);
    }
    stream.state_indices.add(indices);

	fb.color_write_pending = true;
	if (stream.depth_blend_state.flags & DEPTH_BLEND_DEPTH_UPDATE_BIT)
		fb.depth_write_pending = true;
	pending_primitives++;

	if (need_flush())
		{ joey_flush_tag = 6 + joey_need_flush_why; flush_queues(); }
}

SpanInfoOffsets Renderer::allocate_span_jobs(const TriangleSetup &setup)
{
	int min_active_sub_scanline = std::max(int(setup.yh), int(stream.scissor_state.ylo));
	int min_active_line = min_active_sub_scanline >> 2;

	int max_active_sub_scanline = std::min(setup.yl - 1, int(stream.scissor_state.yhi) - 1);
	int max_active_line = max_active_sub_scanline >> 2;

	if (max_active_line < min_active_line)
		return { 0, 0, -1, 0 };

	// Need to poke into next scanline validation for certain workarounds.
	int height = std::max(max_active_line - min_active_line + 2, 0);
	height = std::min(height, 1024);

	int num_jobs = (height + ImplementationConstants::DefaultWorkgroupSize - 1) / ImplementationConstants::DefaultWorkgroupSize;

	SpanInfoOffsets offsets = {};
	offsets.offset = uint32_t(stream.span_info_jobs.size()) * ImplementationConstants::DefaultWorkgroupSize;
	offsets.ylo = min_active_line;
	offsets.yhi = max_active_line;

	for (int i = 0; i < num_jobs; i++)
	{
		SpanInterpolationJob interpolation_job = {};
		interpolation_job.primitive_index = uint32_t(stream.triangle_setup.size());
		interpolation_job.base_y = min_active_line + ImplementationConstants::DefaultWorkgroupSize * i;
		interpolation_job.max_y = max_active_line + 1;
		stream.span_info_jobs.add(interpolation_job);
	}
	return offsets;
}

void Renderer::update_deduced_height(const TriangleSetup &setup)
{
	int max_active_sub_scanline = std::min(setup.yl - 1, int(stream.scissor_state.yhi) - 1);
	int max_active_line = max_active_sub_scanline >> 2;
	int height = std::max(max_active_line + 1, 0);
	fb.deduced_height = std::max(fb.deduced_height, uint32_t(height));
	// gopher64 parallel-rdp-standalone 6ee5c1132 (MIT, ported 2026-11-21): colour-only draws can make the pass taller
	// without writing depth, so the depth rows written are tracked on their own (see flush_queues).
	bool writes_depth = (stream.depth_blend_state.flags & DEPTH_BLEND_DEPTH_UPDATE_BIT) != 0 &&
	                    (setup.flags & TRIANGLE_SETUP_FILL_COPY_RASTER_BIT) == 0 &&
	                    fb.depth_addr != fb.addr;
	if (writes_depth)
		fb.depth_write_height = std::max(fb.depth_write_height, uint32_t(height));
}

// N64_RDP_TIGHT_BIN=1 (pass_size.tight): the tiles' words are spaced for the triangles this pass has (128, 256, 512 or the
// most), not for the most a pass may have. The binning and the blend of a pass must take the same one.
unsigned Renderer::pass_max_prims() const
{
	return pass_spacing ? pass_spacing : pass_size.prims;
}

// Sets the spacing for the pass about to be recorded: the tight one once its binning and its blends are built. Until then
// they are asked for on the worker and the pass takes the most, which the start has built, so no draw builds any of them.
void Renderer::pick_spacing(Vulkan::CommandBuffer &cmd, bool upscaled)
{
	pass_spacing = 0;
	const unsigned n = unsigned(num_triangles());
	const unsigned size = n <= 128 ? 0 : n <= 256 ? 1 : 2;
	if (!pass_size.tight || n == 0 || n > 512 || (128u << size) >= pass_size.prims)
		return;
	pass_spacing = 128u << size;
#ifndef PARALLEL_RDP_SHADER_DIR
	if (caps.ubershader || caps.force_sync || !pipeline_worker)
		return;
	const bool same_addr = fb.addr == fb.depth_addr;
	const uint64_t bit = uint64_t(1) << ((uint32_t(fb.fmt) * 2 + uint32_t(same_addr)) * 6 + size * 2 + uint32_t(upscaled));
	if (spacing_built & bit)
		return;
	if (upscaled && !use_planes && !quad_ready() && !snap_checked)
		init_snap();

	set_tile_binning_constants(cmd, upscaled);
	uint32_t subgroup_size = 32;
	if (caps.subgroup_tile_binning)
	{
		subgroup_size = device->get_device_features().vk11_props.subgroupSize;
		if (supports_subgroup_size_control(32, subgroup_size))
		{
			cmd.enable_subgroup_size_control(true);
			cmd.set_subgroup_size_log2(true, 5, Util::trailing_zeroes(subgroup_size));
		}
	}
	cmd.set_specialization_constant(0, subgroup_size);
	bool built = program_ready(cmd, lean_program ? lean_program : shader_bank->tile_binning_combined);
	cmd.enable_subgroup_size_control(false);

	// Which of the two blends an upscaled pass takes is only known after its binning, so both have to be there.
	set_depth_blend_constants(cmd, uint32_t(fb.fmt), same_addr, upscaled, upscaled && caps.super_sample_readback);
	built = program_ready(cmd, upscaled ? upscaled_blend() : shader_bank->depth_blend) && built;
	if (upscaled && snap_d && !texpack_bank)
		built = program_ready(cmd, snap_d) && built;
	if (built)
		spacing_built |= bit;
	else
		pass_spacing = 0;
#endif
}

bool Renderer::need_flush() const
{
	bool cache_full =
			stream.static_raster_state_cache.full() ||
			stream.depth_blend_state_cache.full() ||
			(stream.tile_info_state_cache.size() + 8 > Limits::MaxTileInfoStates);

	// Joey64 (2026-12-06 fix for 0c9b6e6): the stream caches hold Limits::MaxPrimitives (512) but the tile-binning
	// buffers and the shaders' MAX_PRIMITIVES take pass_size.prims (joey/pass_size.h), so a pass
	// must flush there: with full() a pass took up to 512 triangles, the ones past 256 were never binned (whole
	// tiles undrawn: Super Mario 64, Banjo-Kazooie, Tony Hawk 2 on the RG 476H, RG 55G1, Pocket Block, Odin 3 Portal)
	// and their binning writes ran past the buffers.
	const unsigned idle_prims = pass_size.idle; // the GPU has nothing to do: it starts drawing instead of waiting for a big pass
	bool triangle_full =
			stream.triangle_setup.size() >= pass_size.prims ||
			(idle_prims != 0 && stream.triangle_setup.size() >= idle_prims &&
			 active_submissions.load(std::memory_order_relaxed) == 0);
	bool span_info_full =
			(stream.span_info_jobs.size() * ImplementationConstants::DefaultWorkgroupSize + Limits::MaxHeight > max_span_setups());
	bool max_shaded_tiles =
			(stream.max_shaded_tiles + joey_tile_reserve(stream.scissor_state) > caps.max_num_tile_instances);

#ifdef VULKAN_DEBUG
	if (cache_full)
		LOGI("Cache is full.\n");
	if (triangle_full)
		LOGI("Triangle is full.\n");
	if (span_info_full)
		LOGI("Span info is full.\n");
	if (max_shaded_tiles)
		LOGI("Shaded tiles is full.\n");
#endif

	joey_need_flush_why = triangle_full ? 1 : cache_full ? 2 : span_info_full ? 3 : 4;
	if (triangle_full)
		joey_flush_why[1].fetch_add(1, std::memory_order_relaxed);
	else if (cache_full)
		joey_flush_why[2].fetch_add(1, std::memory_order_relaxed);
	else if (span_info_full)
		joey_flush_why[3].fetch_add(1, std::memory_order_relaxed);
	else if (max_shaded_tiles)
		joey_flush_why[4].fetch_add(1, std::memory_order_relaxed);

	return cache_full || triangle_full || span_info_full || max_shaded_tiles;
}

template <typename Cache>
void Renderer::RenderBuffersUpdater::upload(Vulkan::CommandBuffer &cmd, Vulkan::Device &device,
                                            const MappedBuffer &gpu, const MappedBuffer &cpu, const Cache &cache,
                                            bool &did_upload)
{
	if (!cache.empty())
	{
		// The primitive streams are already written in place; only the state caches are copied.
		void *mapped = device.map_host_buffer(*cpu.buffer, Vulkan::MEMORY_ACCESS_WRITE_BIT);
		if (mapped != static_cast<const void *>(cache.data()))
			memcpy(mapped, cache.data(), cache.byte_size());
		device.unmap_host_buffer(*cpu.buffer, Vulkan::MEMORY_ACCESS_WRITE_BIT, 0, cache.byte_size());
		if (gpu.buffer != cpu.buffer)
		{
			cmd.copy_buffer(*gpu.buffer, 0, *cpu.buffer, 0, cache.byte_size());
			did_upload = true;
		}
	}
}

void Renderer::RenderBuffersUpdater::upload(Vulkan::Device &device, const Renderer::StreamCaches &caches,
                                            Vulkan::CommandBuffer &cmd)
{
	bool did_upload = false;

	upload(cmd, device, gpu.triangle_setup, cpu.triangle_setup, caches.triangle_setup, did_upload);
	upload(cmd, device, gpu.attribute_setup, cpu.attribute_setup, caches.attribute_setup, did_upload);
	upload(cmd, device, gpu.derived_setup, cpu.derived_setup, caches.derived_setup, did_upload);
	upload(cmd, device, gpu.scissor_setup, cpu.scissor_setup, caches.scissor_setup, did_upload);

	upload(cmd, device, gpu.static_raster_state, cpu.static_raster_state, caches.static_raster_state_cache, did_upload);
	upload(cmd, device, gpu.depth_blend_state, cpu.depth_blend_state, caches.depth_blend_state_cache, did_upload);
	upload(cmd, device, gpu.tile_info_state, cpu.tile_info_state, caches.tile_info_state_cache, did_upload);

	upload(cmd, device, gpu.state_indices, cpu.state_indices, caches.state_indices, did_upload);
	upload(cmd, device, gpu.span_info_offsets, cpu.span_info_offsets, caches.span_info_offsets, did_upload);
	upload(cmd, device, gpu.span_info_jobs, cpu.span_info_jobs, caches.span_info_jobs, did_upload);

	if (did_upload)
	{
		cmd.barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
		            (texel_data_wanted() ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0));
	}
}

void Renderer::update_tmem_instances(Vulkan::CommandBuffer &cmd)
{
	cmd.begin_region("tmem-update");
	cmd.set_storage_buffer(0, 0, *rdram, rdram_offset, rdram_size);
	cmd.set_storage_buffer(0, 1, *tmem);
	cmd.set_storage_buffer(0, 2, *tmem_instances);

	memcpy(cmd.allocate_typed_constant_data<UploadInfo>(1, 0, stream.tmem_upload_infos.size()),
	       stream.tmem_upload_infos.data(),
	       stream.tmem_upload_infos.size() * sizeof(UploadInfo));

	auto count = uint32_t(stream.tmem_upload_infos.size());
#ifdef PARALLEL_RDP_SHADER_DIR
	cmd.set_program("rdp://tmem_update.comp", {{ "DEBUG_ENABLE", debug_channel ? 1 : 0 }});
#else
	cmd.set_program(shader_bank->tmem_update);
#endif

	cmd.push_constants(&count, 0, sizeof(count));
	cmd.set_specialization_constant_mask(1);
	cmd.set_specialization_constant(0, ImplementationConstants::DefaultWorkgroupSize);
    bool rgba = false;
    bool wide = wide_tmem && !debug_channel && !texpack_bank && count != 0;
    for (unsigned i = 0; wide && i < count; ++i)
    {
        const auto &u = stream.tmem_upload_infos.data()[i];
        // One invocation owns exactly one 64-bit word across all snapshots.
        // Aligned TLUT loads splat a single value across all four lanes.
        if (u.tmem_offset & 7) wide = false;
        else if (u.mode == int(UploadMode::TLUT))
            wide = !(u.vram_addr & 1) && u.vram_size == 2 && u.tmem_size >= 0 && u.tmem_size <= 2;

        else if (u.tmem_size == 3)
        {
            // Each pair of 64-bit loads must have identical DXT parity.
            // A power of two up to 32768 divides 65536 into even runs.
            wide = rgba_tmem && u.vram_size == 3 && u.tmem_fmt == 0 && !(u.vram_addr & 3) &&
                   u.mode == int(UploadMode::Block) && u.tmem_stride_words == 0 &&
                   u.width > 0 && u.width <= 1024 && !(u.width & 3) &&
                   u.dxt >= 0 && u.dxt <= 32768 && !(u.dxt & (u.dxt - 1));
            rgba |= wide;
        }
        else
            wide = u.tmem_fmt != int(TextureFormat::YUV) && u.tmem_size == u.vram_size &&
                   (u.vram_size == 1 || u.vram_size == 2) &&
                   !(u.width & 3) && u.height > 0 &&
                   ((u.mode == int(UploadMode::Block) && u.tmem_stride_words == 0) ||
                    (u.mode == int(UploadMode::Tile) && u.tmem_stride_words >= 0 &&
                     !(u.tmem_stride_words & 3)));
    }
    if (wide)
    {
        auto *chosen = rgba ? rgba_tmem : wide_tmem;
        cmd.set_program(chosen);
        if (!caps.force_sync)
        {
            Vulkan::DeferredPipelineCompile compile;
            cmd.extract_pipeline_state(compile);
            if (chosen->get_pipeline(compile.hash).pipeline == VK_NULL_HANDLE)
            {
                if (pipeline_worker && pending_async_pipelines.insert(compile.hash).second)
                {
                    LOGI("RG353 tmem queued\n");
                    pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
                    pipeline_worker->push(std::move(compile));
                }
                wide = false;
                cmd.set_program(shader_bank->tmem_update);
            }
        }
        if (wide && (++wide_passes == 1))
            LOGI("RG353 tmem pass %u uploads %u\n", wide_passes, count);
    }

    if (wide && rgba && (++rgba_passes == 1))
        LOGI("RG353 rgba pass %u uploads %u\n",rgba_passes,count);


	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (caps.timestamp >= 2)
		start_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
	cmd.dispatch((wide ? 512 : 2048) / ImplementationConstants::DefaultWorkgroupSize, 1, 1);
	if (caps.timestamp >= 2)
	{
		end_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval("RDP GPU", std::move(start_ts), std::move(end_ts),
		                               "tmem-update");
	}
	cmd.end_region();
}

void Renderer::submit_span_setup_jobs(Vulkan::CommandBuffer &cmd, bool upscale)
{
	cmd.begin_region("span-setup");
	auto &instance = buffer_instances[buffer_instance];
	cmd.set_storage_buffer(0, 0, *instance.gpu.triangle_setup.buffer);
	cmd.set_storage_buffer(0, 1, *instance.gpu.attribute_setup.buffer);
	cmd.set_storage_buffer(0, 2, *instance.gpu.scissor_setup.buffer);
	cmd.set_storage_buffer(0, 3, *span_setups);

#ifdef PARALLEL_RDP_SHADER_DIR
	cmd.set_program("rdp://span_setup.comp", {{ "DEBUG_ENABLE", debug_channel ? 1 : 0 }});
#else
	cmd.set_program(shader_bank->span_setup);
#endif

	cmd.set_buffer_view(1, 0, *instance.gpu.span_info_jobs_view);
	set_span_setup_constants(cmd, upscale);

	Vulkan::QueryPoolHandle begin_ts, end_ts;
	if (caps.timestamp >= 2)
		begin_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
	cmd.dispatch(num_span_jobs(), 1, 1);
	if (caps.timestamp >= 2)
	{
		end_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval("RDP GPU", std::move(begin_ts), std::move(end_ts), "span-info-jobs");
	}
	cmd.end_region();
}

void Renderer::clear_indirect_buffer(Vulkan::CommandBuffer &cmd)
{
	cmd.begin_region("clear-indirect-buffer");

#ifdef PARALLEL_RDP_SHADER_DIR
	cmd.set_program("rdp://clear_indirect_buffer.comp");
#else
	cmd.set_program(shader_bank->clear_indirect_buffer);
#endif

	cmd.set_storage_buffer(0, 0, *indirect_dispatch_buffer);

	static_assert((Limits::MaxStaticRasterizationStates % ImplementationConstants::DefaultWorkgroupSize) == 0, "MaxStaticRasterizationStates does not align.");
	cmd.set_specialization_constant_mask(1);
	cmd.set_specialization_constant(0, ImplementationConstants::DefaultWorkgroupSize);
	cmd.dispatch(Limits::MaxStaticRasterizationStates / ImplementationConstants::DefaultWorkgroupSize, 1, 1);
	cmd.end_region();
}

// 8x8 native 16-bit framebuffer path. Only normal filtered
// palette draws are eligible. All other draws keep their original tile slots.
void Renderer::rg353_bin_init()
{
    if (caps.upscaling != 1 || caps.ubershader ||
        !caps.supports_small_integer_arithmetic || caps.no_storage_8bit || caps.no_storage_16bit ||
        ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8)
        return;
    static const uint32_t code[] = {
#include "../../joey/cull.inc"
    };
    Vulkan::ResourceLayout layout = {};
    layout.sets[0].storage_buffer_mask = 0xff;
    layout.sets[0].uniform_buffer_mask = 0x300;
    for (unsigned i = 0; i < 10; ++i) layout.sets[0].array_size[i] = 1;
    layout.push_constant_size = 12;
    layout.spec_constant_mask = 0x5e;
    rg353_bin = device->request_program(code, sizeof(code), &layout);
    if (rg353_bin)
    {
        device->tag_program(rg353_bin, "joey.rg353.cut");
        LOGI("RG353 cull available\n");
    }
}

void Renderer::rg353_cover(const TriangleSetup &t, unsigned n)
{
    if (n == 0)
    {
        rg353_limit = 31;
        rg353_count = 0;
        rg353_tiles = 0;
        memset(rg353_cut, 0, sizeof(rg353_cut));
    }
    if (!rg353_limit || n >= 128) return;
    const auto &db = stream.depth_blend_state;
    const auto flags = stream.static_raster_state.flags;
    // Keep every depth writer and all later draws. A depth test can
    // depend on earlier color coverage, so stop before such a dependency.
    if ((db.flags & DEPTH_BLEND_DEPTH_TEST_BIT) ||
        (flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT)))
    {
        rg353_limit = 0;
        return;
    }
    if (db.flags & DEPTH_BLEND_DEPTH_UPDATE_BIT)
        rg353_limit = std::min(rg353_limit, n);
    const unsigned stop = std::min(rg353_limit, n);
    if (!stop || (flags & (RASTERIZATION_ALPHA_TEST_BIT | RASTERIZATION_AA_BIT |
        RASTERIZATION_CVG_TIMES_ALPHA_BIT | RASTERIZATION_MULTI_CYCLE_BIT |
        RASTERIZATION_INTERLACE_FIELD_BIT)) ||
        (t.flags & (TRIANGLE_SETUP_INTERLACE_FIELD_BIT | TRIANGLE_SETUP_FILL_COPY_RASTER_BIT)))
        return;
    if ((db.flags & ~(DEPTH_BLEND_DEPTH_UPDATE_BIT | DEPTH_BLEND_DITHER_ENABLE_BIT)) != DEPTH_BLEND_FORCE_BLEND_BIT)
        return;
    const auto &m = db.blend_cycles[0];
    if (m.blend_1a == BlendMode1A::MemoryColor || m.blend_2a == BlendMode2A::MemoryColor ||
        m.blend_2b == BlendMode2B::MemoryAlpha)
        return;

    rg353_blockers[rg353_count++] = {t, stream.scissor_state, stop};
}

void Renderer::rg353_union()
{
    // Stops are nondecreasing in draw order. The first time a tile is
    // complete in reverse order proves that its entire prefix is hidden.
    uint64_t covered[4096] = {};
    for (unsigned k = rg353_count; k > 0; --k)
    {
        const auto &block = rg353_blockers[k-1];
        const auto &t = block.t;
        const auto &s = block.clip;
        const int start = (std::max(int(t.yh), int(s.ylo)) + 3) >> 2;
        const int end = std::min(512, (std::min(int(t.yl), int(s.yhi)) + 3) >> 2);
        for (int y = start; y < end; ++y)
        {
            int64_t dy = y*4 - (int(t.yh) & ~3);
            int64_t h = t.xh + dy * t.dxhdy;
            int64_t l = y*4 < t.ym ? t.xm + dy * t.dxmdy : t.xl + int64_t(y*4 - t.ym) * t.dxldy;
            if (h < -(1ll<<26) || h >= (1ll<<26) || l < -(1ll<<26) || l >= (1ll<<26))
                continue;
            if (!(t.flags & TRIANGLE_SETUP_FLIP_BIT)) std::swap(h,l);
            const int start_x = (std::max(int(s.xlo) << 13, int(h)) + 32767) >> 15;
            const int end_x = std::min(512, (std::min(int(s.xhi) << 13, int(l)) + 32767) >> 15);
            for (int x = start_x & ~7; x < end_x; x += 8)
            {
                if (start_x >= end_x) break;
                const int slot = (y >> 3)*64 + (x >> 3);
                if (rg353_cut[slot]) continue;
                const unsigned first = unsigned(std::max(0, start_x-x));
                const unsigned last = unsigned(std::min(8, end_x-x));
                covered[slot] |= uint64_t((1u << last) - (1u << first)) << (8*(y & 7));
                if (covered[slot] == ~uint64_t(0))
                {
                    rg353_cut[slot] = uint8_t(block.stop);
                    ++rg353_tiles;
                }
            }
        }
    }
}

void Renderer::rg353_init()
{
    if (caps.upscaling != 1 || caps.ubershader || !caps.supports_small_integer_arithmetic ||
        caps.no_storage_8bit || caps.no_storage_16bit)
        return;
    if (!rg353_program)
    {
        static const uint32_t code[] = {
#include "../../joey/hybrid.inc"
        };
        Vulkan::ResourceLayout layout = {};
        layout.sets[0].storage_buffer_mask = 0x2ff;
        layout.sets[1].storage_buffer_mask = 0x1bf7;
        layout.sets[1].sampled_texel_buffer_mask = 1u << 10;
        layout.sets[2].uniform_buffer_mask = 1;
        for (unsigned set = 0; set < 3; set++)
        {
            auto &s = layout.sets[set];
            unsigned mask = s.storage_buffer_mask | s.sampled_texel_buffer_mask | s.uniform_buffer_mask;
            for (unsigned b = 0; b < 13; b++)
                if (mask & (1u << b)) s.array_size[b] = 1;
        }
        layout.push_constant_size = 24;
        layout.spec_constant_mask = 0xff;
        rg353_program = device->request_program(code, sizeof(code), &layout);
        if (!rg353_program) return;
        device->tag_program(rg353_program, "joey.rg353.overwrite");
    }
}

void Renderer::rg353_bind(Vulkan::CommandBuffer &cmd, unsigned selected, bool force_write_mask)
{
    const auto &st = raster_states()[selected];
    cmd.set_program(rg353_program);
    cmd.set_specialization_constant_mask(0xff);
    cmd.set_specialization_constant(0, st.flags | RASTERIZATION_USE_SPECIALIZATION_CONSTANT_BIT);
    cmd.set_specialization_constant(1, st.combiner[0].rgb);
    cmd.set_specialization_constant(2, st.combiner[0].alpha);
    cmd.set_specialization_constant(3, st.combiner[1].rgb);
    cmd.set_specialization_constant(4, st.combiner[1].alpha);
    cmd.set_specialization_constant(5, st.dither | (st.texture_size << 8u) | (st.texture_fmt << 16u));
    cmd.set_specialization_constant(6, pass_size.prims);
    cmd.set_specialization_constant(7, uint32_t(force_write_mask || !is_host_coherent));
}

int Renderer::rg353_pick(Vulkan::CommandBuffer &cmd)
{
    if (!rg353_program || caps.upscaling != 1 || caps.ubershader || texpack_bank || debug_channel ||
        !caps.supports_small_integer_arithmetic || caps.no_storage_8bit || caps.no_storage_16bit ||
        fb.fmt != FBFormat::RGBA5551 || fb.addr == fb.depth_addr || rdram_size != 8388608 ||
        ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8 ||
        Limits::MaxWidth != 1024)
        return -1;
    const auto *counts = stream.state_tiles;
    int best = -1;
    unsigned largest = 255;
    uint64_t total = 0;
    for (unsigned i = 0; i < num_raster_states(); i++)
    {
        total += counts[i];
        unsigned flags = raster_states()[i].flags;
        if ((flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT | RASTERIZATION_MULTI_CYCLE_BIT)) ||
            !(flags & RASTERIZATION_TLUT_BIT) || !(flags & RASTERIZATION_BILERP_0_BIT))
            continue;
        if (counts[i] > largest)
        {
            largest = counts[i];
            best = int(i);
        }
    }
    if (best != 0 || rg353_repeated ||
        !rg353_prefix || rg353_prefix > 1024 || rg353_prefix > num_triangles())
        return -1;
    // Experimental gate on conservative tile bounds. The mixed depth
    // shader still runs on the draws left on the split path.
    if (uint64_t(largest) * 5 < total * 4)
    {
        if (++rg353_rejected == 1)
            LOGI("RG353 hybrid rejected %u state %d bound %u of %llu\n",
                 rg353_rejected, best, largest, (unsigned long long)total);
        return -1;
    }
    if (!caps.force_sync)
    {
        // Decide before omitting any raster dispatch. A missing pipeline always
        // leaves this entire pass on the original split path.
        if (!pipeline_worker) return -1;
        rg353_bind(cmd, unsigned(best), false);
        Vulkan::DeferredPipelineCompile compile;
        cmd.extract_pipeline_state(compile);
        if (rg353_program->get_pipeline(compile.hash).pipeline == VK_NULL_HANDLE)
        {
            if (pending_async_pipelines.insert(compile.hash).second)
            {
                LOGI("RG353 hybrid queued; keeping split while compiling\n");
                pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
                pipeline_worker->push(std::move(compile));
            }
            return -1;
        }
    }
    if (++rg353_passes == 1)
        LOGI("RG353 hybrid pass %u state %d tiles-bound %u of %llu flags %08x\n",
             rg353_passes, best, largest, (unsigned long long)total, unsigned(raster_states()[best].flags));
    return best;
}

void Renderer::overlay_init()
{
    if (caps.upscaling != 1 || caps.ubershader || !caps.supports_small_integer_arithmetic ||
        caps.no_storage_8bit || caps.no_storage_16bit)
        return;
    if (!overlay_program)
    {
        static const uint32_t code[] = {
#include "../../joey/overlay.inc"
        };
        Vulkan::ResourceLayout layout = {};
        layout.sets[0].storage_buffer_mask = 0x2ff;
        layout.sets[1].storage_buffer_mask = 0x1864;
        layout.sets[1].sampled_texel_buffer_mask = 1u << 10;
        layout.sets[2].uniform_buffer_mask = 1;
        for (unsigned set = 0; set < 3; set++)
        {
            auto &s = layout.sets[set];
            unsigned mask = s.storage_buffer_mask | s.sampled_texel_buffer_mask | s.uniform_buffer_mask;
            for (unsigned b = 0; b < 13; b++)
                if (mask & (1u << b)) s.array_size[b] = 1;
        }
        layout.push_constant_size = 24;
        layout.spec_constant_mask = 0xc0;
        overlay_program = device->request_program(code, sizeof(code), &layout);
        if (!overlay_program) return;
        device->tag_program(overlay_program, "joey.rg353.direct");
        {
            static const uint32_t mixed[] = {
#include "../../joey/overmix.inc"
            };
            overmix_program = device->request_program(mixed, sizeof(mixed), &layout);
            if (overmix_program) device->tag_program(overmix_program, "joey.rg353.overmix");
        }
    }
}

void Renderer::overlay_bind(Vulkan::CommandBuffer &cmd, unsigned selected, bool force_write_mask)
{
    (void)selected;
    cmd.set_program(use_overmix ? overmix_program : overlay_program);
    cmd.set_specialization_constant_mask(0xc0);
    cmd.set_specialization_constant(6, pass_size.prims);
    cmd.set_specialization_constant(7, uint32_t(force_write_mask || !is_host_coherent));
}

int Renderer::overlay_pick(Vulkan::CommandBuffer &cmd)
{
    if (!overlay_program || caps.upscaling != 1 || caps.ubershader || texpack_bank || debug_channel ||
        !caps.supports_small_integer_arithmetic || caps.no_storage_8bit || caps.no_storage_16bit ||
        fb.fmt != FBFormat::RGBA5551 || fb.addr == fb.depth_addr || rdram_size != 8388608 ||
        ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8 ||
        Limits::MaxWidth != 1024)
        return -1;
    const auto *counts = stream.state_tiles;
    int best = -1;
    unsigned largest = 255;
    uint64_t total = 0;
    for (unsigned i = 0; i < num_raster_states(); i++)
    {
        total += counts[i];
        unsigned flags = raster_states()[i].flags;
        if ((flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT | RASTERIZATION_MULTI_CYCLE_BIT)) ||
            !(flags & RASTERIZATION_BILERP_0_BIT))
            continue;
        if ((raster_states()[i].texture_fmt & 0x80000000u) && fused_tiles[i] > largest)
        {
            largest = fused_tiles[i];
            best = int(i);
        }
    }
    if (best < 0 || uint64_t(largest)*4 < total) return -1;
    use_overmix = overmix_program != nullptr;
    const auto &cache = stream.depth_blend_state_cache;
    for (size_t i = 0; use_overmix && i < cache.size(); i++)
    {
        const auto &state = cache.data()[i];
        uint32_t modes[2];
        static_assert(sizeof(state.blend_cycles) == sizeof(modes), "blend tuple layout");
        memcpy(modes, &state.blend_cycles, sizeof(modes));
        bool multi = (state.flags & DEPTH_BLEND_MULTI_CYCLE_BIT) != 0;
        uint32_t last = modes[multi ? 1 : 0];
        use_overmix = (!multi || modes[0] == 0x02000300u) &&
                      (last == 0x00010000u || last == 0x01010000u);
    }

    if (!caps.force_sync)
    {
        // Decide before omitting any raster dispatch. A missing pipeline always
        // leaves this entire pass on the original split path.
        if (!pipeline_worker) return -1;
        overlay_bind(cmd, unsigned(best), false);
        Vulkan::DeferredPipelineCompile compile;
        cmd.extract_pipeline_state(compile);
        if ((use_overmix ? overmix_program : overlay_program)->get_pipeline(compile.hash).pipeline == VK_NULL_HANDLE)
        {
            if (pending_async_pipelines.insert(compile.hash).second)
            {
                LOGI("RG353 overlay queued; keeping split while compiling\n");
                pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
                pipeline_worker->push(std::move(compile));
            }
            return -1;
        }
    }
    if (use_overmix && (++overmix_passes == 1))
        LOGI("RG353 overmix pass %u\n", overmix_passes);
    if (++overlay_passes == 1)
        LOGI("RG353 overlay pass %u state %d tiles-bound %u of %llu flags %08x\n",
             overlay_passes, best, largest, (unsigned long long)total, unsigned(raster_states()[best].flags));
    return best;
}

void Renderer::init_snap()
{
    snap_checked = true;
    // Indexed counts, adaptive grouping, original blend on single-cycle draws.
    constexpr const char *mode = "4";
    // Dev: N64_SNAP=0 leaves it off, to time a scale without it.
    if (const char *e = getenv("N64_SNAP"); e && e[0] == '0')
        return;
    if (!mode || *mode < '1' || *mode > '5' || caps.ubershader || texpack_bank ||
        debug_channel || caps.scale.any() || (caps.upscaling != 2 && caps.upscaling != 4 && caps.upscaling != 8) ||
        ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8)
        return;
    struct Blob { const uint32_t *data; size_t size; };
#include "snap.inc"
    unsigned i = caps.no_storage_16bit ? 3 : caps.no_storage_8bit ? 2 : caps.supports_small_integer_arithmetic ? 0 : 1;
    auto rl = shader_bank->rasterizer->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
    if (texel_data)
    {
        // The bank's rasterizer reads texel buffers; these programs read storage buffers.
        rl.sets[0].storage_buffer_mask |= TexelDataMask;
        rl.sets[0].sampled_texel_buffer_mask &= ~TexelDataMask;
    }
    auto dl = shader_bank->depth_blend->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
    auto plain_layout = dl;
    snap_audit = *mode == '2';
    if (snap_audit) {
        rl.sets[1].storage_buffer_mask |= 2;
        rl.sets[1].array_size[1] = 1;
    } else {
        dl.sets[1].storage_buffer_mask |= 1;
        dl.sets[1].array_size[0] = 1;
        size_t size;
        const uint32_t *code = upscaled_blend_code(2, i, size);
        snap_d = device->request_program(code, size, &dl);
        if (!snap_d) return;
    }
    auto a = snap_audit ? audit[i] : compact[i];
    snap_r = device->request_program(a.data,a.size,&rl);
    if (!snap_r) { snap_d = nullptr; return; }
    if (*mode >= '3') {
        rl.sets[1].storage_buffer_mask |= 2;
        rl.sets[1].array_size[1] = 1;
        // Select a uvec4 in the shader. A 16-byte stride need not be a legal SSBO offset.
        rl.push_constant_size = sizeof(uint32_t);
        snap_p = device->request_program(packed[i].data,packed[i].size,&rl);
        Vulkan::ResourceLayout cl = {};
        cl.sets[0].storage_buffer_mask = 3;
        cl.sets[0].array_size[0] = cl.sets[0].array_size[1] = 1;
        // Joey64 (2026-12-21): each state's count in its own aligned slot, bound as the packed rasterizer's count buffer, so
        // its push constant (the index) stays 0. With a new index before each dispatch, back-to-back dispatches on the
        // Adreno 722 left most of a state's tiles unshaded (New Tetris at 4x, every other frame).
        // N64_SNAP_SLOTS=0: the old way.
        {
            const char *e = getenv("N64_SNAP_SLOTS");
            const VkDeviceSize a = device->get_gpu_properties().limits.minStorageBufferOffsetAlignment;
            snap_slot = e && *e == '0' ? 0 : uint32_t(std::max<VkDeviceSize>(1,(a + 15) / 16));
            LOGI("Snap counts: %s\n",snap_slot ? "a slot a state" : "indexed by push constant");
        }
        cl.push_constant_size = snap_slot ? 12 : 8;
        static const uint32_t slot_code[] = {
#include "../../joey/snap_slots.inc"
        };
        snap_count = snap_slot ? device->request_program(slot_code,sizeof(slot_code),&cl)
                               : device->request_program(counts[0].data,counts[0].size,&cl);
        Vulkan::BufferCreateInfo info = {};
        info.domain = Vulkan::BufferDomain::Device;
        info.size = 16 * Limits::MaxStaticRasterizationStates * VkDeviceSize(snap_slot ? 2 * snap_slot : 1);
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
        snap_args = device->create_buffer(info);
        if (!snap_p || !snap_count || !snap_args) { snap_p = snap_r = snap_d = nullptr; return; }
    }
    adaptive = *mode >= '4';
    const char *opt = getenv("N64_SNAP_WARM");
    warm_demand = *mode == '5' && opt && opt[0] == '1';
    if (*mode == '5') {
        unsigned idx = i * 2 + unsigned(caps.subgroup_depth_blend);
        auto one = oneblend[idx], plain = plainblend[idx];
        snap_single = device->request_program(one.data,one.size,&dl);
        plain_single = device->request_program(plain.data,plain.size,&plain_layout);
    }
    // Joey64 (shader-prep 1221): names for the pipeline lists, so a list can carry the snap variants.
    device->tag_program(snap_r, "joey.snap_r");
    if (snap_p) device->tag_program(snap_p, "joey.snap_p");
    if (snap_d) device->tag_program(snap_d, "joey.snap_d");
    if (snap_count) device->tag_program(snap_count, "joey.snap_count");
    LOGI("Snap active mode=%c scale=%u bank=%u subgroup=%u\n",*mode,unsigned(caps.upscaling),i,unsigned(caps.subgroup_depth_blend));
}

// Joey64: joey_adreno.hpp's rule for the dither of native-resolution primitives above 1x (N64_FINE_DITHER=0/1 forces it).
static bool joey_fine_dither_for(Vulkan::Device *device)
{
	const char *name = device->get_gpu_properties().deviceName, *env = getenv("N64_FINE_DITHER");
	const bool on = env && env[0] ? env[0] != '0' : joey_fine_dither_gpu(name);
	LOGI("paraLLEl-RDP: dither by sample above 1x: %s on %s.\n", on ? "on" : "off", name);
	return on;
}

// Passes without a depth comparison draw with programs that don't read the old depth. N64_RDP_DEPTH_SKIP_AT=<factors> as
// N64_RDP_LEAN_AT: at these scales. The app sets it by GPU (GpuRules). N64_RDP_DEPTH_SKIP=0/1 forces it. Programs of their
// own, so the others keep their code and their saved pipelines.
void Renderer::init_depth_skip(bool small_depth)
{
	for (auto &p : depth_skip)
		p = nullptr;
	const char *e = getenv("N64_RDP_DEPTH_SKIP"), *at = getenv("N64_RDP_DEPTH_SKIP_AT");
	const bool on = e && *e ? *e == '1' : at && *at && joey_scale_listed(at, caps.scale.x, caps.scale.y);
	if (!on || half_tiles() || caps.scale.any() || caps.ubershader || debug_channel || (native_blend && !native_depth))
		return;
	const unsigned storage = caps.no_storage_16bit ? 3 : caps.no_storage_8bit ? 2 : caps.supports_small_integer_arithmetic ? 0 : 1;
	auto layout = shader_bank->depth_blend->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
	const char *tags[] = { "joey.depth_skip", "joey.depth_skip_up", "joey.depth_skip_snap" };
	for (unsigned i = 0; i < (caps.upscaling > 1 ? 3u : 1u); i++)
	{
		if (i == 2)
		{
			layout.sets[1].storage_buffer_mask |= 1;
			layout.sets[1].array_size[0] = 1;
		}
		const unsigned kind = i == 2 ? 2 : (i == 1 && fine_dither ? 0 : 3) + unsigned(use_planes);
		size_t size;
		const bool small = small_depth && i == 0;
		const uint32_t *code = depth_skip_code(small ? 5 : kind, small ? 0 : storage, caps.subgroup_depth_blend, size);
		depth_skip[i] = device->request_program(code, size, &layout);
		if (depth_skip[i])
			device->tag_program(depth_skip[i], tags[i]);
	}
	if (native_depth)
	{
		size_t size;
		const uint32_t *code = depth_skip_code(5, 1, caps.subgroup_depth_blend, size);
		depth_skip[3] = device->request_program(code, size, &layout);
		if (depth_skip[3])
			device->tag_program(depth_skip[3], "joey.depth_skip_native");
	}
	LOGI("paraLLEl-RDP: passes without depth tests skip the depth read: native %d up %d snap %d\n",
	     !!depth_skip[0], !!depth_skip[1], !!depth_skip[2]);
}

bool Renderer::is_depth_skip(const Vulkan::Program *program) const
{
	for (auto *p : depth_skip)
		if (p && p == program)
			return true;
	return false;
}

bool Renderer::pass_skips_depth_read() const
{
	const auto &cache = stream.depth_blend_state_cache;
	for (size_t i = 0; i < cache.size(); i++)
		if (cache.data()[i].flags & DEPTH_BLEND_DEPTH_TEST_BIT)
			return false;
	return true;
}

void Renderer::init_fine_blend(bool small_depth)
{
	fine_blend = nullptr;
	fine_dither = caps.upscaling > 1 && joey_fine_dither_for(device);
	init_depth_skip(small_depth);
	if (!fine_dither || caps.scale.any() || caps.ubershader || debug_channel)
		return;
	const unsigned storage = caps.no_storage_16bit ? 3 : caps.no_storage_8bit ? 2 : caps.supports_small_integer_arithmetic ? 0 : 1;
	auto layout = shader_bank->depth_blend->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
	size_t size;
	// N64_RDP_SIMPLE_BLEND_AT=<factors> as N64_RDP_LEAN_AT: at these scales. The app sets it by GPU (GpuRules).
	// N64_RDP_SIMPLE_BLEND=0/1 forces it.
	const char *e = getenv("N64_RDP_SIMPLE_BLEND"), *at = getenv("N64_RDP_SIMPLE_BLEND_AT");
	simple_blend = (e && *e ? *e == '1' : at && *at && joey_scale_listed(at, caps.scale.x, caps.scale.y)) && !texpack_bank;
	LOGI("paraLLEl-RDP: simple blends' own path above 1x: %s\n", simple_blend ? "on" : "off");
	const uint32_t *code = upscaled_blend_code(use_planes ? 1 : 0, storage, size);
	fine_blend = device->request_program(code, size, &layout);
	device->tag_program(fine_blend, "joey.fine_blend");
}

const uint32_t *Renderer::upscaled_blend_code(unsigned kind, unsigned storage, size_t &size) const
{
	return simple_blend ? simple_blend_code(kind, storage, caps.subgroup_depth_blend, size) :
	                      fine_dither_code(kind, storage, caps.subgroup_depth_blend, size);
}

// simple_blend.h's kind of a depth blend state (with its fine dither flags), 0 for none.
uint8_t Renderer::simple_blend_of(const DepthBlendState &state) const
{
	const DepthBlendFlags fine = DEPTH_BLEND_FINE_COLOR_BIT | DEPTH_BLEND_FINE_MATRIX_BIT | DEPTH_BLEND_FINE_INTERLACE_BIT |
	                             DEPTH_BLEND_FINE_ALPHA_FIRST_BIT | DEPTH_BLEND_FINE_ALPHA_LAST_BIT | DEPTH_BLEND_FINE_INVERT_ALPHA_BIT;
	const bool two = (state.flags & DEPTH_BLEND_MULTI_CYCLE_BIT) != 0;
	const auto &first = state.blend_cycles[0], &last = state.blend_cycles[two ? 1 : 0];
	// The first of two cycles may only hand the pixel on: nothing of it, plus all of it.
	if (two && !(first.blend_1b == BlendMode1B::Zero && first.blend_2a == BlendMode2A::PixelColor && first.blend_2b == BlendMode2B::One))
		return 0;
	if (last.blend_1a != BlendMode1A::PixelColor || last.blend_1b != BlendMode1B::PixelAlpha || last.blend_2b != BlendMode2B::InvPixelAlpha)
		return 0;
	const DepthBlendFlags flags = state.flags & ~(fine | DEPTH_BLEND_MULTI_CYCLE_BIT);
	unsigned kind = 0;
	if (flags == (DEPTH_BLEND_DITHER_ENABLE_BIT | DEPTH_BLEND_AA_BIT) && state.coverage_mode == CoverageMode::Clamp)
		kind = 1;
	else if (flags == (DEPTH_BLEND_DITHER_ENABLE_BIT | DEPTH_BLEND_FORCE_BLEND_BIT | DEPTH_BLEND_IMAGE_READ_ENABLE_BIT) &&
	         state.coverage_mode == CoverageMode::Zap && last.blend_2a == BlendMode2A::MemoryColor)
		kind = 2;
	return kind ? uint8_t(kind | ((state.flags & fine) >> 9) << 2) : 0;
}

Vulkan::Program *Renderer::upscaled_blend() const
{
	return fine_blend ? fine_blend : shader_bank->depth_blend;
}

// fine_dither.h: how the current state's dither reaches the blend when it is shaded once an N64 pixel.
DepthBlendFlags Renderer::fine_dither_flags() const
{
	const unsigned rgb_mode = (stream.static_raster_state.dither >> 2) & 3, alpha_mode = stream.static_raster_state.dither & 3; // dither.h
	DepthBlendFlags fine = 0;
	if (rgb_mode < 2 && (stream.depth_blend_state.flags & DEPTH_BLEND_DITHER_ENABLE_BIT) != 0)
		fine |= DEPTH_BLEND_FINE_COLOR_BIT;
	if (alpha_mode < 2)
	{
		// Only the blender reads these alphas. A pixel alpha made from coverage or a key has no dither in it.
		const bool pixel_dither = (stream.static_raster_state.flags & (RASTERIZATION_ALPHA_CVG_SELECT_BIT | RASTERIZATION_KEY_ENABLE_BIT)) == 0;
		const unsigned cycles = (stream.depth_blend_state.flags & DEPTH_BLEND_MULTI_CYCLE_BIT) != 0 ? 2 : 1;
		for (unsigned i = 0; i < cycles; i++)
		{
			const BlendMode1B alpha = stream.depth_blend_state.blend_cycles[i].blend_1b;
			if (alpha == BlendMode1B::ShadeAlpha || (alpha == BlendMode1B::PixelAlpha && pixel_dither))
				fine |= i + 1 == cycles ? DEPTH_BLEND_FINE_ALPHA_LAST_BIT : DEPTH_BLEND_FINE_ALPHA_FIRST_BIT;
		}
		if (fine && alpha_mode == 1)
			fine |= DEPTH_BLEND_FINE_INVERT_ALPHA_BIT;
	}
	if (fine && (rgb_mode & 1))
		fine |= DEPTH_BLEND_FINE_MATRIX_BIT;
	if (fine && (stream.static_raster_state.flags & RASTERIZATION_INTERLACE_FIELD_BIT) != 0)
		fine |= DEPTH_BLEND_FINE_INTERLACE_BIT;
	return fine;
}

void Renderer::FineFlags::add(uint32_t flags)
{
	const uint32_t alphas = DEPTH_BLEND_FINE_ALPHA_FIRST_BIT | DEPTH_BLEND_FINE_ALPHA_LAST_BIT;
	if (!(flags & (alphas | DEPTH_BLEND_FINE_COLOR_BIT)))
		return;
	any |= flags;
	colour_all &= flags;
	if (flags & alphas)
		alpha_all &= flags;
}

// fine_dither.h's bits of constant 7: the flags the pass's primitives have, and whether those with any share one pattern.
uint32_t Renderer::FineFlags::bits() const
{
	const uint32_t plain = simple ? 1u << 24 : 0u;
	const uint32_t alphas = DEPTH_BLEND_FINE_ALPHA_FIRST_BIT | DEPTH_BLEND_FINE_ALPHA_LAST_BIT;
	const uint32_t pattern = DEPTH_BLEND_FINE_MATRIX_BIT | DEPTH_BLEND_FINE_INTERLACE_BIT, invert = DEPTH_BLEND_FINE_INVERT_ALPHA_BIT;
	const uint32_t have = any & (alphas | pattern | invert | DEPTH_BLEND_FINE_COLOR_BIT);
	if (!have)
		return plain;
	if (((have ^ colour_all) & pattern) == 0 && (!(have & alphas) || ((have ^ alpha_all) & invert) == 0))
		return plain | (have >> 9) << 17 | 1u << 23;
	return plain | ((have & ~(pattern | invert)) >> 9) << 17;
}

uint32_t Renderer::pass_fine_bits() const
{
	FineFlags flags;
	flags.simple = simple_prims != 0;
	const auto &cache = stream.depth_blend_state_cache;
	for (size_t i = 0; i < cache.size(); i++)
		flags.add(cache.data()[i].flags);
	return flags.bits();
}

SeenShaders seen_shaders;

static uint32_t seen_now()
{
	return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
	    std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Between two frames, with the command thread idle.
void Renderer::next_seen_frame()
{
	seen_frame = ++seen_frames % 8 == 0 && seen_shaders.on.load(std::memory_order_relaxed) && !texpack_bank &&
	             !caps.ubershader && !debug_channel;
}

// The pass about to be drawn, for a renderer of another scale: its states without what only this scale has.
void Renderer::note_seen_pass()
{
	SeenRaster rasters[2 * Limits::MaxStaticRasterizationStates];
	SeenBlend blends[2];
	uint64_t total = 0, native = 0;
	for (size_t i = 0; i < num_raster_states(); i++)
	{
		total += stream.state_tiles[i];
		if ((stream.snap_states[i] & 3) == 1)
			native += stream.state_tiles[i];
	}
	bool no, yes;
	seen_grouping(native, total, caps.scale.samples(), no, yes);
	size_t count = 0, num_blends = 0;
	for (unsigned grouped = no ? 0 : 1; grouped < (yes ? 2u : 1u); grouped++)
	{
		for (size_t i = 0; i < num_raster_states(); i++)
		{
			const auto &state = raster_states()[i];
			// Bits 5 to 7 mark draws only the native rasterizer shortens, but for z interpolated late (N64_RDP_NATIVE_BLEND).
			SeenRaster &seen = rasters[count++];
			seen.flags = uint32_t(state.flags);
			static_assert(sizeof(seen.combiner) == sizeof(state.combiner), "The constants 3 to 6 of a rasterizer state.");
			memcpy(seen.combiner, state.combiner, sizeof(seen.combiner));
			seen.dither = (uint32_t(state.dither) & 0x1fu) | (state.texture_size << 8u) | (state.texture_fmt << 16u);
			seen.grouped = grouped != 0;
			seen.native = (stream.snap_states[i] & 3) == 1;
		}
		blends[num_blends++] = { uint32_t(fb.fmt), seen_fine.bits(), fb.addr == fb.depth_addr, pass_skips_depth_read(), grouped != 0 };
	}
	seen_shaders.pass(rasters, count, blends, num_blends, seen_now());
}

// queue_shaders: [list]'s first [known] are wanted whatever the play draws. Behind them, the variants for what it drew with in
// the last ten seconds, then at the end those of before. Returns how many of the first kind it put in.
unsigned Renderer::seen_pipelines(std::vector<Vulkan::DeferredPipelineCompile> &list, size_t known)
{
	static const bool on = [] { const char *e = getenv("N64_SWITCH_SEEN"); return !(e && e[0] == '0'); }();
	if (!on || texpack_bank || caps.ubershader || debug_channel || use_planes || quad_ready())
		return 0;
	const uint32_t now = seen_now(), recent = 10000;
	std::vector<SeenRaster> rasters;
	std::vector<SeenBlend> blends;
	const size_t recent_rasters = seen_shaders.rasters(rasters, now, recent), recent_blends = seen_shaders.blends(blends, now, recent);
	std::unordered_set<Util::Hash> have;
	for (auto &c : list)
		have.insert(c.hash);
	std::vector<Vulkan::DeferredPipelineCompile> first, after;
	auto cmd_handle = device->request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
	auto &cmd = *cmd_handle;
	const auto add = [&](Vulkan::Program *program, bool soon) {
		cmd.set_program(program);
		Vulkan::DeferredPipelineCompile compile;
		cmd.extract_pipeline_state(compile);
		if (compile.program && compile.program->get_pipeline(compile.hash).pipeline == VK_NULL_HANDLE &&
		    have.insert(compile.hash).second)
			(soon ? first : after).push_back(std::move(compile));
	};
	const bool upscaled = caps.upscaling > 1;
	// The blends first: every pass has one. At 1x they have no variants of their own.
	for (size_t i = 0; upscaled && i < blends.size(); i++)
	{
		const auto &b = blends[i];
		const bool snapped = b.grouped && snap_r;
		auto *skip = b.no_depth && !b.same_addr ? depth_skip[snapped && snap_d ? 2 : 1] : nullptr;
		if (!fine_dither)
			continue;
		set_depth_blend_constants(cmd, b.fmt, b.same_addr, true, caps.super_sample_readback);
		cmd.set_specialization_constant(7, depth_blend_scaling | (skip ? uint32_t(DepthSkipBit) : 0u) |
		                                   (simple_blend ? b.fine : b.fine & ~(1u << 24)));
		add(skip ? skip : snapped && snap_d ? snap_d : upscaled_blend(), i < recent_blends);
	}
	for (size_t i = 0; i < rasters.size(); i++)
	{
		const auto &r = rasters[i];
		cmd.set_specialization_constant_mask(0xff);
		cmd.set_specialization_constant(0, ImplementationConstants::TileWidth);
		cmd.set_specialization_constant(1, group_height());
		cmd.set_specialization_constant(2, r.flags | RASTERIZATION_USE_SPECIALIZATION_CONSTANT_BIT | raster_scale_log2_bits(upscaled));
		for (unsigned k = 0; k < 4; k++)
			cmd.set_specialization_constant(3 + k, r.combiner[k]);
		cmd.set_specialization_constant(7, r.dither | raster_scale_any_bits(upscaled));
		auto *program = shader_bank->rasterizer;
		if (upscaled && r.grouped && snap_r)
			program = snap_p && r.native ? snap_p : snap_r;
		else if (upscaled && r.grouped && group_r && r.native)
			program = group_r;
		add(program, i < recent_rasters);
	}
	cmd.set_specialization_constant_mask(0);
	device->submit(cmd_handle);
	const unsigned soon = unsigned(first.size());
	list.insert(list.begin() + known, std::make_move_iterator(first.begin()), std::make_move_iterator(first.end()));
	list.insert(list.end(), std::make_move_iterator(after.begin()), std::make_move_iterator(after.end()));
	return soon;
}

// Device::resolve_pipeline_record, but a list learned before the upscaled passes had their own depth blend names the
// bank's for them.
bool Renderer::resolve_record(const Vulkan::PipelineRecord &record, Vulkan::DeferredPipelineCompile &compile) const
{
	// Only the learned list is filtered here. The known set, the saved
	// records and a draw's own pipeline requests are unchanged.
	static const bool keep = [] { const char *e = getenv("N64_RDP_PREBUILD_UNUSED"); return e && *e == '1'; }();
	if (!keep && (record.spec_masks & 0x80u) && other_blend_scale(record.spec_constants[7], caps.scale) &&
	    ((fine_blend && record.program_hash == fine_blend->get_tag()) ||
	     (snap_d && record.program_hash == snap_d->get_tag())))
		return false;

	if (fine_blend && record.program_hash == shader_bank->depth_blend->get_tag() &&
	    ((record.spec_constants[7] >> 1) & 0x7f) != 0)
	{
		Vulkan::PipelineRecord upscaled = record;
		upscaled.program_hash = fine_blend->get_tag();
		upscaled.spec_constants[7] |= FineBitsAny;
		return device->resolve_pipeline_record(upscaled, compile);
	}
	return device->resolve_pipeline_record(record, compile);
}

void Renderer::init_group(Vulkan::Program *program)
{
	group_r = nullptr;
	const char *e = getenv("N64_SNAP");
	if (half_tiles() || !program || (e && e[0] == '0') || caps.ubershader || debug_channel || ImplementationConstants::TileWidth != 8 ||
	    ImplementationConstants::TileHeight != 8)
		return;
	// With two samples a pixel there is too little to share: Perfect Dark at 1x2 on an Adreno 613 shades 17.6 ms a frame
	// without it and 20.1 with. Dev: N64_GROUP_MIN=<samples>.
	const char *least = getenv("N64_GROUP_MIN");
	if (caps.scale.samples() < unsigned(least ? atoi(least) : 6))
		return;
	// The most N64 pixels an 8-sample tile touches in one direction (rasterizer.comp's GROUP_X / GROUP_Y).
	auto pixels = [](unsigned f) { return 8 % f == 0 ? 8 / f : (f + 6) / f + 1; };
	group_tiles = 64 / (pixels(caps.scale.x) * pixels(caps.scale.y));
	Vulkan::ResourceLayout layout = {};
	layout.sets[0].storage_buffer_mask = 3;
	layout.sets[0].array_size[0] = layout.sets[0].array_size[1] = 1;
	layout.push_constant_size = 12;
	static const uint32_t code[] = {
#include "../../joey/snap_slots.inc"
	};
	const VkDeviceSize align = device->get_gpu_properties().limits.minStorageBufferOffsetAlignment;
	snap_slot = uint32_t(std::max<VkDeviceSize>(1, (align + 15) / 16));
	snap_count = device->request_program(code, sizeof(code), &layout);
	Vulkan::BufferCreateInfo info = {};
	info.domain = Vulkan::BufferDomain::Device;
	info.size = 16 * Limits::MaxStaticRasterizationStates * VkDeviceSize(2 * snap_slot);
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
	snap_args = device->create_buffer(info);
	if (!snap_count || !snap_args)
		return;
	group_r = program;
	device->tag_program(group_r, "joey.group_r");
	device->tag_program(snap_count, "joey.snap_count");
	LOGI("grouped 2D: on at %ux%u, %u tiles a workgroup\n", caps.scale.x, caps.scale.y, group_tiles);
}

bool Renderer::quad_ready()
{
	// N64_RDP_QUAD=<n>: from n x upscaling up (1 means 4); unset or 0 off. Read once.
	static const unsigned from = [] {
		const char *e = getenv("N64_RDP_QUAD");
		unsigned v = e ? unsigned(strtoul(e, nullptr, 0)) : 0u;
		return v == 1 ? 4u : v;
	}();
	if (from == 0 || caps.upscaling < from || caps.upscaling < 2 || caps.scale.any() || quad_failed)
		return false;
	if (texpack_bank || caps.no_storage_8bit || caps.no_storage_16bit || debug_channel ||
	    ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8)
		return false;
	if (!quad_program)
	{
#include "../../joey/rasterizer_quad.inc"
		Vulkan::ResourceLayout layout;
		if (caps.supports_small_integer_arithmetic)
		{
			layout.unserialize(quad_rasterizer_refl1, sizeof(quad_rasterizer_refl1));
			quad_program = device->request_program(quad_rasterizer_spirv1, sizeof(quad_rasterizer_spirv1), &layout);
		}
		else
		{
			layout.unserialize(quad_rasterizer_refl0, sizeof(quad_rasterizer_refl0));
			quad_program = device->request_program(quad_rasterizer_spirv0, sizeof(quad_rasterizer_spirv0), &layout);
		}
		static const uint32_t count_code[] = {
#include "../../joey/quad_count.inc"
		};
		Vulkan::ResourceLayout count_layout;
		count_layout.sets[0].storage_buffer_mask = 3;
		count_layout.sets[0].array_size[0] = 1;
		count_layout.sets[0].array_size[1] = 1;
		count_layout.push_constant_size = sizeof(uint32_t);
		quad_count_program = device->request_program(count_code, sizeof(count_code), &count_layout);
		device->tag_program(quad_program, "joey.quad_rasterizer");
		device->tag_program(quad_count_program, "joey.quad_count");

		Vulkan::BufferCreateInfo info = {};
		info.size = 4 * sizeof(uint32_t) * Limits::MaxStaticRasterizationStates;
		info.domain = Vulkan::BufferDomain::Device;
		info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
		quad_indirect = device->create_buffer(info);
		if (!quad_program || !quad_count_program || !quad_indirect)
		{
			quad_failed = true;
			LOGE("quad shading: the programs didn't build; shading every upscaled pixel.\n");
			return false;
		}
		device->set_name(*quad_indirect, "quad-indirect-dispatch-buffer");
		LOGI("quad shading: textures and shade once per 2x2 block at %ux (N64_RDP_QUAD)\n", caps.upscaling);
	}
	return true;
}

// A variant a second draw asks for moves to the front of the worker's queue: it is in use, others asked for once may not
// come again. N64_RDP_REUSE_AT=<factors> as N64_RDP_LEAN_AT: at these scales. The app sets it by GPU (GpuRules).
// N64_RDP_REUSE=0/1 forces it. Only draws after the launch wait count, not the lists built ahead; with pre-build off, which
// has no wait, only once the first general rasterizer is built.
void Renderer::reuse_variant(const Vulkan::DeferredPipelineCompile &compile)
{
	if (reuse_first < 0)
	{
		const char *e = getenv("N64_RDP_REUSE"), *at = getenv("N64_RDP_REUSE_AT");
		reuse_first = e && *e ? *e == '1' : at && *at && joey_scale_listed(at, caps.scale.x, caps.scale.y);
		LOGI("paraLLEl-RDP: programs asked for again are built first: %s\n", reuse_first ? "on" : "off");
	}
	if (!reuse_first || !pipeline_worker || !compile.hash ||
	    !(pipeline_worker_may_idle.load(std::memory_order_acquire) ||
	      (cbef_general_only && !cbef_early_key.load(std::memory_order_acquire))))
		return;
	pipeline_worker->promote([&](const Vulkan::DeferredPipelineCompile &item) {
		return item.hash == compile.hash && item.program == compile.program;
	});
}

// Sets program when its pipeline for the state set on cmd is built; else asks the worker for it and returns false.
bool Renderer::program_ready(Vulkan::CommandBuffer &cmd, Vulkan::Program *program, bool draw)
{
	cmd.set_program(program);
	if (caps.force_sync)
		return true;
	Vulkan::DeferredPipelineCompile compile;
	cmd.extract_pipeline_state(compile);
	if (program->get_pipeline(compile.hash).pipeline != VK_NULL_HANDLE)
		return true;
	if (pipeline_worker && pending_async_pipelines.insert(compile.hash).second)
	{
		pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
		pipeline_worker->push(std::move(compile));
	}
	else if (draw)
		reuse_variant(compile);
	return false;
}

namespace
{
#include "../../joey/single_cycle.inc"
#include "../../joey/single_any.inc"
}

namespace
{
#include "../../joey/pack.inc"
}
#include "pack.inc"

void Renderer::set_single_bank(unsigned bank)
{
	// N64_RDP_SINGLE_FALLBACK_AT=<factors> as N64_RDP_LEAN_AT: at these scales. The app sets it by GPU (GpuRules).
	// N64_RDP_SINGLE_FALLBACK=0/1 forces it.
	const char *env = getenv("N64_RDP_SINGLE_FALLBACK"), *at = getenv("N64_RDP_SINGLE_FALLBACK_AT");
	single_enabled = env && *env ? *env == '1' : at && *at && joey_scale_listed(at, caps.scale.x, caps.scale.y);
	single_bank = bank;
	if (single_enabled)
		LOGI("single fallback: enabled, bank %u, after 120 scanouts\n", bank);
}

// Never add work to launch preparation. Submit only after real pictures, behind
// existing work. Each helper uses its parent's layout and general constants.
void Renderer::queue_single_fallbacks(Vulkan::CommandBuffer &cmd, bool upscaling)
{
#ifndef PARALLEL_RDP_SHADER_DIR
	if (single_frames.load(std::memory_order_relaxed) < 120 || !pipeline_worker ||
	    caps.force_sync || caps.ubershader || texpack_bank || debug_channel ||
	    upscaling != (caps.upscaling > 1))
		return;
	single_started = true;
	const auto start = std::chrono::steady_clock::now();
	// Steps other than 1x, 2x, 4x and 8x: the same helper of the any-scale rasterizer, which has no snap programs.
	const uint32_t any_bits = raster_scale_any_bits(upscaling);
	const size_t size = any_bits ? single_any_size : single_size;
	std::vector<uint32_t> words(size / 4);
	if (ZSTD_decompress(words.data(), size, any_bits ? single_any_packed : single_packed,
	                    any_bits ? single_any_bytes : single_bytes) != size)
	{
		LOGE("single fallback: decode failed\n");
		return;
	}
	const unsigned snap = caps.no_storage_16bit ? 3 : caps.no_storage_8bit ? 2 :
	                      caps.supports_small_integer_arithmetic ? 0 : 1;
	// The 16-bit bank can read setup and texture memory through texel buffers.
	// Its temporary helper must use the same descriptor types as its parent.
	const unsigned modules[] = { single_bank == 2 && texel_data ? 15u : single_bank, 7 + snap, 11 + snap };
	Vulkan::Program *sources[] = { shader_bank->rasterizer, snap_r, snap_p };
	const char *tags[] = { "joey.single", "joey.single_r", "joey.single_p" };
	cmd.set_specialization_constant_mask(any_bits ? 0x87 : 7);
	cmd.set_specialization_constant(0, ImplementationConstants::TileWidth);
	cmd.set_specialization_constant(1, group_height());
	cmd.set_specialization_constant(2, raster_scale_log2_bits(upscaling));
	if (any_bits)
		cmd.set_specialization_constant(7, any_bits);
	for (unsigned i = 0; i < (any_bits ? 1u : 3u); i++)
	{
		if (!sources[i]) continue;
		auto &slot = single_fallback[i];
		const size_t word = any_bits ? single_any_modules[single_bank].word : single_modules[modules[i]].word;
		const size_t bytes = any_bits ? single_any_modules[single_bank].bytes : single_modules[modules[i]].bytes;
		auto layout = sources[i]->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
		slot.helper = device->request_program(words.data() + word, bytes, &layout);
		// request_program() returns a program even when its module couldn't be created. Without one the parent stays in use.
		if (!slot.helper || !slot.helper->get_shader(Vulkan::ShaderStage::Compute)->get_module())
		{
			LOGE("single fallback: no module for %s, skipped\n", tags[i]);
			slot.helper = nullptr;
			continue;
		}
		slot.source = sources[i];
		device->tag_program(slot.helper, tags[i]);
		cmd.set_program(slot.helper);
		Vulkan::DeferredPipelineCompile job;
		cmd.extract_pipeline_state(job);
		job.transient_helper = true; // Keep the helper out of learned launch lists.
		slot.hash = job.hash;
		LOGI("single fallback: queue %s %016llx scale=%ux%u\n", tags[i],
		     (unsigned long long)job.hash, caps.scale.x, caps.scale.y);
		pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
		pipeline_worker->push(std::move(job));
	}
	cmd.set_specialization_constant_mask(0);
	LOGI("single fallback: setup %lld us after 120 scanouts\n",
	     (long long)std::chrono::duration_cast<std::chrono::microseconds>(
	         std::chrono::steady_clock::now() - start).count());
#endif
}

void Renderer::submit_rasterization(Vulkan::CommandBuffer &cmd, Vulkan::Buffer &tmem, bool upscaling)
{
	cmd.begin_region("rasterization");
    rg353_index = !rg353_program || upscaling ? -1 : rg353_pick(cmd);
    overlay_index = !overlay_program || upscaling || rg353_index >= 0 ? -1 : overlay_pick(cmd);
	auto &instance = buffer_instances[buffer_instance];

	// Quad shading: its dispatches are a quarter of each state's count (four tiles a workgroup), made on the GPU from
	// the binning pass's counts, before this pass's own bindings (it uses set 0's first two).
	const bool quad = upscaling && quad_ready();
    if (upscaling && !use_planes && !quad && !snap_checked) init_snap();
	if (single_enabled && !ge8300 && !single_started && !quad)
		queue_single_fallbacks(cmd, upscaling);

    const auto *classes = stream.snap_states;
    bool snapped = upscaling && snap_r && !quad && !texpack_bank && !debug_channel;
    pass_single = false;
    if (adaptive && snapped) {
        const auto *tiles = stream.state_tiles;
        uint64_t total = 0, eligible = 0;
        bool single = true;
        for (size_t i = 0; i < num_raster_states(); i++) {
            total += tiles[i];
            if ((classes[i] & 3) == 1) eligible += tiles[i];
            if (!classes[i] || (classes[i] & 4)) single = false;
        }
        snapped = eligible >= 256 && eligible * 8 >= total;
        pass_single = single && snap_single && plain_single;
        if (warm_demand && (snapped || pass_single)) {
            // Format, alias, producer and single-cycle choice vary by pass.
            // Address space, scale, storage bank and readback are fixed
            // for this Renderer. No speculative framebuffer formats.
            const unsigned index = unsigned(snapped) * 2 + unsigned(pass_single);
            const unsigned fmt = unsigned(fb.fmt);
            const unsigned alias = unsigned(fb.addr == fb.depth_addr);
            bool ready = false;
            if (pipeline_worker && !caps.force_sync && fmt < 5) {
                bool &cached = warm_ready[index][fmt][alias];
                if (!cached) {
                    auto prepare = [&](Vulkan::Program *program) {
                        cmd.set_program(program);
                        Vulkan::DeferredPipelineCompile compile;
                        cmd.extract_pipeline_state(compile);
                        if (program->get_pipeline(compile.hash).pipeline != VK_NULL_HANDLE)
                            return true;
                        if (pending_async_pipelines.insert(compile.hash).second) {
                            pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
                            LOGI("Snap queued %016llx\n", (unsigned long long)compile.hash);
                            pipeline_worker->push(std::move(compile));
                        }
                        return false;
                    };
                    set_depth_blend_constants(cmd,fmt,alias != 0,true,caps.super_sample_readback);
                    bool all = prepare(pass_single ? (snapped ? snap_single : plain_single) : snap_d);
                    if (snapped) {
                        cmd.set_specialization_constant_mask(0);
                        all &= prepare(snap_count);
                        cmd.set_specialization_constant_mask(7);
                        cmd.set_specialization_constant(0,ImplementationConstants::TileWidth);
                        cmd.set_specialization_constant(1,ImplementationConstants::TileHeight);
                        cmd.set_specialization_constant(2,Util::trailing_zeroes(caps.upscaling)
                                                       << RASTERIZATION_UPSCALING_LOG2_BIT_OFFSET);
                        all &= prepare(snap_r);
                        all &= prepare(snap_p);
                    }
                    cmd.set_specialization_constant_mask(0);
                    cached = all;
                    if (all) LOGI("Snap prepared kind %u fmt %u alias %u after %u fallback passes\n",
                                  index,fmt,alias,warm_misses);
                }
                ready = cached;
            }
            if (!ready) {
                ++warm_misses;
                snapped = pass_single = false;
            } else ++warm_hits;
            if ((warm_hits+warm_misses)%300==0)
                LOGI("Snap demand %u ready %u fallback\n",warm_hits,warm_misses);
        }
        used_snap += snapped;
        used_single += pass_single;
        if (++pass_count == 300) {
            LOGI("Snap selection: %u grouped, %u single in 300 upscaled passes\n",used_snap,used_single);
            pass_count = used_snap = used_single = 0;
        }
    }
    pass_snap = snapped;
    bool use_pack = false;
    if (snapped && snap_p) {
        for (size_t i = 0; i < num_raster_states(); i++) use_pack |= (classes[i] & 3) == 1;
        if (use_pack) {
            static bool logged = false;
            if (!logged) { LOGI("Snap packed dispatch\n"); logged = true; }
            cmd.set_program(snap_count);
            cmd.set_storage_buffer(0,0,*indirect_dispatch_buffer);
            cmd.set_storage_buffer(0,1,*snap_args);
            const uint32_t args[] = {uint32_t(num_raster_states()),uint32_t(caps.upscaling * caps.upscaling),snap_slot};
            cmd.push_constants(args,0,snap_slot ? 12 : 8);
            cmd.dispatch(1,1,1);
            cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                        VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | (snap_slot ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0),
                        VK_ACCESS_INDIRECT_COMMAND_READ_BIT | (snap_slot ? VK_ACCESS_2_SHADER_STORAGE_READ_BIT : 0));
        }
    }
    if (snapped && snap_audit) {
        auto &buf = census[buffer_instance];
        Vulkan::BufferCreateInfo info = {};
        info.domain = Vulkan::BufferDomain::Host;
        info.size = 32;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        uint32_t zero[8] = {};
        buf = device->create_buffer(info,zero);
        cmd.set_storage_buffer(1,1,*buf);
    }
	// Any-scale steps: states of native-resolution primitives alone are shaded once an N64 pixel, where a pass has enough of
	// them to pay for the dispatch that counts their workgroups. Texture packs draw such primitives in full.
	bool group = upscaling && group_r && !texpack_bank;
	if (group)
	{
		const auto *tiles = stream.state_tiles;
		uint64_t total = 0, native = 0;
		for (size_t i = 0; i < num_raster_states(); i++)
		{
			total += tiles[i];
			if ((classes[i] & 3) == 1)
				native += tiles[i];
		}
		group = native >= 256 && native * 8 >= total;
		static unsigned passes, used;
		used += group;
		if (++passes % 300 == 0)
			LOGI("grouped 2D: %u of %u upscaled passes\n", used, passes);
	}
	if (group)
	{
		cmd.set_program(snap_count);
		cmd.set_storage_buffer(0, 0, *indirect_dispatch_buffer);
		cmd.set_storage_buffer(0, 1, *snap_args);
		cmd.set_specialization_constant_mask(0);
		const uint32_t args[] = { uint32_t(num_raster_states()), group_tiles, snap_slot };
		cmd.push_constants(args, 0, sizeof(args));
		cmd.dispatch(1, 1, 1);
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
		            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
	}
	if (quad)
	{
		cmd.set_program(quad_count_program);
		cmd.set_storage_buffer(0, 0, *indirect_dispatch_buffer);
		cmd.set_storage_buffer(0, 1, *quad_indirect);
		const uint32_t states = uint32_t(num_raster_states());
		cmd.push_constants(&states, 0, sizeof(states));
		cmd.dispatch(1, 1, 1);
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
		            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
	}

	const bool can_pack = pack_raster && !upscaling && (!texpack_bank || (texpack_image && typed_pack_blocks));
	const uint64_t packed = can_pack ? prepare_pack(cmd) : 0;

	// The ordinary rasterizer and its typed image variant share the same setup buffer views.
	const auto bind_inputs = [&](bool texel) {
	if (texel)
	{
		cmd.set_buffer_view(0, 0, *instance.gpu.texel_triangle);
		cmd.set_buffer_view(0, 1, *instance.gpu.texel_attribute);
		cmd.set_buffer_view(0, 2, *instance.gpu.texel_derived);
		cmd.set_buffer_view(0, 5, *instance.gpu.texel_offsets);
		cmd.set_buffer_view(0, 6, *texel_spans);
		if (upscaling)
		{
			static bool logged = false;
			if (!logged)
				LOGI("texel data: first upscaled pass, scale %u\n", unsigned(caps.upscaling));
			logged = true;
		}
		cmd.set_buffer_view(0, 7, &tmem == tmem_instances.get() ? *texel_tmem_instances : *texel_tmem);
		cmd.set_buffer_view(0, 8, *instance.gpu.texel_tile);
	}
	else
	{
		cmd.set_storage_buffer(0, 0, *instance.gpu.triangle_setup.buffer);
		cmd.set_storage_buffer(0, 1, *instance.gpu.attribute_setup.buffer);
		cmd.set_storage_buffer(0, 2, *instance.gpu.derived_setup.buffer);
		cmd.set_storage_buffer(0, 5, *instance.gpu.span_info_offsets.buffer);
		cmd.set_storage_buffer(0, 6, *span_setups);
		cmd.set_storage_buffer(0, 7, tmem);
		cmd.set_storage_buffer(0, 8, *instance.gpu.tile_info_state.buffer);
	}
	};
	bind_inputs(texel_data && !quad && (!texpack_bank || typed_pack_image) && !snapped);
	cmd.set_storage_buffer(0, 3, *instance.gpu.static_raster_state.buffer);
	cmd.set_storage_buffer(0, 4, *instance.gpu.state_indices.buffer);

	cmd.set_storage_buffer(0, 9, *per_tile_shaded_color);
	cmd.set_storage_buffer(0, 10, *per_tile_shaded_depth);
	cmd.set_storage_buffer(0, 11, *per_tile_shaded_shaded_alpha);
	cmd.set_storage_buffer(0, 12, *per_tile_shaded_coverage);

	auto *global_fb_info = cmd.allocate_typed_constant_data<GlobalFBInfo>(2, 0, 1);
	switch (fb.fmt)
	{
	case FBFormat::I4:
		global_fb_info->fb_size = 0;
		global_fb_info->dx_mask = 0;
		global_fb_info->dx_shift = 0;
		break;

	case FBFormat::I8:
		global_fb_info->fb_size = 1;
		global_fb_info->dx_mask = ~7u;
		global_fb_info->dx_shift = 3;
		break;

	case FBFormat::RGBA5551:
	case FBFormat::IA88:
		global_fb_info->fb_size = 2;
		global_fb_info->dx_mask = ~3u;
		global_fb_info->dx_shift = 2;
		break;

	case FBFormat::RGBA8888:
		global_fb_info->fb_size = 4;
		// Was dx_shift = ~1u, so a copy-mode primitive on a 32-bit framebuffer read whatever the constant ring held
		// as its mask (libretro parallel-n64 79cf993).
		global_fb_info->dx_mask = ~1u;
		global_fb_info->dx_shift = 1;
		break;
	}

	global_fb_info->base_primitive_index = base_primitive_index;

#ifdef PARALLEL_RDP_SHADER_DIR
	cmd.set_program("rdp://rasterizer.comp", {
		{ "DEBUG_ENABLE", debug_channel ? 1 : 0 },
		{ "SMALL_TYPES", caps.supports_small_integer_arithmetic ? 1 : 0 },
	});
#else
	if (snapped) cmd.set_program(snap_r);
    else if (quad)
		cmd.set_program(quad_program);
	else
		cmd.set_program(texpack_bank ? (texpack_image ? image_rasterizer() : texpack_bank->rasterizer) :
		                shader_bank->rasterizer);
#endif
	if (texpack_image)
		cmd.set_texture(0, 13, texpack_image->get_view(), Vulkan::StockSampler::LinearClamp);
	else if (texpack_bank)
		cmd.set_storage_buffer(0, 13, *texpack_texels);

	cmd.set_specialization_constant(0, ImplementationConstants::TileWidth);
	cmd.set_specialization_constant(1, group_height());

	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (caps.timestamp >= 2)
		start_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

	const uint32_t scale_log2_bit = raster_scale_log2_bits(upscaling), scale_any_bits = raster_scale_any_bits(upscaling);

	// With a pack, the states without a replaced tile first, on the ordinary rasterizer once its general program is there
	// (the worker builds it at the first such pass, so nothing waits for it), then the pack's.
	size_t plain_states = 0;
#ifndef PARALLEL_RDP_SHADER_DIR
	Vulkan::Program *const pack_program = texpack_bank ? (texpack_image ? image_rasterizer() : texpack_bank->rasterizer) : nullptr;
	if (texpack_bank && pack_plain() && !quad && !snapped)
	{
		for (size_t i = 0; i < num_raster_states(); i++)
			plain_states += !(raster_states()[i].dither & RASTERIZATION_DITHER_PACK_TILE_BIT);
		if (plain_states)
		{
			cmd.set_specialization_constant_mask(scale_any_bits ? 0x87 : 7);
			cmd.set_specialization_constant(2, scale_log2_bit);
			if (scale_any_bits)
				cmd.set_specialization_constant(7, scale_any_bits);
			if (program_ready(cmd, shader_bank->rasterizer))
				bind_inputs(texel_data);
			else
			{
				cmd.set_program(pack_program);
				plain_states = 0;
			}
		}
	}
#endif
	const size_t all_states = num_raster_states();
	bool pack_round = false;

	for (size_t n = 0; n < (plain_states ? 2 * all_states : all_states); n++)
	{
		const size_t i = n < all_states ? n : n - all_states;
#ifndef PARALLEL_RDP_SHADER_DIR
		if (plain_states)
		{
			if (n == all_states)
			{
				if (plain_states == all_states)
					break;
				pack_round = true;
				bind_inputs(typed_pack_image != nullptr);
				cmd.set_program(pack_program);
			}
			if (((raster_states()[i].dither & RASTERIZATION_DITHER_PACK_TILE_BIT) != 0) != pack_round)
				continue;
		}
#endif
		if (int(i) == rg353_index || int(i) == overlay_index) continue;
		if (packed >> i & 1)
		{
			dispatch_pack(cmd, unsigned(i));
			continue;
		}
        cmd.set_storage_buffer(1, 0, *tile_work_list,
		                       VkDeviceSize(joey_work_base[i]) * sizeof(TileRasterWork),
		                       VkDeviceSize(joey_work_base[i + 1] - joey_work_base[i]) * sizeof(TileRasterWork));
		if (quad)
			cmd.set_storage_buffer(1, 1, *indirect_dispatch_buffer, 4 * sizeof(uint32_t) * i, 4 * sizeof(uint32_t));

		bool grouped = use_pack && (classes[i] & 3) == 1;
        if (use_pack) {
            cmd.set_program(grouped ? snap_p : snap_r);
            if (grouped) {
                const uint32_t state_index = snap_slot ? 0 : uint32_t(i);
                if (snap_slot)
                    cmd.set_storage_buffer(1,1,*snap_args,VkDeviceSize(2 * i + 1) * snap_slot * 16,16);
                else
                    cmd.set_storage_buffer(1,1,*indirect_dispatch_buffer);
                cmd.push_constants(&state_index,0,sizeof(state_index));
                static bool reported = false;
                if (!reported && i) {
                    LOGI("Snap indexed count state=%u alignment=%llu\n",state_index,
                         (unsigned long long)device->get_gpu_properties().limits.minStorageBufferOffsetAlignment);
                    reported = true;
                }
            }
        }
        auto &state = raster_states()[i];
		cmd.set_specialization_constant(2, state.flags | RASTERIZATION_USE_SPECIALIZATION_CONSTANT_BIT | scale_log2_bit);
		cmd.set_specialization_constant(3, state.combiner[0].rgb);
		cmd.set_specialization_constant(4, state.combiner[0].alpha);
		cmd.set_specialization_constant(5, state.combiner[1].rgb);
		cmd.set_specialization_constant(6, state.combiner[1].alpha);

		cmd.set_specialization_constant(7, (state.dither & ~RASTERIZATION_DITHER_PACK_TILE_BIT) |
		                                   (state.texture_size << 8u) |
		                                   (state.texture_fmt << 16u) | scale_any_bits);
		cmd.set_specialization_constant_mask(0xff);
		if (group && (classes[i] & 3) == 1)
		{
			cmd.set_storage_buffer(1, 1, *snap_args, VkDeviceSize(2 * i + 1) * snap_slot * 16, 16);
			grouped = program_ready(cmd, group_r);
			if (!grouped)
				cmd.set_program(shader_bank->rasterizer);
		}
		bool use_native = false;
		if (native_raster && !upscaling && !texpack_bank)
		{
			native_count[3]++;
			if (state.dither & 192u)
			{
				native_count[2]++;
				use_native = program_ready(cmd, native_raster);
				if (!use_native)
				{
					// The bank's program draws it: without the shortcut marks, so no extra pipeline is made for them.
					cmd.set_program(shader_bank->rasterizer);
					cmd.set_specialization_constant(7, (state.dither & ~((state.dither & 128u) ? 224u : 192u)) |
					                                   (state.texture_size << 8u) | (state.texture_fmt << 16u) |
					                                   scale_any_bits);
				}
			}
		}
        bool use_texel = texel_program && !upscaling && !texpack_bank && !debug_channel &&
            (state.flags & RASTERIZATION_TLUT_BIT) && (state.flags & RASTERIZATION_BILERP_0_BIT) &&
            !(state.flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT | RASTERIZATION_MULTI_CYCLE_BIT));
        if (use_texel)
        {
            cmd.set_program(texel_program);
            if (!caps.force_sync)
            {
                Vulkan::DeferredPipelineCompile compile;
                cmd.extract_pipeline_state(compile);
                if (texel_program->get_pipeline(compile.hash).pipeline == VK_NULL_HANDLE)
                {
                    if (pipeline_worker && pending_async_pipelines.insert(compile.hash).second)
                    {
                        LOGI("RG353 texel queued\n");
                        pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
                        pipeline_worker->push(std::move(compile));
                    }
                    use_texel = false;
                    cmd.set_program(shader_bank->rasterizer);
                }
            }
            if (use_texel && (++texel_passes == 1))
                LOGI("RG353 texel pass %u state %u\n", texel_passes, unsigned(i));
        }

        bool use_lod = lod_program && !texel_data && !upscaling && !texpack_bank && !debug_channel &&
            (state.flags & (RASTERIZATION_MULTI_CYCLE_BIT | RASTERIZATION_TEX_LOD_ENABLE_BIT |
                            RASTERIZATION_USES_TEXEL0_BIT | RASTERIZATION_USES_TEXEL1_BIT |
                            RASTERIZATION_BILERP_0_BIT | RASTERIZATION_BILERP_1_BIT)) ==
                           (RASTERIZATION_MULTI_CYCLE_BIT | RASTERIZATION_TEX_LOD_ENABLE_BIT |
                            RASTERIZATION_USES_TEXEL0_BIT | RASTERIZATION_USES_TEXEL1_BIT |
                            RASTERIZATION_BILERP_0_BIT | RASTERIZATION_BILERP_1_BIT) &&
            !(state.flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT |
                             RASTERIZATION_CONVERT_ONE_BIT | RASTERIZATION_USES_PIPELINED_TEXEL1_BIT));

        if (use_lod && lodGate)
        {
            // Only use the extra shader when both selected mip tiles use
            // direct RGBA16. The normal shader still evaluates the RDP LOD.
            use_lod = (state.flags & RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT) &&
                      !(state.flags & RASTERIZATION_TLUT_BIT) &&
                      state.texture_fmt == 0 && state.texture_size == 2;
            if (!use_lod && (++lodReject == 1))
                LOGI("RG353 lodgate pass %u flags %08x fmt %u size %u\n",
                     lodReject, unsigned(state.flags), unsigned(state.texture_fmt), unsigned(state.texture_size));
        }
        if (use_lod)
        {
            cmd.set_program(lod_program);
            if (!caps.force_sync)
            {
                Vulkan::DeferredPipelineCompile compile;
                cmd.extract_pipeline_state(compile);
                if (lod_program->get_pipeline(compile.hash).pipeline == VK_NULL_HANDLE)
                {
                    if (pipeline_worker && pending_async_pipelines.insert(compile.hash).second)
                    {
                        LOGI("RG353 lod queued\n");
                        pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
                        pipeline_worker->push(std::move(compile));
                    }
                    use_lod = false;
                    cmd.set_program(shader_bank->rasterizer);
                }
            }
            if (use_lod && (++lod_passes == 1))
                LOGI("RG353 lod pass %u state %u\n", lod_passes, unsigned(i));
        }


		if (cbef_general_only && cbef_probe_left && num_raster_states() > 1)
        {
            Vulkan::DeferredPipelineCompile probe;
            cmd.extract_pipeline_state(probe);
            LOGI("paraLLEl-RDP early: demand %016llx ready=%u slot=%u count=%u\n", (unsigned long long)probe.hash,
                 unsigned(probe.program->get_pipeline(probe.hash).pipeline != VK_NULL_HANDLE),
                 unsigned(i), unsigned(num_raster_states()));
            --cbef_probe_left;
        }
		Vulkan::Program *restore_single = nullptr;
		// Only the GE8300 bank reads a run-time bit 15 safely. Any other program there (replacement textures,
		// scaled helpers, other storage layouts) waits for its specialized pipeline, where the bit is constant.
		bool require_specialized = false;
		if (ge8300)
		{
			Vulkan::DeferredPipelineCompile current;
			cmd.extract_pipeline_state(current);
			require_specialized = shader_bank == stock_bank || current.program != shader_bank->rasterizer;
		}
        if (!caps.force_sync && !require_specialized && !cmd.flush_pipeline_state_without_blocking())
		{
			Vulkan::DeferredPipelineCompile compile;
			cmd.extract_pipeline_state(compile);
			auto *miss_program = compile.program;
			const auto miss_key = compile.hash;
			if (pending_async_pipelines.count(compile.hash) == 0)
			{
				pending_async_pipelines.insert(compile.hash);
				pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
				// Joey64 (azahar-rf deep dive idea 12, their 9b9eb1b0e/5aef2714d): past launch's wait, a variant a draw
				// asked for goes ahead of the prewarm list, so the ubershader stands in for less time. On by default
				// since 2026-12-06 (N64_VARIANTS_FIRST=0 turns it off): with a cold pipeline cache (after a core update
				// or a driver change) a draw's request used to queue behind the whole background list (1,632 entries
				// for Banjo-Kazooie), so the game drew on the ubershader for 30+ s: Pocket Block (Mali-G52) at 2x
				// 17-20 fps, with this 37-44 (the same as no background list at all). Not before that wait: it counts
				// finished builds, and a draw's build ahead of the list would end it with prewarms still queued.
				static const bool first = [] { const char *e = getenv("N64_VARIANTS_FIRST"); return !(e && e[0] == '0'); }();
				if (first && pipeline_worker_may_idle.load(std::memory_order_acquire))
					pipeline_worker->push_front(std::move(compile));
				else
					pipeline_worker->push(std::move(compile));
			}
			else
				reuse_variant(compile);
			cmd.set_specialization_constant_mask(scale_any_bits ? 0x87 : 7);
			cmd.set_specialization_constant(2, scale_log2_bit);
			if (scale_any_bits)
				cmd.set_specialization_constant(7, scale_any_bits);
			// Never replace a ready specialization. Restore the parent's program
			// after dispatch, including on consecutive states of the same kind.
			if (single_started && !(state.flags & single_mask) && upscaling == (caps.upscaling > 1) &&
			    !texpack_bank && !debug_channel && !quad)
			{
				for (auto &slot : single_fallback)
				{
					if (slot.source != miss_program || !slot.helper ||
					    slot.helper->get_pipeline(slot.hash).pipeline == VK_NULL_HANDLE)
						continue;
					cmd.set_program(slot.helper);
					Vulkan::DeferredPipelineCompile actual;
					cmd.extract_pipeline_state(actual);
					if (actual.hash != slot.hash)
					{
						cmd.set_program(miss_program);
						break;
					}
					restore_single = miss_program;
					const unsigned bound = stream.state_tiles[i];
					if (++slot.hits <= 12 || (slot.hits & 255) == 0 || bound >= 16384)
						LOGI("single fallback: use %016llx for %016llx hits=%u bound=%u\n",
						     (unsigned long long)slot.hash, (unsigned long long)miss_key, slot.hits, bound);
					break;
				}
			}
            // Only a fallback dispatch with the very same hash needs this job.
            if (cbef_general_only && cbef_early_key.load(std::memory_order_acquire))
            {
                Vulkan::DeferredPipelineCompile needed;
                cmd.extract_pipeline_state(needed);
                if (needed.hash && cbef_early_key.load(std::memory_order_acquire) == needed.hash)
                {
                    const auto t0 = std::chrono::steady_clock::now();
                    pipeline_worker->wait([this] {
                        return cbef_early_key.load(std::memory_order_acquire) == 0 ||
                               pipeline_worker_stop.load(std::memory_order_acquire);
                    });
                    LOGI("paraLLEl-RDP early: first demand %016llx waited %lld us\n", (unsigned long long)needed.hash,
                         (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now()-t0).count());
                }
            }
		}

		cmd.dispatch_indirect(grouped ? *snap_args : quad ? *quad_indirect : *indirect_dispatch_buffer,
		                      4 * sizeof(uint32_t) * i * (grouped && snap_slot ? 2 * snap_slot : 1));
		if (restore_single)
			cmd.set_program(restore_single);
        if (use_texel || use_lod || use_native || (group && grouped)) cmd.set_program(shader_bank->rasterizer);
	}

	if (caps.timestamp >= 2)
	{
		end_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval("RDP GPU", std::move(start_ts), std::move(end_ts), "shading");
	}
	cmd.end_region();
}

void Renderer::init_tile_hide()
{
	hide_program = nullptr;
	const char *e = getenv("N64_RDP_TILE_HIDE");
	if (!e || atoi(e) < 1)
		return;
	hide_time = atoi(e) == 2;
	if (caps.ubershader || !shader_bank || ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8)
	{
		LOGI("tile hide: not used\n");
		return;
	}
#include "../../joey/tile_hide.inc"
	auto layout = shader_bank->tile_binning_combined->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
	layout.sets[0].storage_buffer_mask |= (1u << 9) | (1u << 10);
	layout.sets[0].array_size[9] = 1;
	layout.sets[0].array_size[10] = 1;
	layout.push_constant_size = 16;
	// Granite only passes the constants this mask lists, and the stock layout has no constant 7 (HIDE_MEMORY). Without it the
	// shader takes the default 0: an RDRAM size of 0, paged and interleaved, whatever the buffer is.
	layout.spec_constant_mask |= 1u << 7;
	const bool sg = caps.subgroup_tile_binning, ns = caps.no_storage_8bit || caps.no_storage_16bit;
	if (caps.scale.any())
	{
		size_t size = 0;
		const uint32_t *code = any_hide_binning(sg, ns, size);
		hide_program = device->request_program(code, size, &layout);
	}
	else
	hide_program = sg ? (ns ? device->request_program(th_binning_sg1_ns1, sizeof(th_binning_sg1_ns1), &layout)
	                        : device->request_program(th_binning_sg1_ns0, sizeof(th_binning_sg1_ns0), &layout))
	                  : (ns ? device->request_program(th_binning_sg0_ns1, sizeof(th_binning_sg0_ns1), &layout)
	                        : device->request_program(th_binning_sg0_ns0, sizeof(th_binning_sg0_ns0), &layout));
	if (hide_program)
		device->tag_program(hide_program, "joey.tile_hide_binning");
	lean_program = lean_hide_program = coarse_clear_program = nullptr;
	if (pass_size.lean)
	{
		auto stock = shader_bank->tile_binning_combined->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
		if (caps.scale.any())
		{
			size_t size = 0, hide_size = 0;
			const uint32_t *code = any_lean_binning(false, sg, ns, size), *hide_code = any_lean_binning(true, sg, ns, hide_size);
			lean_program = device->request_program(code, size, &stock);
			lean_hide_program = device->request_program(hide_code, hide_size, &layout);
		}
		else
		{
#define LEAN1(n, l) device->request_program(n, sizeof(n), l)
#define LEAN(h, l) (sg ? (ns ? LEAN1(lean_binning_h##h##_sg1_ns1, l) : LEAN1(lean_binning_h##h##_sg1_ns0, l)) \
                       : (ns ? LEAN1(lean_binning_h##h##_sg0_ns1, l) : LEAN1(lean_binning_h##h##_sg0_ns0, l)))
			lean_program = LEAN(0, &stock);
			lean_hide_program = LEAN(1, &layout);
#undef LEAN
#undef LEAN1
		}
		Vulkan::ResourceLayout clear = {};
		clear.sets[0].storage_buffer_mask = 1u;
		clear.sets[0].array_size[0] = 1;
		clear.push_constant_size = 12;
		coarse_clear_program = device->request_program(coarse_clear, sizeof(coarse_clear), &clear);
		if (!lean_program || !lean_hide_program || !coarse_clear_program)
			lean_program = lean_hide_program = coarse_clear_program = nullptr;
		else
		{
			// By name, so a saved pipeline list still finds them after a core update.
			device->tag_program(lean_program, "joey.lean_binning");
			device->tag_program(lean_hide_program, "joey.lean_hide_binning");
			device->tag_program(coarse_clear_program, "joey.coarse_clear");
		}
		LOGI("lean binning 2: %s (subgroup %d, 32-bit storage %d), scale %ux%u\n", lean_program ? "on" : "failed", int(sg), int(ns), caps.scale.x, caps.scale.y);
	}
	hide.between = caps.upscaling > 1;
	cover_px = 0;
	// N64_RDP_TILE_COVER_AT=<factors> as N64_RDP_LEAN_AT: only at these scales, with the finest cells each can use unless
	// N64_RDP_TILE_COVER=8, 4 or 2 (native pixels) says another size. Without the list, N64_RDP_TILE_COVER counts at every scale.
	const char *cover_at = getenv("N64_RDP_TILE_COVER_AT"), *cv = getenv("N64_RDP_TILE_COVER");
	if (cover_at && *cover_at)
		cv = !joey_scale_listed(cover_at, caps.scale.x, caps.scale.y) ? nullptr : cv && *cv ? cv : "2";
	if (cv && lean_hide_program)
	{
		const int px = atoi(cv);
		layout.push_constant_size = 20;
#define COVER(n) device->request_program(n, sizeof(n), &layout)
		size_t any_size = 0;
		const uint32_t *any_code = caps.scale.any() ? any_cover_binning(sg, ns, any_size) : nullptr;
		auto *program = any_code ? device->request_program(any_code, any_size, &layout) :
		                sg ? (ns ? COVER(cover_binning_sg1_ns1) : COVER(cover_binning_sg1_ns0))
		                   : (ns ? COVER(cover_binning_sg0_ns1) : COVER(cover_binning_sg0_ns0));
#undef COVER
		if (program && (px == 8 || px == 4 || px == 2))
		{
			// Not finer than an upscaled tile by the larger factor (at 3x one spans two or three cells, at 1.5x two across).
			cover_px = std::max(unsigned(px), 8u / caps.upscaling);
			cover = TileCover();
			cover.log2 = Util::trailing_zeroes(cover_px);
			cover.between = caps.upscaling > 1;
			cover_rest = cover_seen = 0;
			cover_look = 32;
			cover_from[0] = cover_from[1] = 0;
			const char *skip = cover_slow_env("N64_RDP_TILE_COVER_SKIP", "16", caps.scale.x, caps.scale.y);
			cover_skip = skip ? unsigned(std::min(strtoul(skip, nullptr, 10), 250ul)) : 0;
			cover_place = 0;
			memset(cover_skips, 0, sizeof(cover_skips));
			cover_pass_from[0] = cover_pass_from[1] = cover_skipped = 0;
			if (cover_skip)
				LOGI("tile cover: a pass with nothing to leave out isn't looked at for %u frames\n", cover_skip);
			lean_hide_program = program;
			device->tag_program(lean_hide_program, "joey.cover_binning");
		}
		LOGI("tile cover: %s, cells of %u native pixels, scale %ux%u\n", cover_px ? "on" : "not used", cover_px, caps.scale.x, caps.scale.y);
	}
	const char *skip = getenv("N64_RDP_SKIP_HIDE_ADD");
	skip_hide_add = cover_px && skip && skip[0] == '1' && !skip[1];
	if (skip_hide_add)
		LOGI("tile hide: takes nothing beside the tile cover (N64_RDP_SKIP_HIDE_ADD)\n");
	// The cover carries every pass's list to the GPU, so the hide list no longer rests where the pass alone was refused; on a
	// slow processor its look at each primitive can then cost more than the few jobs it finds.
	const char *share = cover_slow_env("N64_RDP_TILE_HIDE_SHARE", "25", caps.scale.x, caps.scale.y);
	const long percent = share ? strtol(share, nullptr, 10) : 0;
	hide_share = cover_px && percent > 0 && percent <= 1000 ? unsigned(percent) : 0;
	if (hide_share)
		LOGI("tile hide: rests below %u jobs per 100 primitives beside the tile cover\n", hide_share);
	LOGI("tile hide: %s (subgroup %d, 32-bit storage %d), scale %u%s%s%s\n", hide_program ? "on" : "failed", int(sg), int(ns), caps.upscaling,
	     caps.upscaling == 1 ? "" : joey_up_flat ? ", flat" : ", paged", sample_major() ? ", sample-major" : "",
	     caps.super_sample_readback ? ", super-sampled read-back" : "");
}

// Lean binning (PassSize::lean): the pass's coarse masks go to 0 before its binning, which then leaves groups no primitive touches alone.
// The caller waits for it before binning.
void Renderer::submit_coarse_clear(Vulkan::CommandBuffer &cmd, bool upscale)
{
	const Upscale scale = upscale ? caps.scale : Upscale();
	const uint32_t p[3] = { (fb.width * scale.x + 7) >> 3, (fb.deduced_height * scale.y + 7) >> 3,
	                        (upscale ? caps.max_width : unsigned(Limits::MaxWidth)) >> 3 };
	cmd.begin_region("coarse-clear");
	if (!upscale || !caps.super_sample_readback)
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
	cmd.set_program(coarse_clear_program);
	cmd.set_storage_buffer(0, 0, *tile_binning_buffer_coarse);
	cmd.push_constants(p, 0, sizeof(p));
	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (caps.timestamp >= 2)
		start_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
	cmd.dispatch((p[0] + 7) >> 3, (p[1] + 7) >> 3, 1);
	if (caps.timestamp >= 2)
	{
		end_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval("RDP GPU", std::move(start_ts), std::move(end_ts), "coarse-clear");
	}
	cmd.end_region();
}

// A game with little to leave out rests, but never for long: a heavy scene can start at any time (an eighth of the passes
// or so are looked at while it does).
void Renderer::next_tile_cover(bool nonempty)
{
	cover.reset();
	if (cover_skip && nonempty)
	{
		uint8_t &skips = cover_skips[cover_place];
		const uint64_t gone = cover.sure_jobs + cover.check_jobs, of = cover.jobs - cover_pass_from[0];
		if (skips)
		{
			skips--;
			cover_skipped++;
		}
		else if (!cover_rest && cover_place + 1 < sizeof(cover_skips) && (gone - cover_pass_from[1]) * 25 <= of)
			skips = uint8_t(cover_skip);
		cover_pass_from[0] = cover.jobs;
		cover_pass_from[1] = gone;
		if (cover_place + 1 < sizeof(cover_skips))
			cover_place++;
	}
	if (cover_rest)
		cover_rest--;
	else if (cover.jobs != cover_from[0] && ++cover_seen >= cover_look)
	{
		const uint64_t jobs = cover.jobs - cover_from[0], gone = cover.sure_jobs + cover.check_jobs - cover_from[1];
		const bool little = gone * 25 < jobs;
		if (little)
			cover_rest = 64;
		cover_look = little ? 8 : 32;
		cover_seen = 0;
		cover_from[0] = cover.jobs;
		cover_from[1] = cover.sure_jobs + cover.check_jobs;
	}
}

void Renderer::next_tile_hide(bool nonempty)
{
	if (hide_rest)
	{
		// Count the same work as the sampling window. Empty context resets can exhaust a rest.
		if (!hide_share || nonempty)
			hide_rest--;
	}
	else if (hide_pass_prims)
	{
		hide_seen_prims += hide_pass_prims;
		// Only what a pass used: a game whose passes are all refused pays for the bookkeeping and gets nothing.
		if (hide_used)
			hide_seen_drops += uint32_t(hide.drops.size());
		if (++hide_seen_passes >= hide_look)
		{
			// Nothing to gain: rest, twice as long each time, with a shorter look in between.
			if (hide_share)
			{
				// Beside the tile cover: sample across a burst and its following heavy pass.
				const bool little = uint64_t(hide_seen_drops) * 100 < uint64_t(hide_seen_prims) * hide_share;
				hide_rest = little ? 128 : 0;
				hide_look = little ? 16 : 32;
			}
			else if (hide_seen_drops * 20 < hide_seen_prims)
			{
				hide_rest = hide_next_rest;
				hide_next_rest = std::min(hide_next_rest * 2, 2048u);
				hide_look = 8;
			}
			else
			{
				hide_next_rest = 256;
				hide_look = 32;
			}
			hide_seen_passes = hide_seen_prims = hide_seen_drops = 0;
		}
	}
	hide_pass_prims = 0;
	hide_used = false;
	hide_pass_listed = false;
	hide.reset();
	if (cover_px)
		next_tile_cover(nonempty);
}

// The pass's hidden jobs for the binning shader: a word per tile (0, 1 or 2 = check the stored dz), then the masks.
bool Renderer::list_tile_hide()
{
	const bool drops = hide.drops.size() >= 16;
	if (cover_on())
	{
		const auto t0 = hide_time ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
		cover.finish(fb.width);
		if (hide_time)
		{
			// Counted as the cover list's, not the hide list's (whose clock runs around this).
			const uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
			cover_count[2] += ns;
			hide_count[3] -= ns;
		}
	}
	// The little-core devices' own list at 1x (rg353_union): what its first primitives lose goes in the same words.
	bool cut = false;
	if (rg353_bin && cover_on() && cover.any && cover_px == 8 && caps.upscaling == 1 && fb.fmt == FBFormat::RGBA5551 && fb.width <= 512 && rg353_count)
	{
		rg353_union();
		cut = rg353_tiles != 0;
	}
	if ((!drops && !(cover_px && cover.any) && !cut) || debug_channel || fb.addr == fb.depth_addr)
		return false;
	const uint32_t pixels = fb.width * fb.deduced_height;
	const uint32_t bytes = fb.fmt == FBFormat::RGBA8888 ? 4 : fb.fmt == FBFormat::RGBA5551 || fb.fmt == FBFormat::IA88 ? 2 : 1;
	const uint32_t depth_end = fb.depth_addr + pixels * 2 + 4, colour_end = fb.addr + pixels * bytes;
	// Colour written over the depth buffer within the pass would change what the CPU reasoned about.
	if (depth_end > rdram_size || (fb.addr < depth_end && fb.depth_addr < colour_end))
		return false;
	const uint32_t w = (fb.width + 7) >> 3, h = (fb.deduced_height + 7) >> 3;
	const uint32_t groups = (uint32_t(stream.triangle_setup.size()) + 31) >> 5, tiles = w * h;
	// Without drops of its own the masks are never read (the tile's word says 0), so they are neither cleared nor copied.
	const size_t masks = size_t(tiles) * groups;
	hide_words.resize(tiles + masks);
	std::fill_n(hide_words.begin(), drops ? tiles + masks : tiles, 0u);
	if (cover_px)
	{
		const uint32_t cw = (fb.width + cover_px - 1) >> cover.log2, ch = (fb.deduced_height + cover_px - 1) >> cover.log2;
		size_t at = hide_words.size();
		hide_words.resize(at + size_t(cw) * ch * 2);
		std::fill(hide_words.begin() + at, hide_words.end(), 0u);
		if (cut)
			for (uint32_t y = 0; y < std::min(ch, 64u); y++)
				for (uint32_t x = 0; x < cw; x++)
					hide_words[at + (y * cw + x) * 2] = rg353_cut[y * 64 + x];
		if (cover.any || cut)
			cover_count[1]++;
		if (cover.any)
		{
			for (uint32_t y = 0; y < ch; y++)
				for (uint32_t x = 0; x < cw; x++, at += 2)
					if (auto *q = cover.cell(x, y))
					{
						hide_words[at] = std::max<uint32_t>(q->sure, hide_words[at]) | uint32_t(q->check) << 16;
						hide_words[at + 1] = q->need;
					}
		}
	}
	if (drops) for (auto &d : hide.drops)
	{
		const uint32_t tx = d.tile & 127, ty = d.tile >> 7;
		if (tx >= w || ty >= h)
			continue;
		const uint32_t i = ty * w + tx;
		hide_words[i] = std::max(hide_words[i], d.check ? 2u : 1u);
		hide_words[tiles + i * groups + (d.prim >> 5)] |= 1u << (d.prim & 31);
	}
	auto &buf = hide_buffers[buffer_instance];
	const VkDeviceSize size = hide_words.size() * sizeof(uint32_t);
	if (!buf || buf->get_create_info().size < size)
	{
		Vulkan::BufferCreateInfo info = {};
		info.domain = Vulkan::BufferDomain::Host;
		info.size = std::max<VkDeviceSize>(64 * 1024, size * 2);
		info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		buf = device->create_buffer(info);
		if (!buf)
			return false;
	}
	void *p = device->map_host_buffer(*buf, Vulkan::MEMORY_ACCESS_WRITE_BIT);
	if (!p)
		return false;
	if (drops)
		memcpy(p, hide_words.data(), size);
	else
	{
		const size_t from = tiles + masks;
		memcpy(p, hide_words.data(), tiles * sizeof(uint32_t));
		memcpy(static_cast<uint32_t *>(p) + from, hide_words.data() + from, (hide_words.size() - from) * sizeof(uint32_t));
	}
	device->unmap_host_buffer(*buf, Vulkan::MEMORY_ACCESS_WRITE_BIT);
	return true;
}

// Makes the pass's list the first time it is asked for.
bool Renderer::tile_hide_listed()
{
	if (!hide_pass_listed)
	{
		const auto t0 = hide_time ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
		hide_pass_listed = true;
		hide_listed[buffer_instance] = list_tile_hide();
		if (hide_time)
			hide_count[3] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
	}
	return hide_listed[buffer_instance];
}

// The binning shader's HIDE_MEMORY: RDRAM's size, bit 0 the flat upscaled layout, bit 1 the sample-major one.
uint32_t Renderer::tile_hide_memory(bool upscale) const
{
	return uint32_t(rdram_size) | (upscale && joey_up_flat ? 1u : 0u) | (upscale && sample_major() ? 2u : 0u);
}

bool Renderer::submit_tile_hide(Vulkan::CommandBuffer &cmd, bool upscale)
{
	if (!tile_hide_listed() || (upscale && !upscaling_multisampled_rdram))
		return false;
	cmd.set_specialization_constant_mask(0xff);
	cmd.set_specialization_constant(7, tile_hide_memory(upscale));
	if (!program_ready(cmd, lean_hide_program ? lean_hide_program : hide_program))
	{
		cmd.set_specialization_constant_mask(0x7f);
		return false;
	}
	hide_used = true;
	cmd.set_storage_buffer(0, 9, *hide_buffers[buffer_instance]);
	if (upscale)
		cmd.set_storage_buffer(0, 10, *upscaling_multisampled_rdram);
	else
		cmd.set_storage_buffer(0, 10, *rdram, rdram_offset, rdram_size);
	const uint32_t depth_index = fb.depth_addr >> 1;
	cmd.push_constants(&depth_index, 12, sizeof(depth_index));
	if (cover_px)
	{
		const uint32_t cells = cover.log2;
		cmd.push_constants(&cells, 16, sizeof(cells));
	}
	if (upscale)
	{
		if (!hide_upscaled++)
			LOGI("tile hide: first drops in an upscaled pass\n");
		if (!caps.super_sample_readback)
			return true; // the native pass counted it
	}
	if (!hide_count[1])
		LOGI("tile hide: first drops, %u jobs in pass %llu\n", unsigned(hide.drops.size()), (unsigned long long)hide_count[0]);
	hide_count[1]++;
	hide_count[2] += hide.drops.size();
	return true;
}

void Renderer::submit_tile_binning_combined(Vulkan::CommandBuffer &cmd, bool upscale)
{
	cmd.begin_region("tile-binning-combined");
	auto &instance = buffer_instances[buffer_instance];
	cmd.set_storage_buffer(0, 0, *instance.gpu.triangle_setup.buffer);
	cmd.set_storage_buffer(0, 1, *instance.gpu.scissor_setup.buffer);
	cmd.set_storage_buffer(0, 2, *instance.gpu.state_indices.buffer);
	cmd.set_storage_buffer(0, 3, *tile_binning_buffer);
	cmd.set_storage_buffer(0, 4, *tile_binning_buffer_coarse);

	if (!caps.ubershader)
	{
		cmd.set_storage_buffer(0, 5, *per_tile_offsets);
		cmd.set_storage_buffer(0, 6, *indirect_dispatch_buffer);
		cmd.set_storage_buffer(0, 7, *tile_work_list);
	}

	joey_write_work_bases(cmd);
	set_tile_binning_constants(cmd, upscale);

	struct PushData
	{
		uint32_t width, height;
		uint32_t num_primitives;
	} push = {};
	push.width = fb.width;
	push.height = fb.deduced_height;

	if (upscale)
	{
		push.width *= caps.scale.x;
		push.height *= caps.scale.y;
	}

	push.num_primitives = uint32_t(num_triangles());
	unsigned num_primitives_32 = (push.num_primitives + 31) / 32;

	cmd.push_constants(&push, 0, sizeof(push));

	auto &features = device->get_device_features();
	uint32_t subgroup_size = features.vk11_props.subgroupSize;

	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (caps.timestamp >= 2)
		start_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

	if (caps.subgroup_tile_binning)
	{
#ifdef PARALLEL_RDP_SHADER_DIR
		cmd.set_program("rdp://tile_binning_combined.comp", {
			{ "DEBUG_ENABLE", debug_channel ? 1 : 0 },
			{ "SUBGROUP", 1 },
			{ "UBERSHADER", int(caps.ubershader) },
			{ "SMALL_TYPES", caps.supports_small_integer_arithmetic ? 1 : 0 },
		});
#else
		cmd.set_program(shader_bank->tile_binning_combined);
#endif

		if (supports_subgroup_size_control(32, subgroup_size))
		{
			cmd.enable_subgroup_size_control(true);
			cmd.set_subgroup_size_log2(true, 5, Util::trailing_zeroes(subgroup_size));
		}
	}
	else
	{
#ifdef PARALLEL_RDP_SHADER_DIR
		cmd.set_program("rdp://tile_binning_combined.comp", {
			{ "DEBUG_ENABLE", debug_channel ? 1 : 0 },
			{ "SUBGROUP", 0 },
			{ "UBERSHADER", int(caps.ubershader) },
			{ "SMALL_TYPES", caps.supports_small_integer_arithmetic ? 1 : 0 },
		});
#else
		cmd.set_program(shader_bank->tile_binning_combined);
#endif

		subgroup_size = 32;
	}

	cmd.set_specialization_constant(0, subgroup_size);
	// A resting or empty list leaves the little-core devices' own path as it is.
	if (cover_on())
	{
		const auto t0 = hide_time ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
		cover.finish(fb.width);
		if (hide_time)
			cover_count[2] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
	}
	const bool listed = cover_on() && cover.any && !upscale && rg353_bin && hide_program && submit_tile_hide(cmd, upscale);
    if (rg353_bin && !upscale && rg353_count && !listed)
        rg353_union();
    if (!listed && rg353_bin && rg353_tiles >= 64 && !upscale &&
        !caps.subgroup_tile_binning && !debug_channel && !texpack_bank &&
        fb.fmt == FBFormat::RGBA5551 && fb.addr != fb.depth_addr)
    {
        cmd.set_program(rg353_bin);
        memcpy(cmd.allocate_constant_data(0, 9, sizeof(rg353_cut)), rg353_cut, sizeof(rg353_cut));
        bool ready = caps.force_sync;
        if (!ready && pipeline_worker)
        {
            Vulkan::DeferredPipelineCompile compile;
            cmd.extract_pipeline_state(compile);
            ready = rg353_bin->get_pipeline(compile.hash).pipeline != VK_NULL_HANDLE;
            if (!ready && pending_async_pipelines.insert(compile.hash).second)
            {
                LOGI("RG353 cull queued; using ordinary binning\n");
                pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
                pipeline_worker->push(std::move(compile));
            }
        }
        if (!ready)
            cmd.set_program(shader_bank->tile_binning_combined);
        else if (++rg353_hits == 1)
            LOGI("RG353 cull pass %u regions %u\n", rg353_hits, rg353_tiles);
    }
	else if (hide_program)
	{
		if (!listed && !submit_tile_hide(cmd, upscale))
			cmd.set_program(lean_program ? lean_program : shader_bank->tile_binning_combined);
		if (upscale && !caps.super_sample_readback)
			;
		else if (cover_px && (++cover_count[0] % 1000 == 0 || cover_count[0] == 25))
			LOGI("tile cover: %llu passes, %llu with a list; of %llu cell jobs %.1f%% go surely, %.1f%% if the depth before was far; %.1f us of CPU a pass (%llu primitives), %llu passes skipped\n",
			     (unsigned long long)cover_count[0], (unsigned long long)cover_count[1], (unsigned long long)cover.jobs,
			     100.0 * double(cover.sure_jobs) / double(std::max<uint64_t>(cover.jobs, 1)),
			     100.0 * double(cover.check_jobs) / double(std::max<uint64_t>(cover.jobs, 1)),
			     double(cover_count[2]) / 1000.0 / double(cover_count[0]), (unsigned long long)cover_count[3], (unsigned long long)cover_skipped);
		if (upscale && !caps.super_sample_readback)
			;
		else if (++hide_count[0] % 1000 == 0 || hide_count[0] == 250)
			LOGI("tile hide: %llu passes, %llu used it, %llu jobs offered in them; %.1f us of CPU a pass (%llu primitives)\n",
			     (unsigned long long)hide_count[0], (unsigned long long)hide_count[1], (unsigned long long)hide_count[2],
			     double(hide_count[3]) / 1000.0 / double(hide_count[0]), (unsigned long long)hide_count[4]);
	}

	unsigned meta_tiles_x = 8;
	unsigned meta_tiles_y = subgroup_size / meta_tiles_x;
	unsigned num_tiles_x = (push.width + ImplementationConstants::TileWidth - 1) / ImplementationConstants::TileWidth;
	unsigned num_tiles_y = (push.height + ImplementationConstants::TileHeight - 1) / ImplementationConstants::TileHeight;
	unsigned num_meta_tiles_x = (num_tiles_x + meta_tiles_x - 1) / meta_tiles_x;
	unsigned num_meta_tiles_y = (num_tiles_y + meta_tiles_y - 1) / meta_tiles_y;
	cmd.dispatch(num_primitives_32, num_meta_tiles_x, num_meta_tiles_y);

	{
		auto &work = Vulkan::JoeyGpuNote::work();
		(upscale ? work.passes_upscaled : work.passes).fetch_add(1, std::memory_order_relaxed);
		work.triangles.fetch_add(push.num_primitives, std::memory_order_relaxed);
		draw_window().add(upscale ? DrawWindow::Upscaled : DrawWindow::Native);
		draw_window().add(DrawWindow::Grid, num_tiles_x * num_tiles_y);
		work.tiles.fetch_add(num_tiles_x * num_tiles_y, std::memory_order_relaxed);
	}

	if (caps.timestamp >= 2)
	{
		end_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval("RDP GPU", std::move(start_ts), std::move(end_ts), "tile-binning");
	}

	cmd.enable_subgroup_size_control(false);
	cmd.end_region();
}

void Renderer::submit_update_upscaled_domain_external(Vulkan::CommandBuffer &cmd,
                                                      unsigned addr, unsigned length, unsigned pixel_size_log2)
{
	submit_update_upscaled_domain(cmd, ResolveStage::Pre, addr, addr, length, 1, pixel_size_log2);
}

void Renderer::submit_update_upscaled_domain(Vulkan::CommandBuffer &cmd, ResolveStage stage,
                                             unsigned addr, unsigned depth_addr,
                                             unsigned width, unsigned height,
                                             unsigned pixel_size_log2)
{
	// Paged upscaled RDRAM: the colour and depth pages this touches get slots first (a whole word either side).
	joey_upscale_map(addr & ~3u, (width * height + 4u) << pixel_size_log2);
	if (depth_addr != addr)
		joey_upscale_map(depth_addr & ~3u, (width * height + 4u) * 2u);
	joey_upscale_flush(cmd);
	if (joey_up_retry)
		return;

#ifdef PARALLEL_RDP_SHADER_DIR
	if (stage == ResolveStage::Pre)
		cmd.set_program("rdp://update_upscaled_domain_pre.comp");
	else if (stage == ResolveStage::Post)
		cmd.set_program("rdp://update_upscaled_domain_post.comp");
	else
		cmd.set_program("rdp://update_upscaled_domain_resolve.comp");
#else
	if (stage == ResolveStage::Pre)
		cmd.set_program(shader_bank->update_upscaled_domain_pre);
	else if (stage == ResolveStage::Post)
		cmd.set_program(shader_bank->update_upscaled_domain_post);
	else
		cmd.set_program(shader_bank->update_upscaled_domain_resolve);
#endif

	unsigned num_pixels = width * height;

	if (stage != ResolveStage::SSAAResolve)
	{
		// Ensure that we always process entire words, thus we avoid having to do weird swizzles,
		// and memory access patterns are linear with gl_GlobalInvocationID.x.
		addr &= ~3u;
		depth_addr &= ~3u;
		unsigned align_pixels = 4u >> pixel_size_log2;
		num_pixels = (num_pixels + align_pixels - 1u) & ~(align_pixels - 1u);
	}

	cmd.set_storage_buffer(0, 0, *rdram, rdram_offset,
	                       (stage == ResolveStage::SSAAResolve && !is_host_coherent ? 2 : 1) * rdram_size);
	cmd.set_storage_buffer(0, 1, *hidden_rdram);
	cmd.set_storage_buffer(0, 2, *upscaling_reference_rdram);
	cmd.set_storage_buffer(0, 3, *upscaling_multisampled_rdram);
	cmd.set_storage_buffer(0, 4, *upscaling_multisampled_hidden_rdram);
	cmd.set_storage_buffer(0, 9, *joey_write_mask);

	cmd.set_specialization_constant_mask(0x7f);
	cmd.set_specialization_constant(0, uint32_t(rdram_size));
	cmd.set_specialization_constant(1, pixel_size_log2);
	cmd.set_specialization_constant(2, int(addr == depth_addr));
	cmd.set_specialization_constant(3, ImplementationConstants::DefaultWorkgroupSize);
	cmd.set_specialization_constant(4, caps.scale.samples());
	if (stage != ResolveStage::Post)
	{
		// The pre and resolve passes' JOEY_UP_FLAT (joey_upscale_pages.h).
		cmd.set_specialization_constant_mask(0xff);
		cmd.set_specialization_constant(7, uint32_t(joey_up_flat));
	}
	if (stage == ResolveStage::SSAAResolve)
	{
		cmd.set_specialization_constant(6, uint32_t(!is_host_coherent));
		// Joey64: the resolve reads each pixel's samples four words at a time (update_upscaled_domain_resolve.comp),
		// on by default; N64_RESOLVE_VEC=0 turns it off. Constant 5 is its flags: bit 0 the dither (the bool it was, so
		// stock pipelines keep their keys), bit 1 this.
		// Sample-major puts successive samples in separate planes. Only interleaved samples are adjacent, so the
		// sample-major layout (SM8250) keeps the scalar read.
		const char *resolve_vec_env = getenv("N64_RESOLVE_VEC");
		const bool resolve_vec = !sample_major() && !(resolve_vec_env && *resolve_vec_env == '0');
		static bool resolve_vec_logged;
		if (!resolve_vec_logged)
		{
			resolve_vec_logged = true;
			LOGI("N64_RESOLVE_VEC: SSAA resolve reads %s\n", resolve_vec ? "4 samples a load" : "1 sample a load");
		}
		const bool vec = resolve_vec && caps.scale.samples() % 4 == 0;
		static bool vec_used_logged;
		if (vec && !vec_used_logged)
		{
			vec_used_logged = true;
			LOGI("N64_RESOLVE_VEC: first vec resolve at %ux (%u samples)\n", caps.upscaling, caps.scale.samples());
		}
		cmd.set_specialization_constant(5, uint32_t(caps.super_sample_readback_dither) | (uint32_t(vec) << 1u));
	}

	uint32_t num_workgroups_x, num_workgroups_y;

	if (stage == ResolveStage::SSAAResolve)
	{
		num_workgroups_x =
				(width + ImplementationConstants::DefaultWorkgroupSize - 1) /
				ImplementationConstants::DefaultWorkgroupSize;
		num_workgroups_y = height;
	}
	else
	{
		num_workgroups_x =
				(num_pixels + ImplementationConstants::DefaultWorkgroupSize - 1) /
				ImplementationConstants::DefaultWorkgroupSize;
		num_workgroups_y = 1;
	}

	struct Push
	{
		uint32_t pixels;
		uint32_t fb_addr, fb_depth_addr;
		uint32_t width, height;
	} push = {};
	push.pixels = num_pixels;
	push.fb_addr = addr >> pixel_size_log2;
	push.fb_depth_addr = depth_addr >> 1;
	push.width = width;
	push.height = height;

	cmd.push_constants(&push, 0, sizeof(push));

	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (caps.timestamp >= 2 && stage == ResolveStage::SSAAResolve)
		start_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
	cmd.dispatch(num_workgroups_x, num_workgroups_y, 1);
	if (caps.timestamp >= 2 && stage == ResolveStage::SSAAResolve)
	{
		end_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval("RDP GPU", std::move(start_ts), std::move(end_ts), "ssaa-resolve");
	}
}

void Renderer::submit_clear_super_sample_write_mask(Vulkan::CommandBuffer &cmd, unsigned width, unsigned height)
{
	// Pack 4x4 block of pixel's writemasks in one u32. Allows for one depth_blend workgroup to target a single u32
	// in all cases, which is nice :)
	unsigned blocks_x = (width + 3) / 4;
	unsigned blocks_y = (height + 3) / 4;
	unsigned num_words = blocks_x * blocks_y;
	unsigned num_workgroups = (num_words + ImplementationConstants::DefaultWorkgroupSize - 1) /
	                          ImplementationConstants::DefaultWorkgroupSize;

	joey_upscale_flush(cmd);
#ifdef PARALLEL_RDP_SHADER_DIR
	cmd.set_program("rdp://clear_super_sampled_write_mask.comp");
#else
	cmd.set_program(shader_bank->clear_super_sampled_write_mask);
#endif
	cmd.set_storage_buffer(0, 0, *joey_write_mask);

	cmd.set_specialization_constant_mask(1);
	cmd.set_specialization_constant(0, ImplementationConstants::DefaultWorkgroupSize);
	cmd.dispatch(num_workgroups, 1, 1);
	cmd.set_specialization_constant_mask(0);
}

void Renderer::submit_update_upscaled_domain(Vulkan::CommandBuffer &cmd, ResolveStage stage)
{
	unsigned pixel_size_log2;

	switch (fb.fmt)
	{
	case FBFormat::RGBA8888:
		pixel_size_log2 = 2;
		break;

	case FBFormat::RGBA5551:
	case FBFormat::IA88:
		pixel_size_log2 = 1;
		break;

	default:
		pixel_size_log2 = 0;
		break;
	}

	submit_update_upscaled_domain(cmd, stage, fb.addr, fb.depth_addr,
	                              fb.width, fb.deduced_height, pixel_size_log2);
}

namespace
{
struct DepthModule
{
	const uint8_t *packed;
	size_t bytes, size;
};

struct DepthMap
{
	unsigned format, alias, modes, mask;
	uint32_t words[44];
	DepthModule programs[3];
};

// A program's place in its unpacked column, in bytes.
struct DepthPlace
{
	uint32_t offset, size;
};

struct ScaledDepthMap
{
	unsigned format, alias, modes, mask;
	uint32_t words[44];
	DepthPlace programs[ExactDepth::ScaledColumns], rectangular[ExactDepth::RectangularColumns];
	bool snap;
};

struct TightDepthMap
{
	unsigned format, alias, modes, mask;
	uint32_t words[44];
	DepthPlace program;
	bool snap;
};

#include "../../joey/tight_depth.inc"
static_assert(sizeof(tight_depth) / sizeof(*tight_depth) == ExactDepth::TightCount, "tight depth map count");
#include "../../joey/exact_depth.inc"
#include "../../joey/scaled_depth.inc"
static_assert(sizeof(scaled_depth) / sizeof(*scaled_depth) == ExactDepth::Count, "scaled depth map count");
static_assert(sizeof(depth_maps) / sizeof(*depth_maps) == ExactDepth::Count, "depth map count");
}

void Renderer::configure_depth_maps()
{
	const char *setting = getenv("N64_EXACT_DEPTH");
	if (half_tiles() || (setting && *setting == '0') || getenv("N64_DB_STRIP") || !pipeline_worker || caps.force_sync ||
	    caps.ubershader || debug_channel || rdram_size != 8388608 ||
	    Limits::MaxWidth != 1024 || ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8)
		return;
	const auto &gpu = device->get_gpu_properties();
	auto selected = ExactDepth::select(gpu.vendorID, gpu.deviceName, caps.no_storage_16bit, is_host_coherent);
	if (selected != ExactDepth::Disabled && caps.upscaling > 1)
		selected = ExactDepth::scaled(selected);
	else if (selected == ExactDepth::Disabled && !caps.scale.any())
		selected = ExactDepth::select_scaled(gpu.vendorID, gpu.deviceName, caps.upscaling);
	if (selected == ExactDepth::Disabled || use_planes != (selected == ExactDepth::ScaledPlanes) ||
	    (ExactDepth::merges(selected) && !subgroup_merge))
		return;
	// The storage layout and small types each program was built for.
	const bool no8 = selected == ExactDepth::ScaledNo8 || selected == ExactDepth::ScaledPlanes ||
					 selected == ExactDepth::ScaledTight;
	if (no8 ? !caps.no_storage_8bit || caps.no_storage_16bit || caps.supports_small_integer_arithmetic :
	          (caps.no_storage_8bit && !caps.no_storage_16bit) ||
	          (!caps.no_storage_16bit && !caps.supports_small_integer_arithmetic))
		return;
	if (!device->get_device_features().enabled_features.shaderInt16 ||
	    !device->get_device_features().vk12_features.shaderInt8)
		return;
	if (selected >= ExactDepth::ScaledNarrow)
	{
		const unsigned column = selected - ExactDepth::ScaledNarrow;
		const auto &module = selected == ExactDepth::ScaledTight ? tight_module :
							 caps.scale.any() ? rect_columns[column] : scaled_columns[column];
		depth_code.resize(module.size / 4);
		if (ZSTD_decompress(depth_code.data(), module.size, module.packed, module.bytes) != module.size)
		{
			depth_code.clear();
			return;
		}
	}
	depth_variant = selected;
}

template <typename Map>
static bool depth_matches(const Map &map, const ExactDepth::Key &key, unsigned format, bool alias)
{
	return map.mask == key.mask && map.modes == key.modes && map.format == format &&
	       map.alias == unsigned(alias) && !memcmp(map.words, key.words, sizeof(map.words));
}

// Keep the common misses away from the full table. A bucket only narrows
// the search. Compare the entire key and preserve the original map order.
struct DepthIndex
{
	uint8_t head[256] = {}, next[ExactDepth::Count] = {};

	template <typename Key>
	static unsigned bucket(const Key &key)
	{
		unsigned h = key.mask * 31u + key.modes;
		for (unsigned i = 0; i < 4; i++)
			h = (h * 33u) ^ key.words[i];
		return (h * 2654435761u) >> 24;
	}

	template <typename Map>
	explicit DepthIndex(const Map (&maps)[ExactDepth::Count])
	{
		static_assert(ExactDepth::Count <= 255, "one-based depth index");
		for (unsigned n = ExactDepth::Count; n; --n)
		{
			auto &first = head[bucket(maps[n - 1])];
			next[n - 1] = first;
			first = uint8_t(n);
		}
	}
};

int Renderer::match_depth_map() const
{
	if (!depth_key.count || depth_key.count != stream.state_indices.size() || !fb.width || !fb.deduced_height ||
	    stream.span_info_jobs.empty() || texpack_bank || debug_channel)
		return -1;
	const auto format = unsigned(fb.fmt);
	const bool alias = fb.addr == fb.depth_addr;
	if (depth_variant == ExactDepth::ScaledTight)
	{
		for (unsigned i = 0; i < ExactDepth::TightCount; i++)
			if (tight_depth[i].snap == pass_snap && depth_matches(tight_depth[i], depth_key, format, alias))
				return int(i);
		return -1;
	}
	static const DepthIndex native_index(depth_maps), scaled_index(scaled_depth);
	const bool scaled = depth_variant >= ExactDepth::ScaledNarrow;
	const auto &index = scaled ? scaled_index : native_index;
	for (unsigned n = index.head[DepthIndex::bucket(depth_key)]; n; n = index.next[n - 1])
	{
		const unsigned i = n - 1;
		if (scaled)
		{
			if ((scaled_depth[i].snap == pass_snap || depth_variant == ExactDepth::ScaledPlanes) && depth_matches(scaled_depth[i], depth_key, format, alias))
				return ExactDepth::allowed(depth_variant, i) ? int(i) : -1;
		}
		else if (depth_matches(depth_maps[i], depth_key, format, alias))
			return ExactDepth::allowed(depth_variant, i) ? int(i) : -1;
	}
	return -1;
}

static unsigned depth_constant_mask(ExactDepth::Variant variant)
{
	// Tight passes specialize the primitive stride (5) as well as width and scale (6 and 7).
	return variant == ExactDepth::ScaledTight ? 0xe0 : variant >= ExactDepth::ScaledNarrow ? 0xc0 : 0;
}

// The command thread owns the programs. Only the requested map bits cross to the cache writer.
void Renderer::prepare_depth_map(Vulkan::CommandBuffer &cmd, unsigned index)
{
	const unsigned word = index / 32, bit = 1u << (index % 32);
	if (!(depth_bits[word].load(std::memory_order_relaxed) & bit))
		depth_bits[word].fetch_or(bit, std::memory_order_relaxed);

	// Never build a backlog behind the ordinary pipeline jobs. Prefer the current pass over saved hints.
	if (pipelines_done.load(std::memory_order_acquire) != pipelines_pushed.load(std::memory_order_relaxed))
		return;
	if (depth_requested[word] & bit)
	{
		index = ExactDepth::Count;
		for (unsigned n = 0; n < ExactDepth::Words; n++)
		{
			unsigned waiting = depth_bits[n].load(std::memory_order_relaxed) & ~depth_requested[n];
			if (waiting)
			{
				index = 32 * n + unsigned(__builtin_ctz(waiting));
				break;
			}
		}
	}
	if (!ExactDepth::allowed(depth_variant, index))
		return;
	depth_requested[index / 32] |= 1u << (index % 32);
	const bool scaled = depth_variant >= ExactDepth::ScaledNarrow;
	const bool tight = depth_variant == ExactDepth::ScaledTight;
	const auto &map = scaled_depth[index];
	const bool snap = tight ? tight_depth[index].snap : map.snap;
	if (scaled && caps.scale.any() && snap)
		return;
	std::vector<uint32_t> native;
	const uint32_t *code;
	size_t code_size;
	if (scaled)
	{
		const auto &place = tight ? tight_depth[index].program :
							(caps.scale.any() ? map.rectangular : map.programs)[depth_variant - ExactDepth::ScaledNarrow];
		code = depth_code.data() + place.offset / 4;
		code_size = place.size;
	}
	else
	{
		const auto &module = depth_maps[index].programs[depth_variant];
		native.resize(module.size / 4);
		if (ZSTD_decompress(native.data(), module.size, module.packed, module.bytes) != module.size)
			return;
		code = native.data();
		code_size = module.size;
	}
	auto layout = shader_bank->depth_blend->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
	// Width and scale remain specialization constants on the multi-resolution programs.
	layout.spec_constant_mask = depth_constant_mask(depth_variant);
	if (scaled && snap && depth_variant != ExactDepth::ScaledPlanes)
	{
		layout.sets[1].storage_buffer_mask |= 1;
		layout.sets[1].array_size[0] = 1;
	}
	auto *program = device->request_program(code, code_size, &layout);
	if (!program)
		return;
	depth_programs[index] = program;
	cmd.set_specialization_constant_mask(depth_constant_mask(depth_variant));
	cmd.set_program(program);
	Vulkan::DeferredPipelineCompile job;
	cmd.extract_pipeline_state(job);
	if (!program->get_pipeline(job.hash).pipeline && pending_async_pipelines.insert(job.hash).second)
	{
		pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
		pipeline_worker->push(std::move(job));
	}
	cmd.set_specialization_constant_mask(0xff);
}

bool Renderer::use_depth_map(Vulkan::CommandBuffer &cmd)
{
	prepare_depth_map(cmd, depth_map_index);
	auto *program = depth_programs[depth_map_index];
	if (!program)
		return false;
	cmd.set_specialization_constant_mask(depth_constant_mask(depth_variant));
	cmd.set_program(program);
	Vulkan::DeferredPipelineCompile probe;
	cmd.extract_pipeline_state(probe);
	// A different primitive stride needs a different pipeline for the same program.
	if (program->get_pipeline(probe.hash).pipeline ||
		(depth_variant == ExactDepth::ScaledTight && program_ready(cmd, program, true)))
	{
		if (!depth_logged)
		{
			LOGI("Using exact depth programs (variant %d).\n", int(depth_variant));
			depth_logged = true;
		}
		return true;
	}
	cmd.set_specialization_constant_mask(0xff);
	return false;
}

void Renderer::submit_depth_blend(Vulkan::CommandBuffer &cmd, Vulkan::Buffer &tmem, bool upscaled, bool force_write_mask)
{
	cmd.begin_region("render-pass");
	auto &instance = buffer_instances[buffer_instance];

	const uint32_t blend = 1u << (uint32_t(fb.fmt) * 2 + uint32_t(fb.addr == fb.depth_addr));
	if (!(blends_used.load(std::memory_order_relaxed) & blend))
		blends_used.fetch_or(blend, std::memory_order_relaxed);
	set_depth_blend_constants(cmd, uint32_t(fb.fmt), fb.addr == fb.depth_addr, upscaled, force_write_mask);

	if (upscaled)
	{
		// Paged upscaled RDRAM: the image's colour and depth pages get slots first.
		const unsigned size_log2 = fb.fmt == FBFormat::RGBA8888 ? 2 : (fb.fmt == FBFormat::RGBA5551 || fb.fmt == FBFormat::IA88) ? 1 : 0;
		joey_upscale_map(fb.addr & ~3u, (fb.width * fb.deduced_height + 4u) << size_log2);
		if (fb.depth_addr != fb.addr)
			joey_upscale_map(fb.depth_addr & ~3u, (fb.width * fb.deduced_height + 4u) * 2u);
		joey_upscale_flush(cmd);
		cmd.set_storage_buffer(0, 0, *upscaling_multisampled_rdram);
	}
	else
		cmd.set_storage_buffer(0, 0, *rdram, rdram_offset, rdram_size * (is_host_coherent ? 1 : 2));
	cmd.set_storage_buffer(0, 1, upscaled ? *upscaling_multisampled_hidden_rdram : *hidden_rdram);
	cmd.set_storage_buffer(0, 2, tmem);
	cmd.set_storage_buffer(0, 9, *joey_write_mask);

	if (!caps.ubershader)
	{
		cmd.set_storage_buffer(0, 3, *per_tile_shaded_color);
		cmd.set_storage_buffer(0, 4, *per_tile_shaded_depth);
		cmd.set_storage_buffer(0, 5, *per_tile_shaded_shaded_alpha);
		cmd.set_storage_buffer(0, 6, *per_tile_shaded_coverage);
		cmd.set_storage_buffer(0, 7, *per_tile_offsets);
	}

	cmd.set_storage_buffer(1, 0, *instance.gpu.triangle_setup.buffer);
	cmd.set_storage_buffer(1, 1, *instance.gpu.attribute_setup.buffer);
	cmd.set_storage_buffer(1, 2, *instance.gpu.derived_setup.buffer);
	cmd.set_storage_buffer(1, 3, *instance.gpu.scissor_setup.buffer);
	cmd.set_storage_buffer(1, 4, *instance.gpu.static_raster_state.buffer);
	cmd.set_storage_buffer(1, 5, *instance.gpu.depth_blend_state.buffer);
	cmd.set_storage_buffer(1, 6, *instance.gpu.state_indices.buffer);
	cmd.set_storage_buffer(1, 7, *instance.gpu.tile_info_state.buffer);
	cmd.set_storage_buffer(1, 8, *span_setups);
	cmd.set_storage_buffer(1, 9, *instance.gpu.span_info_offsets.buffer);
	cmd.set_buffer_view(1, 10, *blender_divider_buffer);
	cmd.set_storage_buffer(1, 11, *tile_binning_buffer);
	cmd.set_storage_buffer(1, 12, *tile_binning_buffer_coarse);

	auto *global_fb_info = cmd.allocate_typed_constant_data<GlobalFBInfo>(2, 0, 1);

	GlobalState push = {};
	push.fb_width = fb.width;
	push.fb_height = fb.deduced_height;

	if (upscaled)
	{
		push.fb_width *= caps.scale.x;
		push.fb_height *= caps.scale.y;
	}

	switch (fb.fmt)
	{
	case FBFormat::I4:
		push.addr_index = fb.addr;
		global_fb_info->fb_size = 0;
		global_fb_info->dx_mask = 0;
		global_fb_info->dx_shift = 0;
		break;

	case FBFormat::I8:
		push.addr_index = fb.addr;
		global_fb_info->fb_size = 1;
		global_fb_info->dx_mask = ~7u;
		global_fb_info->dx_shift = 3;
		break;

	case FBFormat::RGBA5551:
	case FBFormat::IA88:
		push.addr_index = fb.addr >> 1u;
		global_fb_info->fb_size = 2;
		global_fb_info->dx_mask = ~3u;
		global_fb_info->dx_shift = 2;
		break;

	case FBFormat::RGBA8888:
		push.addr_index = fb.addr >> 2u;
		global_fb_info->fb_size = 4;
		global_fb_info->dx_mask = ~1u;
		global_fb_info->dx_shift = 1;
		break;
	}

	global_fb_info->base_primitive_index = base_primitive_index;

	push.depth_addr_index = fb.depth_addr >> 1;
	unsigned num_primitives_32 = (num_triangles() + 31) / 32;
	push.group_mask = (1u << num_primitives_32) - 1;
	cmd.push_constants(&push, 0, sizeof(push));

	// Keep the normal path, including its depth-read shortcut, until a matching program is ready.
	bool exact = false;
	if (caps.upscaling == 1)
		exact = depth_map_index >= 0 && !upscaled && !force_write_mask && pass_max_prims() == 992 &&
		        overlay_index < 0 && rg353_index < 0 && depth_blend_scaling == unsigned(!is_host_coherent) &&
		        use_depth_map(cmd);
	else if (upscaled && force_write_mask && !pass_single && (!pass_snap || snap_d) &&
	         fine_dither == (depth_variant != ExactDepth::ScaledWide && depth_variant != ExactDepth::ScaledCoherent) &&
	         (pass_max_prims() == 992 || depth_variant == ExactDepth::ScaledTight) &&
	         depth_started.load(std::memory_order_acquire))
	{
		// The grouped rasterizer is chosen during this pass, after uploading the state indices.
		depth_map_index = match_depth_map();
		exact = depth_map_index >= 0 && use_depth_map(cmd);
	}
	if (!exact && caps.ubershader)
	{
#ifdef PARALLEL_RDP_SHADER_DIR
		cmd.set_program("rdp://ubershader.comp", {
				{ "DEBUG_ENABLE", debug_channel ? 1 : 0 },
				{ "SMALL_TYPES", caps.supports_small_integer_arithmetic ? 1 : 0 },
				{ "SUBGROUP", caps.subgroup_depth_blend ? 1 : 0 },
		});
#else
		cmd.set_program(texpack_bank ? (texpack_image ? texpack_bank->ubershader_img : texpack_bank->ubershader) :
		                shader_bank->ubershader);
#endif
		if (texpack_image)
			cmd.set_texture(1, 13, texpack_image->get_view(), Vulkan::StockSampler::LinearClamp);
		else if (texpack_bank)
			cmd.set_storage_buffer(1, 13, *texpack_texels);
	}
	else if (!exact)
	{
#ifdef PARALLEL_RDP_SHADER_DIR
		cmd.set_program("rdp://depth_blend.comp", {
				{ "DEBUG_ENABLE", debug_channel ? 1 : 0 },
				{ "SMALL_TYPES", caps.supports_small_integer_arithmetic ? 1 : 0 },
				{ "SUBGROUP", caps.subgroup_depth_blend ? 1 : 0 },
		});
#else
		// Without a depth comparison in the pass the old depth isn't read. Until that program is built, the ordinary one.
		auto *skip = depth_skip[!upscaled ? 0 : pass_snap && snap_d ? 2 : 1];
		if (!skip || (texpack_bank && !pack_plain()) || (upscaled && pass_single) || fb.addr == fb.depth_addr ||
		    (!upscaled && (overlay_index >= 0 || rg353_index >= 0)) || !pass_skips_depth_read())
			skip = nullptr;
		if (skip)
		{
			const uint32_t fine = upscaled && fine_dither ? FineBitsAny : 0u;
			cmd.set_specialization_constant(7, depth_blend_scaling | DepthSkipBit | fine);
			if (program_ready(cmd, skip))
				depth_blend_scaling |= DepthSkipBit;
			else
			{
				cmd.set_specialization_constant(7, depth_blend_scaling | fine);
				skip = nullptr;
			}
		}
		if (depth_skip[0])
		{
			// Passes and the 8x8 groups of each pass's box, native and upscaled.
			unsigned gw = (push.fb_width + 7) / 8, gh = (push.fb_height + 7) / 8, x0, y0, x1, y1;
			uint64_t *n = depth_skip_count[upscaled ? 1 : 0];
			const uint64_t groups = joey_box_tiles(joey_pass, upscaled ? caps.scale : Upscale(), gw, gh, x0, y0, x1, y1) ?
			                        uint64_t(x1 - x0 + 1) * (y1 - y0 + 1) : uint64_t(gw) * gh;
			n[0] += skip != nullptr;
			n[1]++;
			n[2] += skip ? groups : 0;
			n[3] += groups;
			const uint64_t all = depth_skip_count[0][1] + depth_skip_count[1][1];
			if (all == 20 || all % 2000 == 0)
			{
				const auto &a = depth_skip_count[0], &b = depth_skip_count[1];
				LOGI("depth read skipped: native %llu of %llu passes, %llu of %llu groups; up %llu of %llu passes, %llu of %llu groups\n",
				     (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3],
				     (unsigned long long)b[0], (unsigned long long)b[1], (unsigned long long)b[2], (unsigned long long)b[3]);
			}
		}
		if (skip)
			cmd.set_program(skip);
		else if (upscaled && pass_single)
            cmd.set_program(pass_snap ? snap_single : plain_single);
        else
            cmd.set_program(!upscaled ? shader_bank->depth_blend : pass_snap && snap_d ? snap_d : upscaled_blend());
		if (upscaled && fine_dither && !pass_single && !texpack_bank)
		{
			// The shader made for what this pass has, once it is built; until then the one for any pass.
			const uint32_t any = depth_blend_scaling | FineBitsAny, exact = depth_blend_scaling | pass_fine_bits();
			auto *program = skip ? skip : pass_snap && snap_d ? snap_d : upscaled_blend();
			cmd.set_specialization_constant(7, exact);
			if (exact != any && !program_ready(cmd, program, true))
				cmd.set_specialization_constant(7, any);
		}
		if (native_depth && !upscaled && !texpack_bank)
		{
			native_count[0] += native_prims != 0;
			native_count[4] += native_prims;
			native_count[5] += num_triangles();
			auto *shortcut = skip ? depth_skip[3] : native_depth;
			if (native_prims && shortcut && !program_ready(cmd, shortcut))
				cmd.set_program(skip ? skip : shader_bank->depth_blend);
			if (++native_count[1] % 2000 == 0 || native_count[1] == 250)
				LOGI("native blend per pass: %llu of %llu passes, %llu of %llu states, %llu of %llu primitives\n",
				     (unsigned long long)native_count[0], (unsigned long long)native_count[1], (unsigned long long)native_count[2],
				     (unsigned long long)native_count[3], (unsigned long long)native_count[4], (unsigned long long)native_count[5]);
		}
#endif
	}

	if (overlay_index >= 0 && !upscaled && !caps.ubershader)
    {
        uint32_t selected = uint32_t(overlay_index);
        overlay_bind(cmd, selected, force_write_mask);
        cmd.push_constants(&selected, sizeof(push), sizeof(selected));
        overlay_index = -1;
    }
    else if (rg353_index >= 0 && !upscaled && !caps.ubershader)
    {
        static_assert(sizeof(push)==20, "unexpected GlobalState");
        uint32_t selected = rg353_prefix;
        rg353_bind(cmd, unsigned(rg353_index), force_write_mask);
        cmd.push_constants(&selected, sizeof(push), sizeof(selected));
        rg353_index = -1;
    }

    Vulkan::QueryPoolHandle start_ts, end_ts;
	if (caps.timestamp >= 2)
		start_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

	if (joey_dbox_stats_on())
	{
		unsigned gw = (push.fb_width + 7) / 8, gh = (push.fb_height + 7) / 8, tx0, ty0, tx1, ty1;
		joey_dbox_disp++;
		if (upscaled)
			joey_dbox_disp_up++;
		joey_dbox_full += uint64_t(gw) * gh;
		if (joey_box_tiles(joey_pass, upscaled ? caps.scale : Upscale(), gw, gh, tx0, ty0, tx1, ty1))
			joey_dbox_box += uint64_t(tx1 - tx0 + 1) * (ty1 - ty0 + 1);
		joey_dbox_states += caps.ubershader ? 0u : unsigned(num_raster_states());
		joey_dbox_prims += num_triangles();
		if (joey_dbox_disp % 1000 == 0)
		{
			LOGI("dbox stats: %llu depth-blend dispatches (%llu upscaled), workgroups %llu, inside the primitives' box %llu "
			     "(%.1f%%), per dispatch %.0f workgroups, %.1f raster states, %.1f primitives\n",
			     (unsigned long long)joey_dbox_disp, (unsigned long long)joey_dbox_disp_up,
			     (unsigned long long)joey_dbox_full, (unsigned long long)joey_dbox_box,
			     joey_dbox_full ? 100.0 * double(joey_dbox_box) / double(joey_dbox_full) : 0.0,
			     double(joey_dbox_full) / double(joey_dbox_disp), double(joey_dbox_states) / double(joey_dbox_disp),
			     double(joey_dbox_prims) / double(joey_dbox_disp));
			joey_dbox_disp = joey_dbox_disp_up = joey_dbox_full = joey_dbox_box = joey_dbox_states = joey_dbox_prims = 0;
		}
	}
	const unsigned groups_per_tile = half_tiles() ? 2u : 1u;
	bool joey_dispatched = false;
	if (joey_dbox_on() && !caps.ubershader)
	{
		unsigned gw = (push.fb_width + 7) / 8, gh = (push.fb_height + 7) / 8, tx0, ty0, tx1, ty1;
		if (joey_box_tiles(joey_pass, upscaled ? caps.scale : Upscale(), gw, gh, tx0, ty0, tx1, ty1))
		{
			GlobalState boxed = push;
			boxed.fb_width |= tx0 << 16;
			boxed.fb_height |= ty0 << 16;
			cmd.push_constants(&boxed, 0, sizeof(boxed));
			cmd.dispatch(tx1 - tx0 + 1, groups_per_tile * (ty1 - ty0 + 1), 1);
		}
		joey_dispatched = true;
	}
	if (!joey_dispatched)
		cmd.dispatch((push.fb_width + 7) / 8, groups_per_tile * ((push.fb_height + 7) / 8), 1);

	if (caps.timestamp >= 2)
	{
		end_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval("RDP GPU", std::move(start_ts), std::move(end_ts), "depth-blending");
	}

	cmd.end_region();
}

void Renderer::submit_render_pass(Vulkan::CommandBuffer &cmd)
{
	bool need_render_pass = fb.width != 0 && fb.deduced_height != 0 && !stream.span_info_jobs.empty();
	bool need_tmem_upload = !stream.tmem_upload_infos.empty();
	bool need_submit = need_render_pass || need_tmem_upload;
	if (!need_submit)
		return;

	Vulkan::QueryPoolHandle render_pass_start, render_pass_end;
	if (caps.timestamp >= 1 || joey_gpu_time_on(device))
		render_pass_start = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

	if (debug_channel)
		cmd.begin_debug_channel(this, "Debug", 16 * 1024 * 1024);

	// Here we run 3 dispatches in parallel. Span setup and TMEM instances are low occupancy kind of jobs, but the binning
	// pass should dominate here unless the workload is trivial.
	if (need_render_pass && seen_frame && caps.upscaling == 1)
		note_seen_pass();
	if (need_render_pass)
	{
		pick_spacing(cmd, false);
		if (lean_program)
			submit_coarse_clear(cmd, false);
		submit_span_setup_jobs(cmd, false);
		if (lean_program)
			cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
			            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
		submit_tile_binning_combined(cmd, false);
		if (caps.upscaling > 1)
			submit_update_upscaled_domain(cmd, ResolveStage::Pre);
	}

	if (need_tmem_upload)
		update_tmem_instances(cmd);

	cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
	            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | (!caps.ubershader ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0),
	            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
	            (texel_data ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0) |
	            (!caps.ubershader ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0));

	if (need_render_pass && !caps.ubershader)
	{
		submit_rasterization(cmd, need_tmem_upload ? *tmem_instances : *tmem, false);
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
	}

	if (need_render_pass)
		submit_depth_blend(cmd, need_tmem_upload ? *tmem_instances : *tmem, false, false);
	pass_spacing = 0;

	if (!caps.ubershader)
		clear_indirect_buffer(cmd);

	if (render_pass_is_upscaled())
	{
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

		// TODO: Could probably do this reference update in the render pass itself,
		// just write output to two buffers ... This is more composable for now.
		submit_update_upscaled_domain(cmd, ResolveStage::Post);
	}

	if (caps.timestamp >= 1 || joey_gpu_time_on(device))
	{
		render_pass_end = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval("RDP GPU", std::move(render_pass_start), std::move(render_pass_end), "render-pass");
	}
}

// The upscaled pass waits for its span setup before it bins. The two share no buffer, so none should be needed, and why it helps isn't
// known; but without it the Adreno 722 now and then leaves the same few tiles unshaded for a frame at 4x (Mario Kart 64 44 tiles, Smash's
// character select 8), on two drivers and with grouped shading on or off. Measured there with a tile check: no wait 7 losses in 4,204 s,
// this one 0 in 1,969 s; execution only isn't enough (5 in 786 s), nor is a full barrier at the start of the pass (1 in 538 s).
// Speed: within 0.5% on seven GPUs. The 1x pass is left as it was.
// N64_BIN_SYNC=0 (dev): no wait.
static void wait_for_spans(Vulkan::CommandBuffer &cmd)
{
	static const bool on = [] {
		const char *e = getenv("N64_BIN_SYNC");
		const bool v = !(e && *e == '0');
		LOGI("Wait before binning: %u (N64_BIN_SYNC).\n", v ? 2u : 0u);
		return v;
	}();
	if (on)
		cmd.barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
}

void Renderer::submit_render_pass_upscaled(Vulkan::CommandBuffer &cmd)
{
	cmd.begin_region("render-pass-upscaled");
	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (caps.timestamp >= 1 || joey_gpu_time_on(device))
		start_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

	bool need_tmem_upload = !stream.tmem_upload_infos.empty();

	if (seen_frame)
		note_seen_pass();
	pick_spacing(cmd, true);
	if (lean_program)
		submit_coarse_clear(cmd, true);
	submit_span_setup_jobs(cmd, true);
	wait_for_spans(cmd);
	// The hidden-tile check reads the upscaled depth, so the CPU's writes go up before it, not beside it.
	const bool hide_after_update = hide_program && caps.super_sample_readback && tile_hide_listed();
	if (hide_after_update)
	{
		submit_update_upscaled_domain(cmd, ResolveStage::Pre);
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
	}
	submit_tile_binning_combined(cmd, true);
	if (caps.super_sample_readback)
	{
		if (!hide_after_update)
			submit_update_upscaled_domain(cmd, ResolveStage::Pre);
		submit_clear_super_sample_write_mask(cmd, fb.width, fb.deduced_height);
		if (need_tmem_upload)
			update_tmem_instances(cmd);
	}

	cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
	            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
	            (!caps.ubershader ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0),
	            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
	            (texel_data ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0) |
	            (!caps.ubershader ? VK_ACCESS_INDIRECT_COMMAND_READ_BIT : 0));

	if (!caps.ubershader)
	{
		submit_rasterization(cmd, need_tmem_upload ? *tmem_instances : *tmem, true);
        if (snap_audit && snap_r)
            cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		            VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
	}

	submit_depth_blend(cmd, need_tmem_upload ? *tmem_instances : *tmem, true, caps.super_sample_readback);
	pass_spacing = 0;
	if (!caps.ubershader)
		clear_indirect_buffer(cmd);

	if (caps.super_sample_readback)
	{
		cmd.begin_region("ssaa-resolve");
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

		submit_update_upscaled_domain(cmd, ResolveStage::SSAAResolve);
		cmd.end_region();
	}

	if (caps.timestamp >= 1 || joey_gpu_time_on(device))
	{
		end_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval("RDP GPU", std::move(start_ts), std::move(end_ts), "render-pass-upscaled");
	}
	cmd.end_region();
}

void Renderer::submit_render_pass_end(Vulkan::CommandBuffer &cmd)
{
	base_primitive_index += uint32_t(stream.triangle_setup.size());
	cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
	            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
}

// Joey64 (ten ideas #1 and #3, 2026-12-05): why render passes flush and why the queue submits, counted always (relaxed
// adds, once per pass) and printed and reset on the N64_RDP_WAITSTATS=1 line. joey_flush_why: 0 every drawn pass,
// 1 triangles full, 2 a state cache full, 3 span setups full, 4 shaded tiles full. joey_submit_why: 0 every submit with a
// command buffer, 1 pending passes, 2 pending primitives, 3 GPU idle, 4 time since the last submit.
std::atomic<uint32_t> joey_flush_why[5], joey_submit_why[5];

// Joey64 DEV (ten ideas #1, 2026-12-05): the submit rules below as switches, to measure fewer, bigger submits on drivers
// that pay per submit (Mali-G52's driver thread; Adreno 61x). N64_RDP_SUBMIT_US=<n>: the time rule in microseconds (1000;
// 0 turns the rule off). N64_RDP_SUBMIT_IDLE=0: no submit just because the GPU has nothing queued. N64_RDP_SUBMIT_PASSES=<n>:
// pending passes before a submit (8). Unset = upstream's rules.
static int64_t joey_submit_ns()
{
	static const int64_t ns = [] {
		const char *e = getenv("N64_RDP_SUBMIT_US");
		return e && *e ? int64_t(strtoul(e, nullptr, 0)) * 1000 : int64_t(1000000);
	}();
	return ns;
}
static bool joey_submit_idle()
{
	static const bool on = !(getenv("N64_RDP_SUBMIT_IDLE") && *getenv("N64_RDP_SUBMIT_IDLE") == '0');
	return on;
}
static unsigned joey_submit_passes()
{
	static const unsigned n = [] {
		const char *e = getenv("N64_RDP_SUBMIT_PASSES");
		unsigned v = e && *e ? unsigned(strtoul(e, nullptr, 0)) : 0;
		return v ? v : ImplementationConstants::MaxPendingRenderPassesBeforeFlush;
	}();
	return n;
}

void Renderer::maintain_queues()
{
	// Some conditions dictate if we should flush a render pass.
	// These heuristics ensures we don't wait too long to flush render passes,
	// and also ensure that we don't spam submissions too often, causing massive bubbles on GPU.

	// If we get a lot of small render passes in a row, it makes sense to batch them up, e.g. 8 at a time.
	// If we get 2 full render passes of ~256 primitives, that's also a good indication we should flush since we're getting spammed.
	// If we have no pending submissions, the GPU is idle and there is no reason not to submit.
	// If we haven't submitted anything in a while (1.0 ms), it's probably fine to submit again.
	const unsigned max_passes = joey_submit_passes();
	const int64_t max_ns = joey_submit_ns();
	unsigned why = 0;
	if (pending_render_passes >= max_passes ||
	    (ssrb_live() && pending_render_passes_upscaled >= max_passes))
		why = 1;
	else if (pending_primitives >= pass_size.prims ||
	         pending_primitives_upscaled >= pass_size.prims)
		why = 2;
	else if (joey_submit_idle() && active_submissions.load(std::memory_order_relaxed) == 0)
		why = 3;
	else if (max_ns > 0 && int64_t(Util::get_current_time_nsecs() - last_submit_ns) > max_ns)
		why = 4;
	if (why)
	{
		joey_submit_why[why].fetch_add(1, std::memory_order_relaxed);
		submit_to_queue();
	}
}

void Renderer::lock_command_processing()
{
	idle_lock.lock();
}

void Renderer::unlock_command_processing()
{
	idle_lock.unlock();
}

void Renderer::maintain_queues_idle()
{
	std::lock_guard<std::mutex> holder{idle_lock};
	if (pending_primitives >= ImplementationConstants::MinimumPrimitivesForIdleFlush ||
	    pending_render_passes >= ImplementationConstants::MinimumRenderPassesForIdleFlush)
	{
		{ joey_flush_tag = 11; flush_queues(); }
		submit_to_queue();
	}
}

void Renderer::enqueue_fence_wait(Vulkan::Fence fence, uint64_t draw_seq)
{
	CoherencyOperation op;
	op.fence = std::move(fence);
	op.draw_seq = draw_seq;
	op.unlock_cookie = &active_submissions;
	active_submissions.fetch_add(1, std::memory_order_relaxed);
	processor.enqueue_coherency_operation(std::move(op));
	last_submit_ns = Util::get_current_time_nsecs();
}

void Renderer::submit_to_queue()
{
	bool pending_host_visible_render_passes =
			(ssrb_live() ? pending_render_passes_upscaled : pending_render_passes) != 0;
	bool pending_upscaled_passes = pending_render_passes_upscaled != 0;
	pending_render_passes = 0;
	pending_render_passes_upscaled = 0;
	pending_primitives = 0;
	pending_primitives_upscaled = 0;
	// Draw numbers: the passes in stream.cmd hold every draw up to flushed_draws. Published with the operation that
	// lands them: the copy-back, or the fence when the GPU writes RDRAM itself. At 1x only (upscaled passes can be held
	// back and copy back later); the reader falls back to timeline values otherwise.
	const uint64_t draw_seq = (pending_host_visible_render_passes && !pending_upscaled_passes) ? flushed_draws : 0;

	if (!stream.cmd)
	{
		if (pending_host_visible_render_passes)
		{
			Vulkan::Fence fence;
			device->submit_empty(Vulkan::CommandBuffer::Type::AsyncCompute, &fence);
			enqueue_fence_wait(fence);
		}
		return;
	}

	bool need_host_barrier = is_host_coherent || !incoherent.staging_readback;

	// If we maintain queues in-between doing 1x render pass and upscaled render pass,
	// we haven't flushed memory yet.
	bool need_memory_flush = pending_host_visible_render_passes && !pending_upscaled_passes;
	stream.cmd->barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
	                    need_memory_flush ? VK_ACCESS_MEMORY_WRITE_BIT : 0,
	                    (need_host_barrier ? VK_PIPELINE_STAGE_2_HOST_BIT : VK_PIPELINE_STAGE_2_COPY_BIT),
	                    (need_host_barrier ? VK_ACCESS_HOST_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT));

	Vulkan::Fence fence;

	if (is_host_coherent)
	{
		device->submit(stream.cmd, &fence);
		joey_submit_why[0].fetch_add(1, std::memory_order_relaxed);
		if (pending_host_visible_render_passes)
		{
			enqueue_fence_wait(fence, draw_seq);
			if (draw_seq)
				submitted_draws = draw_seq;
		}
	}
	else
	{
		CoherencyOperation op;
		if (pending_host_visible_render_passes)
			resolve_coherency_gpu_to_host(op, *stream.cmd);

		device->submit(stream.cmd, &fence);
		joey_submit_why[0].fetch_add(1, std::memory_order_relaxed);

		if (pending_host_visible_render_passes)
		{
			// The number goes on the copy-back when there is one (it runs after the fence's own operation).
			enqueue_fence_wait(fence, op.copies.empty() ? draw_seq : 0);
			op.fence = fence;
			op.draw_seq = draw_seq;
			if (!op.copies.empty())
				processor.enqueue_coherency_operation(std::move(op));
			if (draw_seq)
				submitted_draws = draw_seq;
		}
	}

	Util::for_each_bit64(sync_indices_needs_flush, [&](unsigned bit) {
		auto &sync = internal_sync[bit];
		sync.fence = fence;
	});
	sync_indices_needs_flush = 0;
	stream.cmd.reset();
}

void Renderer::reset_context()
{
	const bool had_primitives = stream.triangle_setup.size() != 0;
	stream.scissor_setup.reset();
	stream.static_raster_state_cache.reset();
	stream.depth_blend_state_cache.reset();
	stream.tile_info_state_cache.reset();
	memo_dirty = 255;
	if (simple_blend && num_triangles())
	{
		simple_count[0] += simple_prims != 0;
		simple_count[2] += simple_prims;
		simple_count[3] += num_triangles();
		if (++simple_count[1] % 2000 == 0 || simple_count[1] == 20)
			LOGI("simple blends: in %llu of %llu passes, %llu of %llu primitives\n", (unsigned long long)simple_count[0],
			     (unsigned long long)simple_count[1], (unsigned long long)simple_count[2], (unsigned long long)simple_count[3]);
	}
	simple_prims = 0;
	seen_fine = {};
	stream.triangle_setup.reset();
	joey_box_reset(joey_pass);
	stream.attribute_setup.reset();
	stream.derived_setup.reset();
	stream.state_indices.reset();
	stream.span_info_offsets.reset();
	stream.span_info_jobs.reset();
	if (joey_tilemem_log_on() && stream.max_shaded_tiles)
	{
		unsigned st = 0, used = 0;
		for (unsigned i = 0; i < Limits::MaxStaticRasterizationStates; i++)
		{
			if (joey_tm_state_bound[i])
				used++;
			st = std::max(st, joey_tm_state_bound[i]);
			joey_tm_state_bound[i] = 0;
		}
		joey_tm_peak_total = std::max(joey_tm_peak_total, stream.max_shaded_tiles);
		joey_tm_peak_state = std::max(joey_tm_peak_state, st);
		joey_tm_peak_states = std::max(joey_tm_peak_states, used);
		joey_tm_sum_total += stream.max_shaded_tiles;
		joey_tm_passes++;
		if (stream.max_shaded_tiles + joey_tile_reserve(stream.scissor_state) > caps.max_num_tile_instances)
			joey_tm_tilefull++;
		auto now = std::chrono::steady_clock::now();
		if (now - joey_tm_last_log > std::chrono::seconds(5))
		{
			joey_tm_last_log = now;
			LOGI("tilemem: scale %u, cap %u tile instances a pass (x%u states), peak bound %u total, %u in one state, %u states; mean %.0f; %u passes, %u hit the cap; tiles %ux%u\n",
			     caps.upscaling, caps.max_num_tile_instances, Limits::MaxStaticRasterizationStates, joey_tm_peak_total, joey_tm_peak_state,
			     joey_tm_peak_states, joey_tm_passes ? double(joey_tm_sum_total) / joey_tm_passes : 0.0, joey_tm_passes, joey_tm_tilefull,
			     caps.max_tiles_x, caps.max_tiles_y);
		}
	}
	stream.max_shaded_tiles = 0;
	native_prims = 0;
	memset(stream.state_tiles, 0, sizeof(stream.state_tiles));
    memset(stream.snap_states,0,sizeof(stream.snap_states));
	if (hide_program)
		next_tile_hide(had_primitives);

	fb.deduced_height = 0;
	fb.depth_write_height = 0;
	fb.color_write_pending = false;
	fb.depth_write_pending = false;

	stream.tmem_upload_infos.clear();
}

void Renderer::begin_new_context()
{
	buffer_instance = (buffer_instance + 1) % num_sync_states;
	reset_context();
	bind_stream_instance();
}

// The next context's streams are written straight into this instance's upload
// buffers, so the GPU must be done with what it last read from them before the
// first primitive is added, not just before the flush.
void Renderer::bind_stream_instance()
{
	auto &instance = buffer_instances[buffer_instance];
	auto &sync = internal_sync[buffer_instance];

	if (sync_indices_needs_flush & (1ull << buffer_instance))
		submit_to_queue();

	if (sync.fence)
	{
		Vulkan::QueryPoolHandle start_ts, end_ts;
		if (caps.timestamp)
			start_ts = device->write_calibrated_timestamp();
		const uint64_t wait_t0 = Util::get_current_time_nsecs();
		sync.fence->wait();
		const uint64_t waited = Util::get_current_time_nsecs() - wait_t0;
		if (waited > 20000)
		{
			draw_window().add(DrawWindow::SlotWaits);
			draw_window().add(DrawWindow::SlotWaitNs, waited);
			// On the command ring's worker the emulation thread runs on, so it isn't a wait of that thread's.
			if (joey_emulation_thread)
			{
				joey_wait_total_ns.fetch_add(waited, std::memory_order_relaxed);
				joey_slot_wait_total_ns.fetch_add(waited, std::memory_order_relaxed);
			}
		}
		if (caps.timestamp)
		{
			end_ts = device->write_calibrated_timestamp();
			device->register_time_interval("RDP CPU", std::move(start_ts), std::move(end_ts), "render-pass-fence");
		}
		sync.fence.reset();
	}

	if (auto &buf = census[buffer_instance]) {
        auto *p = static_cast<const uint32_t *>(device->map_host_buffer(*buf,Vulkan::MEMORY_ACCESS_READ_BIT));
        LOGI("Snap pass %u %u %u %u %u %u %u %u\n",p[0],p[1],p[2],p[3],p[4],p[5],p[6],p[7]);
        device->unmap_host_buffer(*buf,Vulkan::MEMORY_ACCESS_READ_BIT,0,32);
        buf.reset();
    }
    // The upload buffers are host visible, so they always map.
	const Vulkan::MemoryAccessFlags w = Vulkan::MEMORY_ACCESS_WRITE_BIT;
	stream.triangle_setup.bind(device->map_host_buffer(*instance.cpu.triangle_setup.buffer, w));
	stream.scissor_setup.bind(device->map_host_buffer(*instance.cpu.scissor_setup.buffer, w));
	stream.attribute_setup.bind(device->map_host_buffer(*instance.cpu.attribute_setup.buffer, w));
	stream.derived_setup.bind(device->map_host_buffer(*instance.cpu.derived_setup.buffer, w));
	stream.state_indices.bind(device->map_host_buffer(*instance.cpu.state_indices.buffer, w));
	stream.span_info_offsets.bind(device->map_host_buffer(*instance.cpu.span_info_offsets.buffer, w));
	stream.span_info_jobs.bind(device->map_host_buffer(*instance.cpu.span_info_jobs.buffer, w));
}

uint32_t Renderer::get_byte_size_for_bound_color_framebuffer() const
{
	unsigned pixel_count = fb.width * fb.deduced_height;
	unsigned byte_count;
	switch (fb.fmt)
	{
	case FBFormat::RGBA8888:
		byte_count = pixel_count * 4;
		break;

	case FBFormat::RGBA5551:
	case FBFormat::IA88:
		byte_count = pixel_count * 2;
		break;

	default:
		byte_count = pixel_count;
		break;
	}

	return byte_count;
}

uint32_t Renderer::get_byte_size_for_bound_depth_framebuffer() const
{
	return fb.width * fb.deduced_height * 2;
}

void Renderer::mark_pages_for_gpu_read(uint32_t base_addr, uint32_t byte_count)
{
	if (byte_count == 0)
		return;

	uint32_t start_page = base_addr / ImplementationConstants::IncoherentPageSize;
	uint32_t end_page = (base_addr + byte_count - 1) / ImplementationConstants::IncoherentPageSize + 1;
	start_page &= incoherent.num_pages - 1;
	end_page &= incoherent.num_pages - 1;

	uint32_t page = start_page;
	while (page != end_page)
	{
		bool pending_writes = (incoherent.page_to_pending_readback[page / 32] & (1u << (page & 31))) != 0 ||
		                      incoherent.pending_writes_for_page[page].load(std::memory_order_relaxed) != 0;

		// We'll do an acquire memory barrier later before we start memcpy-ing from host memory.
		if (pending_writes)
			incoherent.page_to_masked_copy[page / 32] |= 1u << (page & 31);
		else
			incoherent.page_to_direct_copy[page / 32] |= 1u << (page & 31);

		page = (page + 1) & (incoherent.num_pages - 1);
	}
}

void Renderer::lock_pages_for_gpu_write(uint32_t base_addr, uint32_t byte_count)
{
	if (byte_count == 0)
		return;

	uint32_t start_page = base_addr / ImplementationConstants::IncoherentPageSize;
	uint32_t end_page = (base_addr + byte_count - 1) / ImplementationConstants::IncoherentPageSize + 1;

	for (uint32_t page = start_page; page < end_page; page++)
	{
		uint32_t wrapped_page = page & (incoherent.num_pages - 1);
		incoherent.page_to_pending_readback[wrapped_page / 32] |= 1u << (wrapped_page & 31);
	}
}

void Renderer::resolve_coherency_gpu_to_host(CoherencyOperation &op, Vulkan::CommandBuffer &cmd)
{
	cmd.begin_region("resolve-coherency-gpu-to-host");
	if (!incoherent.staging_readback)
	{
		// iGPU path.
		op.src = rdram;
		op.dst = incoherent.host_rdram;
		op.timeline_value = 0;

		for (auto &readback : incoherent.page_to_pending_readback)
		{
			uint32_t base_index = 32 * uint32_t(&readback - incoherent.page_to_pending_readback.data());

			Util::for_each_bit_range(readback, [&](unsigned index, unsigned count) {
				index += base_index;

				for (unsigned i = 0; i < count; i++)
					incoherent.pending_writes_for_page[index + i].fetch_add(1, std::memory_order_relaxed);

				CoherencyCopy coherent_copy = {};
				coherent_copy.counter_base = &incoherent.pending_writes_for_page[index];
				coherent_copy.counters = count;
				coherent_copy.src_offset = index * ImplementationConstants::IncoherentPageSize;
				coherent_copy.mask_offset = coherent_copy.src_offset + rdram_size;
				coherent_copy.dst_offset = index * ImplementationConstants::IncoherentPageSize;
				coherent_copy.size = ImplementationConstants::IncoherentPageSize * count;
				op.copies.push_back(coherent_copy);
			});

			readback = 0;
		}
	}
	else
	{
		// Discrete GPU path.
		Util::SmallVector<VkBufferCopy, 1024> copies;
		op.src = incoherent.staging_readback.get();
		op.dst = incoherent.host_rdram;
		op.timeline_value = 0;

		for (auto &readback : incoherent.page_to_pending_readback)
		{
			uint32_t base_index = 32 * uint32_t(&readback - incoherent.page_to_pending_readback.data());

			Util::for_each_bit_range(readback, [&](unsigned index, unsigned count) {
				index += base_index;

				for (unsigned i = 0; i < count; i++)
					incoherent.pending_writes_for_page[index + i].fetch_add(1, std::memory_order_relaxed);

				VkBufferCopy copy = {};
				copy.srcOffset = index * ImplementationConstants::IncoherentPageSize;

				unsigned dst_page_index = incoherent.staging_readback_index;
				copy.dstOffset = dst_page_index * ImplementationConstants::IncoherentPageSize;

				incoherent.staging_readback_index += count;
				incoherent.staging_readback_index &= (incoherent.staging_readback_pages - 1);
				// Unclean wraparound check.
				if (incoherent.staging_readback_index != 0 && incoherent.staging_readback_index < dst_page_index)
				{
					copy.dstOffset = 0;
					incoherent.staging_readback_index = count;
				}

				copy.size = ImplementationConstants::IncoherentPageSize * count;
				copies.push_back(copy);

				CoherencyCopy coherent_copy = {};
				coherent_copy.counter_base = &incoherent.pending_writes_for_page[index];
				coherent_copy.counters = count;
				coherent_copy.src_offset = copy.dstOffset;
				coherent_copy.dst_offset = index * ImplementationConstants::IncoherentPageSize;
				coherent_copy.size = ImplementationConstants::IncoherentPageSize * count;

				VkBufferCopy mask_copy = {};
				mask_copy.srcOffset = index * ImplementationConstants::IncoherentPageSize + rdram_size;

				dst_page_index = incoherent.staging_readback_index;
				mask_copy.dstOffset = dst_page_index * ImplementationConstants::IncoherentPageSize;

				incoherent.staging_readback_index += count;
				incoherent.staging_readback_index &= (incoherent.staging_readback_pages - 1);
				// Unclean wraparound check.
				if (incoherent.staging_readback_index != 0 && incoherent.staging_readback_index < dst_page_index)
				{
					mask_copy.dstOffset = 0;
					incoherent.staging_readback_index = count;
				}

				mask_copy.size = ImplementationConstants::IncoherentPageSize * count;
				copies.push_back(mask_copy);
				coherent_copy.mask_offset = mask_copy.dstOffset;

				op.copies.push_back(coherent_copy);
			});

			readback = 0;
		}

		if (!copies.empty())
		{
//#define COHERENCY_READBACK_TIMESTAMPS
#ifdef COHERENCY_READBACK_TIMESTAMPS
			Vulkan::QueryPoolHandle start_ts, end_ts;
			start_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_2_COPY_BIT);
#endif
			cmd.copy_buffer(*incoherent.staging_readback, *rdram, copies.data(), copies.size());
#ifdef COHERENCY_READBACK_TIMESTAMPS
			end_ts = cmd.write_timestamp(VK_PIPELINE_STAGE_2_COPY_BIT);
			device->register_time_interval(std::move(start_ts), std::move(end_ts), "coherency-readback");
#endif
			cmd.barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
			            VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			            VK_ACCESS_HOST_READ_BIT);
		}
	}
	cmd.end_region();
}

void Renderer::forward_host_write(uint32_t addr, uint32_t len)
{
	if (is_host_coherent || !len || !rdram || !incoherent.host_rdram)
		return;
	addr &= uint32_t(rdram_size - 1);
	if (addr + len > rdram_size)
		len = uint32_t(rdram_size) - addr;
	ensure_command_buffer();
	auto &cmd = *stream.cmd;
	// After every earlier pass's writes to RDRAM and its write mask (compute and copies)...
	cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
	            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
	// ...the bytes (byte-exact: buffer copies need no alignment) and a cleared write mask for exactly them.
	auto *data = static_cast<uint8_t *>(cmd.update_buffer(*rdram, rdram_offset + addr, len));
	if (data)
		memcpy(data, incoherent.host_rdram + addr, len);
	auto *mask = static_cast<uint8_t *>(cmd.update_buffer(*rdram, rdram_offset + rdram_size + addr, len));
	if (mask)
		memset(mask, 0, len);
	// Before any later pass, copy-back or host read.
	cmd.barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_HOST_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
	            VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT);
}

void Renderer::resolve_coherency_external(unsigned offset, unsigned length)
{
	mark_pages_for_gpu_read(offset, length);
	ensure_command_buffer();
	resolve_coherency_host_to_gpu(*stream.cmd);
	device->submit(stream.cmd);
	stream.cmd.reset();
}

unsigned Renderer::get_scaling_factor() const
{
	return caps.upscaling;
}

Upscale Renderer::get_upscale() const
{
	return caps.scale;
}

const uint8_t *Renderer::debug_write_mask()
{
	if (is_host_coherent || !rdram || !rdram->get_allocation().is_host_allocation())
		return nullptr;
	return static_cast<const uint8_t *>(device->map_host_buffer(*rdram, Vulkan::MEMORY_ACCESS_READ_BIT,
	                                                            rdram_offset + rdram_size, rdram_size));
}

const Vulkan::Buffer *Renderer::get_upscaled_rdram_buffer() const
{
	return upscaling_multisampled_rdram.get();
}

const Vulkan::Buffer *Renderer::get_upscaled_hidden_rdram_buffer() const
{
	return upscaling_multisampled_hidden_rdram.get();
}

// Direct upload of count pages from index, writing only what differs: a page
// that already matches the GPU copy is not written, and its write mask is
// cleared only if it has a bit set. RDRAM ends up exactly as a full upload
// would leave it, whatever wrote the guest's pages. None of these pages has
// a GPU write pending.
void Renderer::upload_pages_compared(unsigned index, unsigned count)
{
	static const uint8_t zero_page[ImplementationConstants::IncoherentPageSize] = {};
	const size_t page_size = ImplementationConstants::IncoherentPageSize;
	const size_t offset = page_size * index;
	const size_t size = page_size * count;
	const Vulkan::MemoryAccessFlags access = Vulkan::MEMORY_ACCESS_READ_BIT | Vulkan::MEMORY_ACCESS_WRITE_BIT;
	const uint8_t *host = incoherent.host_rdram + offset;
#ifdef PARALLEL_RDP_VERIFY_UPLOADS
	// Snapshot the guest's pages, which the CPU may be writing meanwhile:
	// this is what a full upload of them would leave.
	static uint8_t seen[32 * ImplementationConstants::IncoherentPageSize];
	memcpy(seen, host, size);
	host = seen;
#endif
	uint8_t *data = static_cast<uint8_t *>(device->map_host_buffer(*rdram, access, offset, size));
	uint8_t *mask = static_cast<uint8_t *>(device->map_host_buffer(*rdram, access, offset + rdram_size, size));
	size_t i;

	for (i = 0; i < size; i += page_size)
	{
		if (memcmp(data + i, host + i, page_size))
		{
			memcpy(data + i, host + i, page_size);
			memset(mask + i, 0, page_size);
		}
		else if (memcmp(mask + i, zero_page, page_size))
			memset(mask + i, 0, page_size);
	}

#ifdef PARALLEL_RDP_VERIFY_UPLOADS
	for (i = 0; i < size; i += page_size)
		if (memcmp(data + i, host + i, page_size) || memcmp(mask + i, zero_page, page_size))
		{
			LOGE("RDRAM page %u is not as a full upload leaves it.\n", unsigned(index + i / page_size));
			abort();
		}
#endif

	device->unmap_host_buffer(*rdram, access, offset + rdram_size, size);
	device->unmap_host_buffer(*rdram, access, offset, size);
}

void Renderer::resolve_coherency_host_to_gpu(Vulkan::CommandBuffer &cmd)
{
	// Now, ensure that the GPU sees a coherent view of the CPU memory writes up until now.
	// Writes made by the GPU which are not known to be resolved on the timeline waiter thread will always
	// "win" over writes made by CPU, since CPU is not allowed to meaningfully overwrite data which the GPU
	// is going to touch.

	cmd.begin_region("resolve-coherency-host-to-gpu");

	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (caps.timestamp)
		start_ts = device->write_calibrated_timestamp();

	std::atomic_thread_fence(std::memory_order_acquire);

	Util::SmallVector<VkBufferCopy, 1024> buffer_copies;
	Util::SmallVector<uint32_t, 1024> masked_page_copies;
	Util::SmallVector<uint32_t, 1024> to_clear_write_mask;

	// Joey64 run-ahead (2026-11-10): once a run-ahead state has been taken, direct uploads are recorded as copies in the
	// command stream instead of a CPU memcpy into the mapped RDRAM. The memcpy lands at once, under GPU work still
	// in flight: after a put back, the next frame's uploads of the put-back (older) RDRAM went under the shown extra
	// frame's VI fetch, which rewrote the upscaled picture from them (Paper Mario at 4x on the Thor showed a frame of
	// the other scene about 300 times a minute). In stream order the copies come after that fetch.
	// Smart sync and async mode hit the same: the CPU no longer waits for the GPU at a SyncFull, so these memcpys
	// landed under the frame still being drawn into those pages. Star Wars Racer at 4x (Odin 3 Portal, a Thor
	// state) showed ~20 half-drawn frames in 30 s (walls and floor, no pod, track or HUD), Turnip and the stock driver
	// alike; in stream order: none, at the same speed (6.1 ms a frame). Full sync waits for the GPU first, so it never
	// needed this.
	// N64_RDP_ORDERED_UPLOAD=0: never (the old default: only after the first run-ahead state), 1 or unset: always.
	static const int ordered_env = getenv("N64_RDP_ORDERED_UPLOAD") ? atoi(getenv("N64_RDP_ORDERED_UPLOAD")) : -1;
	const bool ordered = ordered_env != 0 || ra_any_valid;
	Util::SmallVector<std::pair<unsigned, unsigned>, 64> ordered_copies; // first page, page count

	// If we're able to map RDRAM directly, we can just memcpy straight into RDRAM if we have an unmasked copy.
	// Important for iGPU.
	if (rdram->get_allocation().is_host_allocation())
	{
		for (auto &direct : incoherent.page_to_direct_copy)
		{
			uint32_t base_index = 32 * (&direct - incoherent.page_to_direct_copy.data());
			Util::for_each_bit_range(direct, [&](unsigned index, unsigned count) {
				index += base_index;
				if (ordered)
				{
					ordered_copies.push_back({ index, count });
					for (unsigned k = 0; k < count; k++)
						to_clear_write_mask.push_back(index + k);
					return;
				}
				if (incoherent.compare_before_upload)
				{
					upload_pages_compared(index, count);
					return;
				}
				auto *mapped_rdram = device->map_host_buffer(*rdram, Vulkan::MEMORY_ACCESS_WRITE_BIT,
				                                             ImplementationConstants::IncoherentPageSize * index,
				                                             ImplementationConstants::IncoherentPageSize * count);
				memcpy(mapped_rdram,
				       incoherent.host_rdram + ImplementationConstants::IncoherentPageSize * index,
				       ImplementationConstants::IncoherentPageSize * count);

				device->unmap_host_buffer(*rdram, Vulkan::MEMORY_ACCESS_WRITE_BIT,
				                          ImplementationConstants::IncoherentPageSize * index,
				                          ImplementationConstants::IncoherentPageSize * count);

				mapped_rdram = device->map_host_buffer(*rdram, Vulkan::MEMORY_ACCESS_WRITE_BIT,
				                                       ImplementationConstants::IncoherentPageSize * index + rdram_size,
				                                       ImplementationConstants::IncoherentPageSize * count);

				memset(mapped_rdram, 0, ImplementationConstants::IncoherentPageSize * count);

				device->unmap_host_buffer(*rdram, Vulkan::MEMORY_ACCESS_WRITE_BIT,
				                          ImplementationConstants::IncoherentPageSize * index + rdram_size,
				                          ImplementationConstants::IncoherentPageSize * count);
			});
			direct = 0;
		}

		auto *mapped_staging = static_cast<uint8_t *>(device->map_host_buffer(*incoherent.staging_rdram,
		                                                                      Vulkan::MEMORY_ACCESS_WRITE_BIT));

		for (auto &indirect : incoherent.page_to_masked_copy)
		{
			uint32_t base_index = 32 * (&indirect - incoherent.page_to_masked_copy.data());
			Util::for_each_bit(indirect, [&](unsigned index) {
				index += base_index;
				masked_page_copies.push_back(index);
				memcpy(mapped_staging + ImplementationConstants::IncoherentPageSize * index,
				       incoherent.host_rdram + ImplementationConstants::IncoherentPageSize * index,
				       ImplementationConstants::IncoherentPageSize);
			});
			indirect = 0;
		}

		device->unmap_host_buffer(*incoherent.staging_rdram, Vulkan::MEMORY_ACCESS_WRITE_BIT);
	}
	else
	{
		auto *mapped_rdram = static_cast<uint8_t *>(device->map_host_buffer(*incoherent.staging_rdram, Vulkan::MEMORY_ACCESS_WRITE_BIT));

		size_t num_packed_pages = incoherent.page_to_masked_copy.size();
		for (size_t i = 0; i < num_packed_pages; i++)
		{
			uint32_t base_index = 32 * i;
			uint32_t tmp = incoherent.page_to_masked_copy[i] | incoherent.page_to_direct_copy[i];
			Util::for_each_bit(tmp, [&](unsigned index) {
				unsigned bit = index;
				index += base_index;

				if ((1u << bit) & incoherent.page_to_masked_copy[i])
					masked_page_copies.push_back(index);
				else
				{
					VkBufferCopy copy = {};
					copy.size = ImplementationConstants::IncoherentPageSize;
					copy.dstOffset = copy.srcOffset = index * ImplementationConstants::IncoherentPageSize;
					buffer_copies.push_back(copy);
					to_clear_write_mask.push_back(index);
				}

				memcpy(mapped_rdram + ImplementationConstants::IncoherentPageSize * index,
				       incoherent.host_rdram + ImplementationConstants::IncoherentPageSize * index,
				       ImplementationConstants::IncoherentPageSize);
			});

			incoherent.page_to_masked_copy[i] = 0;
			incoherent.page_to_direct_copy[i] = 0;
		}

		device->unmap_host_buffer(*incoherent.staging_rdram, Vulkan::MEMORY_ACCESS_WRITE_BIT);
	}

	if (!masked_page_copies.empty())
	{
#ifdef PARALLEL_RDP_SHADER_DIR
		cmd.set_program("rdp://masked_rdram_resolve.comp");
#else
		cmd.set_program(shader_bank->masked_rdram_resolve);
#endif
		cmd.set_specialization_constant_mask(3);
		cmd.set_specialization_constant(0, ImplementationConstants::IncoherentPageSize / 4);
		cmd.set_specialization_constant(1, ImplementationConstants::IncoherentPageSize / 4);

		cmd.set_storage_buffer(0, 0, *rdram, rdram_offset, rdram_size);
		cmd.set_storage_buffer(0, 1, *incoherent.staging_rdram);
		cmd.set_storage_buffer(0, 2, *rdram, rdram_offset + rdram_size, rdram_size);

//#define COHERENCY_MASK_TIMESTAMPS
#ifdef COHERENCY_MASK_TIMESTAMPS
		Vulkan::QueryPoolHandle start_ts, end_ts;
		start_ts = cmd->write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
#endif

		for (size_t i = 0; i < masked_page_copies.size(); i += 4096)
		{
			size_t to_copy = std::min(masked_page_copies.size() - i, size_t(4096));
			memcpy(cmd.allocate_typed_constant_data<uint32_t>(1, 0, to_copy),
				   masked_page_copies.data() + i,
				   to_copy * sizeof(uint32_t));
			cmd.dispatch(to_copy, 1, 1);
		}

#ifdef COHERENCY_MASK_TIMESTAMPS
		end_ts = cmd->write_timestamp(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		device->register_time_interval(std::move(start_ts), std::move(end_ts), "coherent-mask-copy");
#endif
	}

	// Could use FillBuffer here, but would need to use TRANSFER stage, and introduce more barriers than needed.
	if (!to_clear_write_mask.empty())
	{
		// The masked resolve reads the same mask binding the clear writes. Order the
		// two compute dispatch groups (WAR) only when both are present.
		if (!masked_page_copies.empty())
			cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0);

#ifdef PARALLEL_RDP_SHADER_DIR
		cmd.set_program("rdp://clear_write_mask.comp");
#else
		cmd.set_program(shader_bank->clear_write_mask);
#endif
		cmd.set_specialization_constant_mask(3);
		cmd.set_specialization_constant(0, ImplementationConstants::IncoherentPageSize / 4);
		cmd.set_specialization_constant(1, ImplementationConstants::IncoherentPageSize / 4);
		cmd.set_storage_buffer(0, 0, *rdram, rdram_offset + rdram_size, rdram_size);
		for (size_t i = 0; i < to_clear_write_mask.size(); i += 4096)
		{
			size_t to_copy = std::min(to_clear_write_mask.size() - i, size_t(4096));
			memcpy(cmd.allocate_typed_constant_data<uint32_t>(1, 0, to_copy),
				   to_clear_write_mask.data() + i,
				   to_copy * sizeof(uint32_t));
			cmd.dispatch(to_copy, 1, 1);
		}
	}

	if (!to_clear_write_mask.empty() || !masked_page_copies.empty())
	{
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
	}

	if (!ordered_copies.empty())
	{
		// After whatever read or wrote these pages before in the stream.
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, 0,
		            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
		for (auto &c : ordered_copies)
		{
			const size_t offset = size_t(c.first) * ImplementationConstants::IncoherentPageSize;
			const size_t size = size_t(c.second) * ImplementationConstants::IncoherentPageSize;
			if (void *dst = cmd.update_buffer(*rdram, offset, size))
				memcpy(dst, incoherent.host_rdram + offset, size);
			else
			{
				// audit 3 part 6b L5 (2026-11-11): no scratch memory for the copy. The pages go straight in as
				// without run-ahead (maybe under GPU work still in flight) rather than being left stale: their write
				// mask is cleared anyway, so they'd never be uploaded again until the game wrote them.
				static bool logged;
				if (!logged)
				{
					logged = true;
					LOGE("Run-ahead: no scratch memory for an ordered RDRAM upload, pages written directly.\n");
				}
				auto *mapped = device->map_host_buffer(*rdram, Vulkan::MEMORY_ACCESS_WRITE_BIT, offset, size);
				memcpy(mapped, incoherent.host_rdram + offset, size);
				device->unmap_host_buffer(*rdram, Vulkan::MEMORY_ACCESS_WRITE_BIT, offset, size);
			}
		}
		cmd.barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
	}

	// If we cannot map the device memory, copy. We're latency sensitive, so don't use DMA queue.
	if (!buffer_copies.empty())
	{
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
		            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

//#define COHERENCY_COPY_TIMESTAMPS
#ifdef COHERENCY_COPY_TIMESTAMPS
		Vulkan::QueryPoolHandle start_ts, end_ts;
		start_ts = cmd->write_timestamp(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
#endif
		cmd.copy_buffer(*rdram, *incoherent.staging_rdram, buffer_copies.data(), buffer_copies.size());
#ifdef COHERENCY_COPY_TIMESTAMPS
		end_ts = cmd->write_timestamp(VK_PIPELINE_STAGE_2_COPY_BIT);
		device->register_time_interval(std::move(start_ts), std::move(end_ts), "coherent-copy");
#endif

		cmd.barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
	}

	if (caps.timestamp)
	{
		end_ts = device->write_calibrated_timestamp();
		device->register_time_interval("RDP CPU", std::move(start_ts), std::move(end_ts), "coherency-host-to-gpu");
	}

	cmd.end_region();
}

void Renderer::flush_queues(bool sync_full)
{
	struct JoeyTagReset { JoeyPass &p; ~JoeyTagReset() { p.flush_tag = 0; } } joey_tag_reset{joey_pass};
	// Every draw handed over so far is in the stream now and is recorded below (or was already).
	flushed_draws = processor.draws_processed();
	if (stream.tmem_upload_infos.empty() && stream.span_info_jobs.empty())
	{
		base_primitive_index += stream.triangle_setup.size();
		reset_context();
		return;
	}
	if (fb.width && fb.deduced_height && !stream.span_info_jobs.empty())
		draw_window().end(joey_flush_tag, sync_full, unsigned(stream.triangle_setup.size()), stream.max_shaded_tiles);
	joey_flush_why[0].fetch_add(1, std::memory_order_relaxed);
	if (joey_flush_stats_on())
		joey_flush_stats_pass(joey_pass, unsigned(stream.triangle_setup.size()));

	if (!is_host_coherent)
	{
		mark_pages_for_gpu_read(fb.addr, get_byte_size_for_bound_color_framebuffer());
		mark_pages_for_gpu_read(fb.depth_addr, get_byte_size_for_bound_depth_framebuffer());

		// We're going to write to these pages, so lock them down.
		lock_pages_for_gpu_write(fb.addr, get_byte_size_for_bound_color_framebuffer());
		// Only the depth rows this pass wrote come back (none when nothing wrote depth): gopher64 6ee5c1132.
		// PARALLEL_RDP_DEPTH_ROWS=0 (dev): the whole image, as before.
		static const bool depth_rows = !(getenv("PARALLEL_RDP_DEPTH_ROWS") && getenv("PARALLEL_RDP_DEPTH_ROWS")[0] == '0');
		lock_pages_for_gpu_write(fb.depth_addr, depth_rows ? fb.width * fb.depth_write_height * 2 :
		                                                     get_byte_size_for_bound_depth_framebuffer());
	}

	// bind_stream_instance already waited for this instance's last use.
	auto &instance = buffer_instances[buffer_instance];
	sync_indices_needs_flush |= 1ull << buffer_instance;

	ensure_command_buffer();

	if (!is_host_coherent)
		resolve_coherency_host_to_gpu(*stream.cmd);
	if (caps.upscaling == 1 && depth_started.load(std::memory_order_acquire))
		depth_map_index = match_depth_map();
	instance.upload(*device, stream, *stream.cmd);

	// If we have super-sampled readback, then this is meaningless.
	bool has_single_sampled_render_pass = !ssrb_live();

	if (has_single_sampled_render_pass)
	{
		stream.cmd->begin_region("render-pass-1x");
		submit_render_pass(*stream.cmd);
		stream.cmd->end_region();
		pending_render_passes++;
	}

	if (render_pass_is_upscaled())
	{
		if (has_single_sampled_render_pass)
		{
			// Joey64 (2026-11-10): N64_RDP_SPLIT_UPSCALED=1 always submits the 1x pass on its own here, so the fence
			// the CPU waits on (smart sync's faults, SyncFull in synchronous mode, run-ahead's take and put back)
			// signals once RDRAM is written, not after the upscaled pass, which only feeds the picture. New Tetris
			// reads back every frame; with run-ahead at 2x it ran 23-27 fps with the GPU at 550 MHz (Thor).
			static const bool split = getenv("N64_RDP_SPLIT_UPSCALED") && getenv("N64_RDP_SPLIT_UPSCALED")[0] == '1';
			if (split)
				submit_to_queue();
			else
				maintain_queues();
			ensure_command_buffer();

			// We're going to keep reading the same data structures, so make sure
			// we signal fence after upscaled render pass is submitted.
			sync_indices_needs_flush |= 1ull << buffer_instance;
		}

		submit_render_pass_upscaled(*stream.cmd);
		pending_render_passes_upscaled++;
		pending_primitives_upscaled += uint32_t(stream.triangle_setup.size());
	}

	submit_render_pass_end(*stream.cmd);

	begin_new_context();
	maintain_queues();
}

// Joey64 (2026-11-23): a fill rectangle over whole rows of a 16-bit image in one colour (a depth clear, or a colour
// clear before a pass draws), with nothing waiting to be drawn, is written at once with buffer fills: native RDRAM,
// its write mask, hidden RDRAM and the upscaled copies, as drawing it would leave them. Drawn, a clear runs the whole
// binning + depth-blend + SSAA resolve for one rectangle (a pass of its own for a depth clear): ~1.85 ms of GPU a
// frame in GoldenEye on the RP5 at 2x, 3.5 ms on the RG 55G1 at 1x. N64_RDP_FILL_FAST=0 (dev): drawn, as before.
// N64_RDP_FILL_DEBUG=1 (dev): logs the fills that are drawn instead, with what decided it.
// Part rows (2026-12-06, queue: Beetle Adventure Racing's menus clear a scissored part of each row, 22-297 of 320, so the
// whole-row path never took them): the same, through a small compute shader (joey/fill_rect.comp) per buffer, x as the
// RDP's fill mode takes it (span_setup.comp: from max(xh, scissor xlo) >> 2 through min(xl, scissor xhi) >> 2, both
// included). N64_RDP_FILL_PART=0 (dev): part rows drawn, as before.
bool Renderer::fill_rectangle_fast(uint32_t xh, uint32_t yh, uint32_t xl, uint32_t yl)
{
	static const bool off = getenv("N64_RDP_FILL_FAST") && getenv("N64_RDP_FILL_FAST")[0] == '0';
	static const bool dbg = getenv("N64_RDP_FILL_DEBUG") && getenv("N64_RDP_FILL_DEBUG")[0] == '1';
	static const bool part_off = getenv("N64_RDP_FILL_PART") && getenv("N64_RDP_FILL_PART")[0] == '0';
	static unsigned dbg_logged;
	if (off)
		return false;

	const auto &s = stream.scissor_state;
	const uint32_t flags = stream.static_raster_state.flags;
	const uint32_t color = constants.fill_color;
	const char *why = nullptr;
	int y0 = 0, y1 = -1;
	// The pixels of each row; whole rows unless part is set.
	uint32_t x0 = 0, x1 = fb.width ? fb.width - 1 : 0;
	bool part = false;

	if ((flags & RASTERIZATION_FILL_BIT) == 0)
		why = "not fill mode";
	else if ((flags & RASTERIZATION_INTERLACE_FIELD_BIT) != 0)
		why = "interlaced scissor";
	// 16-bit pixels, rows a multiple of 4 pixels, 8-byte aligned: every buffer range below is whole 32-bit words.
	else if (fb.fmt != FBFormat::RGBA5551 || fb.width == 0 || (fb.width & 3) != 0 || (fb.addr & 7) != 0)
		why = "image format, width or alignment";
	// Both pixels of the fill word alike, so every pixel and its hidden bits are the same.
	else if ((color >> 16) != (color & 0xffff))
		why = "two colours";
	// Whole rows: from x 0 through the last pixel (fill mode is inclusive on the right; the scissor's right edge is
	// exclusive), on whole scanlines.
	else if (xh != 0 || s.xlo != 0 || s.xhi != fb.width * 4 || (xl >> 2) + 1 < fb.width)
	{
		// Part rows: lines the span setup would drop (xh past xl, all over or under the scissor) stay drawn.
		x0 = std::max(xh, s.xlo) >> 2;
		x1 = std::min(std::min(xl, s.xhi) >> 2, fb.width - 1);
		if ((!use_planes && caps.upscaling > 1 && ((x0 | (x1+1)) & 1u)) || part_off || !fill_rect_ready())
			why = "not whole rows";
		else if (xh > xl || std::max(xh, s.xlo) >= s.xhi || xl < s.xlo || x0 > x1)
			why = "part rows the RDP would skip";
		else
			part = true;
	}
	if (why)
		;
	else if ((yh & 3) != 0 || (s.ylo & 3) != 0 || (s.yhi & 3) != 0)
		why = "part scanlines";
	// Drawn in order after what is waiting, so only when nothing is.
	else if (stream.triangle_setup.size() != 0 || stream.span_info_jobs.size() != 0 || !stream.tmem_upload_infos.empty())
		why = "after other draws in the pass";
	else
	{
		// The rows allocate_span_jobs would give the rectangle (setup.yl is yl).
		y0 = int(std::max(yh, s.ylo)) >> 2;
		y1 = std::min(int(yl) - 1, int(s.yhi) - 1) >> 2;
		if (y1 < y0)
			why = "no rows";
		else if (fb.addr + uint64_t(y1 + 1) * fb.width * 2 > rdram_size)
			why = "past the end of RDRAM";
		else if (part && caps.upscaling > 1)
		{
			// Paged upscaled RDRAM: the rectangle's pages get slots before submit_fill_rect writes them run by run.
			const uint32_t first_byte = fb.addr + (uint32_t(y0) * fb.width + x0) * 2;
			const uint32_t bytes = (uint32_t(y1 - y0) * fb.width + (x1 - x0 + 1)) * 2;
			joey_upscale_map(first_byte, bytes);
		}
	}

	if (why)
	{
		if (dbg && (flags & RASTERIZATION_FILL_BIT) != 0 && dbg_logged++ < 30)
			LOGI("fill debug: drawn (%s): rect %u,%u-%u,%u scissor %u,%u-%u,%u fmt %d width %u addr 0x%x colour 0x%08x, "
			     "%u waiting\n", why, xh, yh, xl, yl, s.xlo, s.ylo, s.xhi, s.yhi, int(fb.fmt), fb.width, fb.addr, color,
			     unsigned(stream.triangle_setup.size()));
		return false;
	}

	ensure_command_buffer();
	if (!is_host_coherent)
	{
		// As flush_queues does for a pass: the CPU's writes to these pages go up first (a page is copied back whole
		// when nothing in it is masked), and the pages wait for the GPU's write to come back.
		const uint32_t addr = fb.addr + (uint32_t(y0) * fb.width + x0) * 2;
		const uint32_t bytes = (uint32_t(y1 - y0) * fb.width + (x1 - x0 + 1)) * 2;
		mark_pages_for_gpu_read(addr, bytes);
		lock_pages_for_gpu_write(addr, bytes);
		resolve_coherency_host_to_gpu(*stream.cmd);
	}
	if (part)
	{
		submit_fill_rect(*stream.cmd, x0, x1, uint32_t(y0), uint32_t(y1), color);
		if (fill_rect_count++ == 0)
			LOGI("fill fast path: part-row fills written directly (first %u-%u of %u, %d rows at 0x%x).\n", x0, x1,
			     fb.width, y1 - y0 + 1, fb.addr);
	}
	else
		submit_fill_fast(*stream.cmd, uint32_t(y0), uint32_t(y1), color);
	// Counted as a pass the CPU sees, as flush_queues counts one: submit_to_queue copies written pages back to the
	// host and gives SyncFull a fence to wait on only when such a pass is pending. Without it a frame whose only GPU
	// work was this fill (frame skip drops the frame's draws, not its depth clear) never came back: Perfect Dark read
	// last frame's depth, took its lights as hidden and drew no glare (RG 55G1, RP5; Mali's RDRAM is host-coherent).
	if (ssrb_live())
		pending_render_passes_upscaled++;
	else
		pending_render_passes++;
	// The rectangle keeps its primitive number, so the noise seeds of what follows are as before.
	base_primitive_index++;
	if (fill_fast_count++ == 0)
		LOGI("fill fast path: whole-row fills written directly (first %ux%d at 0x%x).\n", fb.width, y1 - y0 + 1, fb.addr);
	return true;
}

void Renderer::submit_fill_fast(Vulkan::CommandBuffer &cmd, uint32_t y0, uint32_t y1, uint32_t word)
{
	const VkDeviceSize pix0 = fb.addr / 2 + VkDeviceSize(y0) * fb.width;
	const VkDeviceSize pixels = VkDeviceSize(y1 - y0 + 1) * fb.width;
	// Hidden RDRAM: one entry a pixel (8, 16 or 32 bits), the fill colour's low bit times 3 (fill_color in the shader).
	const uint32_t hidden = (word & 1u) * 3u;
	const VkDeviceSize entry = caps.no_storage_16bit ? 4 : caps.no_storage_8bit ? 2 : 1;
	const uint32_t hidden_word = entry == 4 ? hidden : entry == 2 ? hidden * 0x00010001u : hidden * 0x01010101u;

	if (caps.upscaling > 1)
	{
		joey_upscale_map(uint32_t(pix0 * 2), uint32_t(pixels * 2));
		joey_upscale_flush(cmd);
	}
	cmd.barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
	            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

	cmd.fill_buffer(*rdram, word, rdram_offset + pix0 * 2, pixels * 2);
	// Without host-coherent RDRAM the write mask marks what the GPU wrote, so the readback copies it to the host.
	if (!is_host_coherent)
		cmd.fill_buffer(*rdram, ~0u, rdram_offset + rdram_size + pix0 * 2, pixels * 2);
	cmd.fill_buffer(*hidden_rdram, hidden_word, pix0 * entry, pixels * entry);

	if (caps.upscaling > 1)
	{
		// The reference matches RDRAM, so the next pass's upscaled-domain update copies nothing up here.
		cmd.fill_buffer(*upscaling_reference_rdram, word, pix0 * 2, pixels * 2);
		// Paged: each run of consecutive slots is one fill a plane (joey_upscale_flush ran before the first barrier).
		const unsigned samples = caps.scale.samples();
		uint32_t byte = uint32_t(pix0 * 2);
		const uint32_t end = uint32_t((pix0 + pixels) * 2);
		while (byte < end)
		{
			uint32_t slot = 0;
			const uint32_t n = joey_up_run(byte, end - byte, slot);
			const uint32_t run_end = std::min(end, (byte / JoeyUpPage + n) * JoeyUpPage);
			const uint32_t in_page = byte & (JoeyUpPage - 1);
			// Slot 0 is the scratch page every unmapped page reads; a page left there (the pool full) is not written.
			if (slot != 0)
			{
				if (use_planes)
				{
					for (unsigned i = 0; i < samples; i++)
					{
					    cmd.fill_buffer(*upscaling_multisampled_rdram, word, joey_up_color_offset(i, slot) + in_page, run_end - byte);
					    cmd.fill_buffer(*upscaling_multisampled_hidden_rdram, hidden_word,
					                    joey_up_hidden_offset(i, slot) + VkDeviceSize(in_page / 2) * entry,
					                    VkDeviceSize((run_end - byte) / 2) * entry);
					}
				}
				else
				{
					// slot zero is reserved on the paged path. Flat CPU slots start at one.
					VkDeviceSize first = (VkDeviceSize(joey_up_flat ? slot-1 : slot) * JoeyUpPage + in_page) * samples;
					VkDeviceSize bytes = VkDeviceSize(run_end-byte) * samples;
					VkDeviceSize header = joey_up_flat ? 0 : JoeyUpHeader;
					cmd.fill_buffer(*upscaling_multisampled_rdram, word, header+first, bytes);
					cmd.fill_buffer(*upscaling_multisampled_hidden_rdram, hidden_word,
					                ((header+first)/2)*entry, (bytes/2)*entry);
				}
			}
			byte = run_end;
		}
	}

	cmd.barrier(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
	            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
	            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);
}

bool Renderer::fill_rect_ready()
{
	if (!fill_rect_program && !fill_rect_failed)
	{
		static const uint32_t code[] = {
#include "../../joey/fill_rect.inc"
		};
		Vulkan::ResourceLayout layout;
		layout.sets[0].storage_buffer_mask = 1;
		layout.sets[0].array_size[0] = 1;
		layout.push_constant_size = 6 * sizeof(uint32_t);
		fill_rect_program = device->request_program(code, sizeof(code), &layout);
		device->tag_program(fill_rect_program, "joey.fill_rect");
		if (!fill_rect_program)
		{
			fill_rect_failed = true;
			LOGE("fill fast path: the part-row program didn't build; part-row fills are drawn.\n");
		}
	}
	return fill_rect_program != nullptr;
}

void Renderer::submit_fill_rect(Vulkan::CommandBuffer &cmd, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1,
                                uint32_t word)
{
	struct Push
	{
		uint32_t first_byte, row_bytes, span_bytes, rows, xor_bytes, value;
	};
	const uint32_t rows = y1 - y0 + 1;
	const uint32_t pix0 = fb.addr / 2 + y0 * fb.width + x0; // the first pixel, counted in 16-bit pixels
	const uint32_t span = x1 - x0 + 1;
	// Hidden RDRAM: one entry a pixel (8, 16 or 32 bits), the fill colour's low bit times 3 (fill_color in the shader).
	const uint32_t hidden = (word & 1u) * 3u;
	const uint32_t entry = caps.no_storage_16bit ? 4 : caps.no_storage_8bit ? 2 : 1;
	const uint32_t hidden_word = entry == 4 ? hidden : entry == 2 ? hidden * 0x00010001u : hidden * 0x01010101u;

	// Paged upscaled RDRAM: fill_rectangle_fast mapped the rectangle's pages.
	if (caps.upscaling > 1)
		joey_upscale_flush(cmd);
	cmd.barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
	            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
	cmd.set_program(fill_rect_program);

	// One plane: bound at [offset, offset + range), the rectangle from base_byte in it.
	// piece: n_rows rows of span_px pixels (default: the whole rectangle).
	auto piece = [&](const Vulkan::Buffer &buf, VkDeviceSize offset, VkDeviceSize range, uint32_t base_byte,
	                 uint32_t size, uint32_t xor_bytes, uint32_t value, uint32_t span_px, uint32_t n_rows) {
		cmd.set_storage_buffer(0, 0, buf, offset, range);
		Push p = { base_byte, fb.width * size, span_px * size, n_rows, xor_bytes, value };
		cmd.push_constants(&p, 0, sizeof(p));
		const uint32_t words = (span_px * size + 3) / 4 + 1;
		cmd.dispatch((words + 63) / 64, n_rows, 1);
	};
	auto plane = [&](const Vulkan::Buffer &buf, VkDeviceSize offset, VkDeviceSize range, uint32_t base_byte,
	                 uint32_t size, uint32_t xor_bytes, uint32_t value) {
		piece(buf, offset, range, base_byte, size, xor_bytes, value, span, rows);
	};

	// Native RDRAM (16-bit pixels swapped in each word), its write mask without host-coherent RDRAM, hidden RDRAM.
	const VkDeviceSize rdram_all = rdram->get_create_info().size;
	plane(*rdram, 0, rdram_all, uint32_t(rdram_offset) + pix0 * 2, 2, 2, word);
	if (!is_host_coherent)
		plane(*rdram, 0, rdram_all, uint32_t(rdram_offset + rdram_size) + pix0 * 2, 2, 2, ~0u);
	plane(*hidden_rdram, 0, hidden_rdram->get_create_info().size, pix0 * entry, entry, 0, hidden_word);

	if (caps.upscaling > 1)
	{
		// The reference matches RDRAM, so the next pass's upscaled-domain update copies nothing up here.
		plane(*upscaling_reference_rdram, 0, upscaling_reference_rdram->get_create_info().size, pix0 * 2, 2, 2, word);
		// Paged: one binding per run of consecutive slots. Rows wholly in a run are one dispatch; a row that crosses
		// from one run into the next (a row is far shorter than a page, so it crosses at most one boundary) is filled
		// as its two pieces. Runs left on the scratch slot (the pool full) are not written.
		const unsigned samples = caps.scale.samples();
		const uint32_t first_byte = pix0 * 2;
		const uint32_t row_bytes = fb.width * 2, span_bytes = span * 2;
		const uint32_t end_byte = first_byte + (rows - 1) * row_bytes + span_bytes;
		uint32_t a = first_byte;
		while (a < end_byte)
		{
			uint32_t slot = 0;
			const uint32_t n = joey_up_run(a, end_byte - a, slot);
			const uint32_t run_base = a & ~(JoeyUpPage - 1);
			const uint32_t b = std::min(end_byte, run_base + n * JoeyUpPage);
			const VkDeviceSize range = VkDeviceSize(n) * JoeyUpPage;
			// One piece of the run: n_rows rows of px pixels from byte start (inside [a, b)).
			auto emit = [&](uint32_t start, uint32_t px, uint32_t n_rows) {
				if (slot == 0 || px == 0 || n_rows == 0)
					return;
				const uint32_t in_run = start - run_base;
				if (use_planes)
				{
					for (unsigned i = 0; i < samples; i++)
					{
					    piece(*upscaling_multisampled_rdram, joey_up_color_offset(i, slot), range, in_run, 2, 2, word,
					          px, n_rows);
					    piece(*upscaling_multisampled_hidden_rdram, joey_up_hidden_offset(i, slot), range / 2 * entry,
					          in_run / 2 * entry, entry, 0, hidden_word, px, n_rows);
					}
				}
				else
				{
					const VkDeviceSize base = VkDeviceSize(joey_up_flat ? slot-1 : slot) * JoeyUpPage * samples;
					const VkDeviceSize first = base + (joey_up_flat ? 0 : JoeyUpHeader);
					// The value repeats in both halves. No halfword swap is needed.
					piece(*upscaling_multisampled_rdram, first, VkDeviceSize(range)*samples,
					      in_run*samples, 2*samples, 0, word, px, n_rows);
					piece(*upscaling_multisampled_hidden_rdram, first/2*entry, VkDeviceSize(range)/2*entry*samples,
					      in_run/2*entry*samples, entry*samples, 0, hidden_word, px, n_rows);
					static bool logged_pairs = false;
					if (!logged_pairs) {
					    LOGI("Snap interleaved pair fill %u rows %u samples %u\n",px,n_rows,samples);
					    logged_pairs = true;
					}
				}
			};
			// Rows that start in [a, b): r0 is the first, r1 one past the last.
			const uint32_t r0 = a <= first_byte ? 0 : (a - first_byte + row_bytes - 1) / row_bytes;
			uint32_t r1 = (b - first_byte + row_bytes - 1) / row_bytes;
			r1 = std::min(r1, rows);
			// The tail of a row that started before a (in the previous run).
			if (r0 > 0)
			{
				const uint32_t prev = first_byte + (r0 - 1) * row_bytes;
				if (prev + span_bytes > a)
					emit(a, (prev + span_bytes - a) / 2, 1);
			}
			if (r1 > r0)
			{
				// The last row that starts here may run past b into the next run.
				const uint32_t last = first_byte + (r1 - 1) * row_bytes;
				const bool last_crosses = last + span_bytes > b;
				const uint32_t whole = r1 - r0 - (last_crosses ? 1 : 0);
				emit(first_byte + r0 * row_bytes, span, whole);
				if (last_crosses)
					emit(last, (b - last) / 2, 1);
			}
			a = b;
		}
	}

	cmd.barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
	            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
	            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);
}

bool Renderer::render_pass_is_upscaled() const
{
	if (ssrb_live())
		return true;

	bool need_render_pass = fb.width != 0 && fb.deduced_height != 0 && !stream.span_info_jobs.empty();
	return need_render_pass && should_render_upscaled();
}

bool Renderer::should_render_upscaled() const
{
	if (caps.upscaling > 1 && !skip_upscaled)
	{
		// A heuristic. There is no point to render upscaled for purely off-screen passes.
		// We should ideally only upscale the final pass which hits screen.
		// From a heuristic point-of-view we expect only 16-bit/32-bit frame buffers to be relevant,
		// and only frame buffers with at least 256 pixels.
		return (fb.fmt == FBFormat::RGBA5551 || fb.fmt == FBFormat::RGBA8888) && fb.width >= 256;
	}
	else
		return false;
}

void Renderer::ensure_command_buffer()
{
	if (!stream.cmd)
	{
		stream.cmd = device->request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
		stream_work++;
	}

	if (!caps.ubershader && indirect_dispatch_buffer && !joey_indirect_cleared)
	{
		joey_indirect_cleared = true;
		clear_indirect_buffer(*stream.cmd);
		stream.cmd->barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
							VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
	}
}

void Renderer::set_tile(uint32_t tile, const TileMeta &meta)
{
	if (memo_on) memo_dirty |= 1u << (tile & 7);
	tiles[tile].meta = meta;
}

void Renderer::set_tile_size(uint32_t tile, uint32_t slo, uint32_t shi, uint32_t tlo, uint32_t thi)
{
	if (memo_on) memo_dirty |= 1u << (tile & 7);
	tiles[tile].size.slo = slo;
	tiles[tile].size.shi = shi;
	tiles[tile].size.tlo = tlo;
	tiles[tile].size.thi = thi;
}

void Renderer::notify_idle_command_thread()
{
	maintain_queues_idle();
}

bool Renderer::tmem_upload_needs_flush(uint32_t addr) const
{
	// Not perfect, since TMEM upload could slice into framebuffer,
	// but I doubt this will be an issue (famous last words ...)

	if (fb.color_write_pending)
	{
		uint32_t offset = (addr - fb.addr) & (rdram_size - 1);
		uint32_t pending_pixels = fb.deduced_height * fb.width;

		switch (fb.fmt)
		{
		// IA88 is 2 bytes a pixel, I8 one: they were the other way round, so a load from the second half of an IA88
		// framebuffer's pending pixels read RDRAM before the draws there (libretro parallel-n64 a08bedc).
		case FBFormat::RGBA5551:
		case FBFormat::IA88:
			offset >>= 1;
			break;

		case FBFormat::RGBA8888:
			offset >>= 2;
			break;

		default:
			break;
		}

		if (offset < pending_pixels)
		{
			//LOGI("Flushing render pass due to coherent TMEM fetch from color buffer.\n");
			return true;
		}
	}

	if (fb.depth_write_pending)
	{
		uint32_t offset = (addr - fb.depth_addr) & (rdram_size - 1);
		uint32_t pending_pixels = fb.deduced_height * fb.width;
		offset >>= 1;

		if (offset < pending_pixels)
		{
			//LOGI("Flushing render pass due to coherent TMEM fetch from depth buffer.\n");
			return true;
		}
	}

	return false;
}

// gopher64 parallel-rdp-standalone 1e94c7730 + 19316eae7 (MIT, ported 2026-11-21): the check above only looks at the
// load's start address, so a load that starts before a colour or depth image still being drawn in this batch and runs
// into it (or a TLUT from just-drawn pixels) read RDRAM from before those draws. This tests the upload's whole byte
// range against both images, both ways round, modulo RDRAM size.
bool Renderer::tmem_upload_range_needs_flush(uint32_t addr, uint32_t length) const
{
	uint32_t mask = uint32_t(rdram_size - 1);
	auto overlaps = [&](uint32_t base, uint32_t size) {
		return size != 0 && (((addr - base) & mask) < size || ((base - addr) & mask) < length);
	};

	return (fb.color_write_pending && overlaps(fb.addr, get_byte_size_for_bound_color_framebuffer())) ||
	       (fb.depth_write_pending && overlaps(fb.depth_addr, get_byte_size_for_bound_depth_framebuffer()));
}

// One upload's real RDRAM extent (as the shader fetches it: whole 64-bit groups, and a TLUT's four-word over-fetch
// from an unaligned address, update_tmem_lut in tmem_update.comp), rounded out to 64 bytes. TMEM uploads run before
// the batch's draws, so an earlier draw into that range is finished first; on the incoherent path the same range is
// marked for GPU read.
void Renderer::prepare_tmem_upload(const UploadInfo &upload)
{
	// An empty upload reads no RDRAM; with a 0 height or width the sums below wrap to ~4 GB and always matched,
	// flushing the batch for nothing (release audit 2026-11-22).
	if (upload.height <= 0 || upload.vram_effective_width <= 0)
		return;
	uint32_t addr = uint32_t(upload.vram_addr);
	unsigned bytes_per_texel = 1u << (upload.vram_size - 1);
	unsigned row_bytes = upload.vram_effective_width * bytes_per_texel;
	if (upload.mode == int32_t(UploadMode::TLUT))
	{
		row_bytes = (upload.vram_effective_width - 1) * bytes_per_texel + 2;
		if (bytes_per_texel == 1 || (addr & 1))
			row_bytes += 6;
	}

	uint32_t src = addr & ~63u;
	uint32_t end = addr + (upload.height - 1) * upload.vram_width * bytes_per_texel + row_bytes;
	uint32_t length = ((end + 63u) & ~63u) - src;

	if (tmem_upload_range_needs_flush(src, length))
		{ joey_flush_tag = 12; flush_queues(); }
	if (!is_host_coherent)
		mark_pages_for_gpu_read(src, length);
}

void Renderer::load_tile(uint32_t tile, const LoadTileInfo &info)
{
	if (validation_iface && info.mode == UploadMode::TLUT)
	{
		if ((info.thi >> 2) > (info.tlo >> 2))
		{
			validation_iface->report_rdp_crash(ValidationError::InvalidMultilineLoadTlut,
			                                   "Attempting to load multiple lines in TLUT.");
		}
	}

	static const bool range_on = !(getenv("PARALLEL_RDP_TMEM_RANGE") && getenv("PARALLEL_RDP_TMEM_RANGE")[0] == '0');
	tmem_range_check = range_on;
	if (!tmem_range_check && tmem_upload_needs_flush(info.tex_addr))
		{ joey_flush_tag = 13; flush_queues(); }

	// Detect noop cases.
	if (info.mode != UploadMode::Block)
	{
		if ((info.thi >> 2) < (info.tlo >> 2))
			return;

		unsigned pixel_count = (((info.shi >> 2) - (info.slo >> 2)) + 1) & 0xfff;
		if (!pixel_count)
			return;
	}
	else
	{
		unsigned pixel_count = ((info.shi - info.slo) + 1) & 0xfff;
		if (!pixel_count || pixel_count > 2048)
			return;
	}

	if (!is_host_coherent && !tmem_range_check)
	{
		unsigned pixel_count;
		unsigned offset_pixels;
		unsigned base_addr = info.tex_addr;

		if (info.mode == UploadMode::Block)
		{
			pixel_count = (info.shi - info.slo + 1) & 0xfff;
			offset_pixels = info.slo + info.tex_width * info.tlo;
		}
		else
		{
			unsigned max_x = ((info.shi >> 2) - (info.slo >> 2)) & 0xfff;
			unsigned max_y = (info.thi >> 2) - (info.tlo >> 2);
			pixel_count = max_y * info.tex_width + max_x + 1;
			offset_pixels = (info.slo >> 2) + info.tex_width * (info.tlo >> 2);
		}

		unsigned byte_size = pixel_count << (unsigned(info.size) - 1);
		byte_size = (byte_size + 7) & ~7;
		base_addr += offset_pixels << (unsigned(info.size) - 1);
		mark_pages_for_gpu_read(base_addr, byte_size);
	}

	if (info.mode == UploadMode::Tile)
	{
		auto &meta = tiles[tile].meta;
		unsigned pixels_coverered_per_line = (((info.shi >> 2) - (info.slo >> 2)) + 1) & 0xfff;

		// Technically, 32-bpp TMEM upload and YUV upload will work like 16bpp, just split into two halves, but that also means
		// we get 2kB wraparound instead of 4kB wraparound, so this works out just fine for our purposes.
		unsigned quad_words_covered_per_line = ((pixels_coverered_per_line << unsigned(meta.size)) + 15) >> 4;

		// Deal with mismatch in state, there is no reasonable scenarios where this should even matter, but you never know ...
		if (unsigned(meta.size) > unsigned(info.size))
			quad_words_covered_per_line <<= unsigned(meta.size) - unsigned(info.size);
		else if (unsigned(meta.size) < unsigned(info.size))
			quad_words_covered_per_line >>= unsigned(info.size) - unsigned(meta.size);

		// Compute a conservative estimate for how many bytes we're going to splat down into TMEM.
		unsigned bytes_covered_per_line = std::max<unsigned>(quad_words_covered_per_line * 8, meta.stride);

		unsigned max_bytes_per_line = 0x1000;
		// We need to write lower and upper halves at once,
		// so we need to wrap around at 2k boundary.
		if (meta.fmt == TextureFormat::YUV)
			max_bytes_per_line /= 2;

		unsigned num_lines = ((info.thi >> 2) - (info.tlo >> 2)) + 1;
		unsigned total_bytes_covered = bytes_covered_per_line * num_lines;

		if (total_bytes_covered > max_bytes_per_line)
		{
			// Welp, for whatever reason, the game wants to write more than 4k of texture data to TMEM in one go.
			// We can only handle 4kB in one go due to wrap-around effects,
			// so split up the upload in multiple chunks.

			unsigned max_lines_per_iteration = max_bytes_per_line / bytes_covered_per_line;
			// Align T-state.
			max_lines_per_iteration &= ~1u;

			if (max_lines_per_iteration == 0)
			{
				LOGE("Pure insanity where content is attempting to load more than 2kB of TMEM data in one single line ...\n");
				// Could be supported if we start splitting up horizonal direction as well, but seriously ...
				return;
			}

			for (unsigned line = 0; line < num_lines; line += max_lines_per_iteration)
			{
				unsigned to_copy_lines = std::min(num_lines - line, max_lines_per_iteration);

				LoadTileInfo tmp_info = info;
				tmp_info.tlo = info.tlo + (line << 2);
				tmp_info.thi = tmp_info.tlo + ((to_copy_lines - 1) << 2);
				load_tile_iteration(tile, tmp_info, line * meta.stride);
			}

			if (memo_on) memo_dirty |= 1u << (tile & 7);
	auto &size = tiles[tile].size;
			size.slo = info.slo;
			size.shi = info.shi;
			size.tlo = info.tlo;
			size.thi = info.thi;
		}
		else
			load_tile_iteration(tile, info, 0);
	}
	else
		load_tile_iteration(tile, info, 0);
}

void Renderer::load_tile_iteration(uint32_t tile, const LoadTileInfo &info, uint32_t tmem_offset)
{
	if (memo_on) memo_dirty |= 1u << (tile & 7);
	auto &size = tiles[tile].size;
	auto &meta = tiles[tile].meta;
	size.slo = info.slo;
	size.shi = info.shi;
	size.tlo = info.tlo;
	size.thi = info.thi;

	if (meta.fmt == TextureFormat::YUV && ((meta.size != TextureSize::Bpp16) || (info.size != TextureSize::Bpp16)))
	{
		LOGE("Only 16bpp is supported for YUV uploads.\n");
		return;
	}

	// This case does not appear to be supported.
	if (info.size == TextureSize::Bpp4)
	{
		LOGE("4-bit VRAM pointer crashes the RDP.\n");
		if (validation_iface)
			validation_iface->report_rdp_crash(ValidationError::LoadTile4bpp, "4-bit VRAM pointer crashes the RDP.");
		return;
	}

	if (meta.size == TextureSize::Bpp32 && meta.fmt != TextureFormat::RGBA)
	{
		LOGE("32bpp tile uploads must using RGBA texture format, unsupported otherwise.\n");
		return;
	}

	if (info.mode == UploadMode::TLUT && meta.size == TextureSize::Bpp32)
	{
		LOGE("TLUT uploads with 32bpp tiles are unsupported.\n");
		return;
	}

	if (info.mode != UploadMode::TLUT)
	{
		if (info.size == TextureSize::Bpp32 && meta.size == TextureSize::Bpp8)
		{
			LOGE("FIXME: Loading tile with Texture 32-bit and Tile 8-bit. This creates insane results, unsupported.\n");
			return;
		}
		else if (info.size == TextureSize::Bpp16 && meta.size == TextureSize::Bpp4)
		{
			LOGE("FIXME: Loading tile with Texture 16-bit and Tile 4-bit. This creates insane results, unsupported.\n");
			return;
		}
		else if (info.size == TextureSize::Bpp32 && meta.size == TextureSize::Bpp4)
		{
			LOGE("FIXME: Loading tile with Texture 32-bit and Tile 4-bit. This creates insane results, unsupported.\n");
			return;
		}
	}

	UploadInfo upload = {};
	upload.tmem_stride_words = meta.stride >> 1;

	uint32_t upload_x = 0;
	uint32_t upload_y = 0;

	auto upload_mode = info.mode;

	if (upload_mode == UploadMode::Block)
	{
		upload_x = info.slo;
		upload_y = info.tlo;

		// LoadBlock is kinda awkward. Rather than specifying width and height, we get width and dTdx.
		// dTdx will increment and generate a T coordinate based on S coordinate (T = (S_64bpp_word * dTdx) >> 11).
		// The stride is added on top of this, so effective stride is stride(T) + stride(tile).
		// Usually it makes sense for stride(tile) to be 0, but it doesn't have to be ...
		// The only reasonable solution is to try to decompose this mess into a normal width/height/stride.
		// In the general dTdx case, we don't have to deduce a stable value for stride.
		// If dTdx is very weird, we might get variable stride, which is near-impossible to deal with.
		// However, it makes zero sense for content to actually rely on this behavior.
		// Even if there are inaccuracies in the fraction, we always floor it to get T, and thus we'll have to run
		// for quite some time to observe the fractional error accumulate.

		unsigned pixel_count = (info.shi - info.slo + 1) & 0xfff;

		unsigned dt = info.thi;

		unsigned max_tmem_iteration = (pixel_count - 1) >> (4u - unsigned(info.size));
		unsigned max_t = (max_tmem_iteration * dt) >> 11;

		if (max_t != 0)
		{
			// dT is an inverse which is not necessarily accurate, we can end up with an uneven amount of
			// texels per "line". If we have stride == 0, this is fairly easy to deal with,
			// but for the case where stride != 0, it is very difficult to implement it correctly.
			// We will need to solve this kind of equation for X:

			// TMEM word = floor((x * dt) / 2048) * stride + x
			// This equation has no solutions for cases where we stride over TMEM words.
			// The only way I can think of is to test all candidates for the floor() expression, and see if that is a valid solution.
			// We can find an conservative estimate for floor() by:
			// t_min = TMEM word / (max_num_64bpp_elements + stride)
			// t_max = TMEM word / (min_num_64bpp_elements + stride)
			unsigned max_num_64bpp_elements_before_wrap = ((1u << 11u) + dt - 1u) / dt;
			unsigned min_num_64bpp_elements_before_wrap = (1u << 11u) / dt;

			bool uneven_dt = max_num_64bpp_elements_before_wrap != min_num_64bpp_elements_before_wrap;

			if (uneven_dt)
			{
				// If we never get rounding errors, we can handwave this issue away and pretend that min == max iterations.
				// This is by far the common case.

				// Each overflow into next T adds a certain amount of error.
				unsigned overflow_amt = dt * max_num_64bpp_elements_before_wrap - (1 << 11);

				// Multiply this by maximum value of T we can observe, and we have a conservative estimate for our T error.
				overflow_amt *= max_t;

				// If this error is less than 1 step of dt, we can be certain that we will get max_num iterations every time,
				// and we can ignore the worst edge cases.
				if (overflow_amt < dt)
				{
					min_num_64bpp_elements_before_wrap = max_num_64bpp_elements_before_wrap;
					uneven_dt = false;
				}
			}

			// Add more precision bits to DXT. We might have to shift it down if we have a meta.size fixup down below.
			// Also makes the right shift nicer (16 vs 11).
			upload.dxt = dt << 5;

			if (meta.size == TextureSize::Bpp32 || meta.fmt == TextureFormat::YUV)
			{
				// We iterate twice for Bpp32 and YUV to complete a 64bpp word.
				upload.tmem_stride_words <<= 1;

				// Pure, utter insanity, but no content should *ever* hit this ...
				if (uneven_dt && meta.size != info.size)
				{
					LOGE("Got uneven_dt, and texture size != tile size.\n");
					return;
				}
			}

			// If TMEM and VRAM bpp misalign, we need to fixup this since we step too fast or slow.
			if (unsigned(meta.size) > unsigned(info.size))
			{
				unsigned shamt = unsigned(meta.size) - unsigned(info.size);
				max_num_64bpp_elements_before_wrap <<= shamt;
				min_num_64bpp_elements_before_wrap <<= shamt;
				// Need to step slower so we can handle the added striding.
				upload.dxt >>= shamt;
			}
			else if (unsigned(info.size) > unsigned(meta.size))
			{
				// Here we step multiple times over the same pixel, but potentially with different T state,
				// since dTdx applies between the iterations.
				// Horrible, horrible mess ...
				LOGE("LoadBlock: VRAM bpp size is larger than tile bpp. This is unsupported.\n");
				return;
			}

			unsigned max_line_stride_64bpp = max_num_64bpp_elements_before_wrap + (upload.tmem_stride_words >> 2);
			unsigned min_line_stride_64bpp = min_num_64bpp_elements_before_wrap + (upload.tmem_stride_words >> 2);

			// Multiplying 64bpp TMEM word by these gives us lower and upper bounds for T.
			// These serve as candidate expressions for floor().
			float min_t_mod = 1.0f / float(max_line_stride_64bpp);
			float max_t_mod = 1.0f / float(min_line_stride_64bpp);
			upload.min_t_mod = min_t_mod;
			upload.max_t_mod = max_t_mod;

			upload.width = pixel_count;
			upload.height = 1;
			upload.tmem_stride_words >>= 2; // Stride in 64bpp instead of 16bpp.
		}
		else
		{
			// We never trigger a case where T is non-zero, so this is equivalent to a Tile upload.
			upload.width = pixel_count;
			upload.height = 1;
			upload.tmem_stride_words = 0;
			upload_mode = UploadMode::Tile;
		}
	}
	else
	{
		upload_x = info.slo >> 2;
		upload_y = info.tlo >> 2;
		upload.width = (((info.shi >> 2) - (info.slo >> 2)) + 1) & 0xfff;
		upload.height = ((info.thi >> 2) - (info.tlo >> 2)) + 1;
	}

	if (!upload.width)
		return;

	switch (info.size)
	{
	case TextureSize::Bpp8:
		upload.vram_effective_width = (upload.width + 7) & ~7;
		break;

	case TextureSize::Bpp16:
		// In 16-bit VRAM pointer with TLUT, we iterate one texel at a time, not 4.
		if (upload_mode == UploadMode::TLUT)
			upload.vram_effective_width = upload.width;
		else
			upload.vram_effective_width = (upload.width + 3) & ~3;
		break;

	case TextureSize::Bpp32:
		upload.vram_effective_width = (upload.width + 1) & ~1;
		break;

	default:
		break;
	}

	// Uploads happen in chunks of 8 bytes in groups of 4x16-bits.
	switch (meta.size)
	{
	case TextureSize::Bpp4:
		upload.width = (upload.width + 15) & ~15;
		upload.width >>= 2;
		break;

	case TextureSize::Bpp8:
		upload.width = (upload.width + 7) & ~7;
		upload.width >>= 1;
		break;

	case TextureSize::Bpp16:
		upload.width = (upload.width + 3) & ~3;
		// Consider YUV uploads to be 32bpp since that's kinda what they are.
		if (meta.fmt == TextureFormat::YUV)
			upload.width >>= 1;
		break;

	case TextureSize::Bpp32:
		upload.width = (upload.width + 1) & ~1;
		break;

	default:
		LOGE("Unimplemented!\n");
		break;
	}

	if (upload.height > 1 && upload_mode == UploadMode::TLUT)
	{
		LOGE("Load TLUT with height > 1 is not supported.\n");
		return;
	}

	upload.vram_addr = info.tex_addr + ((info.tex_width * upload_y + upload_x) << (unsigned(info.size) - 1));
	upload.vram_width = upload_mode == UploadMode::Block ? upload.vram_effective_width : info.tex_width;
	upload.vram_size = int32_t(info.size);

	upload.tmem_offset = (meta.offset + tmem_offset) & 0xfff;
	upload.tmem_size = int32_t(meta.size);
	upload.tmem_fmt = int32_t(meta.fmt);
	upload.mode = int32_t(upload_mode);

	upload.inv_tmem_stride_words = 1.0f / float(upload.tmem_stride_words);

	if (tmem_range_check)
		prepare_tmem_upload(upload);
	stream.tmem_upload_infos.push_back(upload);
	if (stream.tmem_upload_infos.size() + 1 >= Limits::MaxTMEMInstances)
		{ joey_flush_tag = 14; flush_queues(); }
}

void Renderer::set_blend_color(uint32_t color)
{
	constants.blend_color = color;
}

void Renderer::set_fog_color(uint32_t color)
{
	constants.fog_color = color;
}

void Renderer::set_env_color(uint32_t color)
{
	constants.env_color = color;
}

void Renderer::set_fill_color(uint32_t color)
{
	constants.fill_color = color;
}

void Renderer::set_primitive_depth(uint16_t prim_depth, uint16_t prim_dz)
{
	constants.prim_depth = int32_t(prim_depth & 0x7fff) << 16;
	constants.prim_dz = prim_dz;
}

void Renderer::set_enable_primitive_depth(bool enable)
{
	constants.use_prim_depth = enable;
}

void Renderer::set_convert(uint16_t k0, uint16_t k1, uint16_t k2, uint16_t k3, uint16_t k4, uint16_t k5)
{
	constants.convert[0] = 2 * sext<9>(k0) + 1;
	constants.convert[1] = 2 * sext<9>(k1) + 1;
	constants.convert[2] = 2 * sext<9>(k2) + 1;
	constants.convert[3] = 2 * sext<9>(k3) + 1;
	constants.convert[4] = k4;
	constants.convert[5] = k5;
}

void Renderer::set_color_key(unsigned component, uint32_t width, uint32_t center, uint32_t scale)
{
	constants.key_width[component] = width;
	constants.key_center[component] = center;
	constants.key_scale[component] = scale;
}

void Renderer::set_primitive_color(uint8_t min_level, uint8_t prim_lod_frac, uint32_t color)
{
	constants.primitive_color = color;
	constants.min_level = min_level;
	constants.prim_lod_frac = prim_lod_frac;
}

bool Renderer::can_support_minimum_subgroup_size(unsigned size) const
{
	return supports_subgroup_size_control(size, device->get_device_features().vk11_props.subgroupSize);
}

bool Renderer::supports_subgroup_size_control(uint32_t minimum_size, uint32_t maximum_size) const
{
	auto &features = device->get_device_features();

	if (!features.vk13_features.computeFullSubgroups)
		return false;

	bool use_varying = minimum_size <= features.vk13_props.minSubgroupSize &&
	                   maximum_size >= features.vk13_props.maxSubgroupSize;

	if (!use_varying)
	{
		bool outside_range = minimum_size > features.vk13_props.maxSubgroupSize ||
		                     maximum_size < features.vk13_props.minSubgroupSize;
		if (outside_range)
			return false;

		if ((features.vk13_props.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) == 0)
			return false;
	}

	return true;
}

// Joey64 dev switch N64_COMPILE_IDLE=1 (azahar-rf idea 4, their bca48fc09: compile threads cost an Adreno 722 25-38 ms
// frames): a compile thread whose work nothing waits for any more runs at idle priority (SCHED_IDLE, else nice 19), so
// it only takes a core the emulation and the driver leave free. One way: a thread never goes back (raising it again
// may need a permission an app doesn't have). Off by default; read once.
static bool compile_idle_wanted()
{
	static const bool wanted = [] { const char *e = getenv("N64_COMPILE_IDLE"); return e && (e[0] == '1' || e[0] == '2'); }();
	return wanted;
}

#if defined(__linux__) || defined(__ANDROID__)
// The slowest cores (lowest cpuinfo_max_freq): a thread made by the emulation thread keeps its big-core mask, so an idle
// compile thread would still sit on the cores the emulation wants (azahar-rf deep dive idea 13, their bca48fc09 moves
// idle work to the slow cores). False when the cores can't be read or are all alike.
static bool slowest_cores(cpu_set_t &set)
{
	long low = 0, high = 0;
	long freq[CPU_SETSIZE] = {};
	int n = 0;
	for (int i = 0; i < CPU_SETSIZE; i++)
	{
		char path[96];
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
		FILE *f = fopen(path, "r");
		if (!f)
		{
			if (i > 0 && n == 0)
				break;
			continue;
		}
		if (fscanf(f, "%ld", &freq[i]) != 1)
			freq[i] = 0;
		fclose(f);
		if (freq[i] > 0)
		{
			n++;
			low = low == 0 ? freq[i] : std::min(low, freq[i]);
			high = std::max(high, freq[i]);
		}
	}
	if (n == 0 || low == high)
		return false;
	CPU_ZERO(&set);
	for (int i = 0; i < CPU_SETSIZE; i++)
		if (freq[i] == low)
			CPU_SET(i, &set);
	return true;
}
#endif

// Set when the launch has no pre-build wait (pre-build off, Adreno): the worker's queue then holds only demand requests whose
// draws already fell back, so nothing waits for it from load and N64_COMPILE_IDLE may apply at once. A flag of its own
// (not pipeline_worker_may_idle), so N64_VARIANTS_FIRST's order is unchanged.
static std::atomic<bool> joey_idle_without_wait{false};

void Renderer::allow_idle_compiles()
{
	if (!compile_idle_wanted())
		return;
	joey_idle_without_wait.store(true, std::memory_order_release);
	LOGI("paraLLEl-RDP: no pre-build wait at load: compile threads may go idle from the start (N64_COMPILE_IDLE).\n");
}

static void compile_thread_idle(const char *who)
{
	thread_local bool done = false;
	if (done || !compile_idle_wanted())
		return;
	done = true;
#if defined(__linux__) || defined(__ANDROID__)
	// N64_COMPILE_IDLE=2: idle priority and the slowest cores.
	static const bool slow = [] { const char *e = getenv("N64_COMPILE_IDLE"); return e && e[0] == '2'; }();
	if (slow)
	{
		cpu_set_t set;
		if (slowest_cores(set) && sched_setaffinity(0, sizeof(set), &set) == 0)
			LOGI("paraLLEl-RDP: %s moved to the slowest cores (%d).\n", who, CPU_COUNT(&set));
		else
			LOGI("paraLLEl-RDP: %s: no slower cores to move to.\n", who);
	}
	struct sched_param p = {};
	if (sched_setscheduler(0, SCHED_IDLE, &p) == 0)
		LOGI("paraLLEl-RDP: %s compiles at idle priority (SCHED_IDLE).\n", who);
	else if (setpriority(PRIO_PROCESS, 0, 19) == 0)
		LOGI("paraLLEl-RDP: %s compiles at nice 19 (SCHED_IDLE refused).\n", who);
	else
		LOGI("paraLLEl-RDP: %s: neither SCHED_IDLE nor nice 19 could be set.\n", who);
#else
	(void)who;
#endif
}

// Joey64 (2026-12-07, low-end plan 1): how long the worker's and pre-build threads' builds take, so a warm start
// shows whether the driver's pipeline cache spares the compiler (a cache hit should be well under 1 ms). Logged every
// 128 builds: count, total ms, and how many fell under 1 / 1-10 / 10-100 / over 100 ms.
// Joey64 (2026-12-07, prepgfx mockup): the Preparing graphics wait. With N64_RDP_PREPARE=1
// (the app sets it) the first frame waits for the whole pre-build list, the background part too, so the first start
// after a shader-changing update plays at full speed; the app shows a window with this progress and a Skip button
// while a real compile (over 150 ms, not a driver-cache hit) is going on. joey64_rdp_prepare(): done (bits 0-15), total
// (16-31), state (32-39: 0 not waiting, 1 waiting, 2 waiting with real compiles). joey64_rdp_prepare_skip(): stop
// waiting; what is left builds while the game runs, as before.
static std::atomic<uint32_t> joey_prep_done{0}, joey_prep_total{0}, joey_prep_compiles{0};
// N64_RDP_PREPARE_THREADS helpers: on while the wait lasts; builds they made.
static std::atomic<bool> joey_prep_helping{false};
static std::atomic<uint32_t> joey_prep_helped{0};
static std::atomic<int> joey_prep_state{0};
static std::atomic<bool> joey_prep_skip{false};
void (*joey_prepare_tick)() = nullptr;

extern "C" __attribute__((visibility("default"))) uint64_t joey64_rdp_prepare()
{
	const uint64_t done = std::min<uint32_t>(joey_prep_done.load(std::memory_order_relaxed), 0xffff);
	const uint64_t total = std::min<uint32_t>(joey_prep_total.load(std::memory_order_relaxed), 0xffff);
	const uint64_t state = uint64_t(joey_prep_state.load(std::memory_order_acquire)) & 0xff;
	return done | (total << 16) | (state << 32);
}

extern "C" __attribute__((visibility("default"))) void joey64_rdp_prepare_skip()
{
	joey_prep_skip.store(true, std::memory_order_release);
}

static void joey_note_worker_build(std::chrono::steady_clock::duration d)
{
	if (joey_prep_state.load(std::memory_order_acquire) != 0 && d >= std::chrono::milliseconds(150))
	{
		joey_prep_compiles.fetch_add(1, std::memory_order_relaxed);
		int waiting = 1;
		joey_prep_state.compare_exchange_strong(waiting, 2, std::memory_order_acq_rel);
	}
	static std::atomic<uint32_t> count{0}, buckets[4];
	static std::atomic<uint64_t> total_us{0};
	const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(d).count());
	total_us.fetch_add(us, std::memory_order_relaxed);
	buckets[us < 1000 ? 0 : us < 10000 ? 1 : us < 100000 ? 2 : 3].fetch_add(1, std::memory_order_relaxed);
	const uint32_t n = count.fetch_add(1, std::memory_order_relaxed) + 1;
	if ((n & 127) == 0)
		LOGI("paraLLEl-RDP: background builds %u, %.0f ms in all; under 1 ms %u, 1-10 ms %u, 10-100 ms %u, over 100 ms %u.\n",
		     n, double(total_us.load(std::memory_order_relaxed)) / 1000.0,
		     buckets[0].load(std::memory_order_relaxed), buckets[1].load(std::memory_order_relaxed),
		     buckets[2].load(std::memory_order_relaxed), buckets[3].load(std::memory_order_relaxed));
}

void Renderer::PipelineExecutor::perform_work(const Vulkan::DeferredPipelineCompile &compile) const
{
	// Skip at teardown, and skip a pipeline that is already built (ahead, or for a draw).
	if (stop->load(std::memory_order_acquire) ||
	    compile.program->get_pipeline(compile.hash).pipeline != VK_NULL_HANDLE)
		return;
	// Past launch's wait, everything queued has a fallback or is a prewarm: nothing waits for it.
	if ((may_idle && may_idle->load(std::memory_order_acquire)) || joey_idle_without_wait.load(std::memory_order_acquire))
		compile_thread_idle("the pipeline worker");
	auto start_ts = device->write_calibrated_timestamp();
	const auto joey_t0 = std::chrono::steady_clock::now();
	// Joey64 (shader-prep 1221, idea 2): the scan-out's graphics pipelines come through here too (warm-up).
	if (!compile.program->get_shader(Vulkan::ShaderStage::Compute))
		Vulkan::CommandBuffer::build_graphics_pipeline(device, compile, Vulkan::CommandBuffer::CompileMode::AsyncThread);
	else
	Vulkan::CommandBuffer::build_compute_pipeline(device, compile, Vulkan::CommandBuffer::CompileMode::AsyncThread);
	joey_note_worker_build(std::chrono::steady_clock::now() - joey_t0);
	if (failed && parts->known(compile.hash) &&
	    compile.program->get_pipeline(compile.hash).pipeline == VK_NULL_HANDLE)
		failed->fetch_add(1, std::memory_order_release);
	auto end_ts = device->write_calibrated_timestamp();
	device->register_time_interval("RDP Pipeline", std::move(start_ts), std::move(end_ts),
	                               "pipeline-compilation");
}

bool Renderer::PipelineExecutor::is_sentinel(const Vulkan::DeferredPipelineCompile &compile) const
{
	return compile.hash == 0;
}

void Renderer::PipelineExecutor::notify_work_locked(const Vulkan::DeferredPipelineCompile &item) const
{
    if (early_key && item.hash && early_key->load(std::memory_order_relaxed) == item.hash)
    {
        early_key->store(0, std::memory_order_release);
        LOGI("paraLLEl-RDP early: general finished %016llx\n", (unsigned long long)item.hash);
    }
	done->fetch_add(1, std::memory_order_release);
	if (parts)
		parts->done(item.hash);
}

// The rasterizer's scale: its log2 in constant 2, or with any_scale the factor in constant 7, across in bits 24-27 and
// down in bits 28-31 (0 = not used: the bank's own modules).
uint32_t Renderer::raster_scale_log2_bits(bool upscale) const
{
	return (upscale && !caps.scale.any() ? Util::trailing_zeroes(caps.upscaling) : 0u) << RASTERIZATION_UPSCALING_LOG2_BIT_OFFSET;
}

uint32_t Renderer::raster_scale_any_bits(bool upscale) const
{
	return caps.scale.any() ? caps.scale.bits(upscale) << 24 : 0u;
}

// A rasterizer pipeline's constants are for this renderer's upscaled passes (its native ones at 1x).
bool Renderer::raster_at_scale(const uint32_t *constants) const
{
	return caps.scale.any() ? (constants[7] & 0xff000000u) == raster_scale_any_bits(true) :
	       ((constants[2] >> RASTERIZATION_UPSCALING_LOG2_BIT_OFFSET) & 3u) == Util::trailing_zeroes(caps.upscaling);
}

void Renderer::set_span_setup_constants(Vulkan::CommandBuffer &cmd, bool upscale)
{
	cmd.set_specialization_constant_mask(3);
	cmd.set_specialization_constant(0, (upscale ? caps.scale.y : 1) * ImplementationConstants::DefaultWorkgroupSize);
	if (caps.scale.any())
		cmd.set_specialization_constant(1, caps.scale.bits(upscale));
	else
		cmd.set_specialization_constant(1, upscale ? Util::trailing_zeroes(caps.upscaling) : 0u);
}

// Joey64 (2026-12-12): writes each raster state's work-list base at .x of the second run of indirect entries (the binning shader adds it
// to the slot it allocates; the rasterizer binds [base, next base)). Every entry is rewritten (0, 1, 1, base), so the
// clear shader's reset isn't needed before binning; the bound per state is the CPU's conservative tile count, which
// already caps the GPU's writes (the flush on max_shaded_tiles relies on it).
void Renderer::joey_write_work_bases(Vulkan::CommandBuffer &cmd)
{
	if (caps.ubershader || !indirect_dispatch_buffer)
		return;
	const uint32_t n = Limits::MaxStaticRasterizationStates, a = joey_work_align;
	// With N64_TILE_PACK_SLACK the buffer may be too small: the capacity check below clamps (and says so once).
	const uint32_t cap = uint32_t(tile_work_list->get_create_info().size / sizeof(TileRasterWork));
	uint32_t base = 0;
	static bool warned;
	const uint32_t *tiles = stream.state_tiles;
	for (uint32_t i = 0; i < n; i++)
	{
		if (!joey_work_packed)
		{
			joey_work_base[i] = i * caps.max_num_tile_instances;
			continue;
		}
		joey_work_base[i] = base;
		// Dev N64_TILE_PACK_SLACK=<n>: n times each state's bound plus 64 (finding an undercount; 0/unset = the bound).
		const uint32_t slack = joey_pack_slack();
		uint32_t len = std::max(tiles[i], 1u);
		if (slack)
			len = len * slack + 64;
		len = (len + a - 1) / a * a;
		if (base + len > cap)
		{
			if (!warned)
				LOGE("tile work list: state %u needs %u past %u entries\n", i, base + len, cap);
			warned = true;
			len = cap > base ? cap - base : 0;
		}
		base += len;
	}
	joey_work_base[n] = joey_work_packed ? base : n * caps.max_num_tile_instances;

	// The binning shader reads the bases from a uniform block in the per-frame constant ring (no transfer, no barriers).
	memcpy(cmd.allocate_constant_data(0, 8, n * sizeof(uint32_t)), joey_work_base, n * sizeof(uint32_t));
	// Dev N64_BASES_XFER=1: also the old 2 KB vkCmdUpdateBuffer into the indirect buffer and its two barriers (A/B of their cost; unread).
	static const bool xfer = [] { const char *e = getenv("N64_BASES_XFER"); return e && e[0] == '1'; }();
	if (!xfer)
		return;

	cmd.barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
	            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
	// Inline (vkCmdUpdateBuffer, the data in the command buffer): 2 KB, under its 64 KB limit, no staging block.
	// Dispatch entries as clear_indirect_buffer leaves them (0, 1, 1, 0), then the bases at .x of the second run.
	uint32_t p[2 * 4 * Limits::MaxStaticRasterizationStates];
	for (uint32_t i = 0; i < n; i++)
	{
		p[4 * i + 0] = 0;
		p[4 * i + 1] = 1;
		p[4 * i + 2] = 1;
		p[4 * i + 3] = 0;
		p[4 * (n + i) + 0] = joey_work_base[i];
		p[4 * (n + i) + 1] = 0;
		p[4 * (n + i) + 2] = 0;
		p[4 * (n + i) + 3] = 0;
	}
	device->get_device_table().vkCmdUpdateBuffer(cmd.get_command_buffer(), indirect_dispatch_buffer->get_buffer(), 0, sizeof(p), p);
	cmd.barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
	            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
	            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
}

void Renderer::set_tile_binning_constants(Vulkan::CommandBuffer &cmd, bool upscale)
{
	cmd.set_specialization_constant_mask(0x7f);
	cmd.set_specialization_constant(1, ImplementationConstants::TileWidth);
	cmd.set_specialization_constant(2, ImplementationConstants::TileHeight);
	cmd.set_specialization_constant(3, pass_max_prims());
	cmd.set_specialization_constant(4, upscale ? caps.max_width : Limits::MaxWidth);
	cmd.set_specialization_constant(5, caps.max_num_tile_instances);
	cmd.set_specialization_constant(6, caps.scale.any() ? caps.scale.bits(upscale) : upscale ? caps.upscaling : 1u);
}

// Joey64: the depth_blend strip used when N64_DB_STRIP is unset; logged once.
static int joey_db_strip_for(Vulkan::Device *device)
{
	static const int measured_faster[] = { 610, 613, 650, 722, 830 };
	const char *name = device->get_gpu_properties().deviceName;
	const int model = joey_adreno_model(name);
	int strip = 0;
	for (int m : measured_faster)
		if (model == m)
			strip = 10;
	LOGI("paraLLEl-RDP: depth_blend strip %d (%s) on %s.\n", strip,
	     strip ? "register-cut blender" : "stock blender", name);
	return strip;
}

void Renderer::set_depth_blend_constants(Vulkan::CommandBuffer &cmd, uint32_t fmt, bool same_addr,
                                         bool upscaled, bool force_write_mask)
{
	cmd.set_specialization_constant_mask(0xff);
	cmd.set_specialization_constant(0, uint32_t(rdram_size));
	cmd.set_specialization_constant(1, fmt);
	cmd.set_specialization_constant(2, int(same_addr));
	cmd.set_specialization_constant(3, ImplementationConstants::TileWidth);
	cmd.set_specialization_constant(4, group_height());
	cmd.set_specialization_constant(5, pass_max_prims());
	cmd.set_specialization_constant(6, upscaled ? caps.max_width : Limits::MaxWidth);
	// Bit 8: the flat upscaled RDRAM layout (memory_interfacing.h JOEY_UP_FLAT).
	// Bits 1-7: the scale's log2, or with any_scale bits 9-12 across and 13-16 down.
	const uint32_t scale_bits = caps.scale.any() ? caps.scale.bits(upscaled) << 9 :
	                            (upscaled ? Util::trailing_zeroes(caps.upscaling) : 0u) << 1u;
	depth_blend_scaling = uint32_t(force_write_mask || (!is_host_coherent && !upscaled)) | scale_bits |
	                      (upscaled && joey_up_flat ? 0x100u : 0u);
	// Upscaled: bits 17-23, fine_dither.h, at first for any pass.
	cmd.set_specialization_constant(7, depth_blend_scaling | (upscaled && fine_dither && !caps.ubershader ? FineBitsAny : 0u));
	// Joey64 DEV N64_DB_STRIP=1..11 (1-7: Tennis plan step 5 M2/M2b, timing only, pictures wrong; 8-11: register-cut candidates, pictures exact): depth_blend.comp's JOEY_STRIP,
	// in bits 16+ of constant 6 (MAX_WIDTH stays in the low 16). Not for the ubershader, which reads constant 6 whole.
	// Strip 0 (N64_DB_STRIP=0, or a GPU not on the list below): constant 6 as before, so stock pipelines keep their keys.
	// Unset, the GPU picks (2026-12-13, dbchk stock vs candidates on every family we have): candidate 10 on the Adrenos
	// measured faster with the register cut (613 +10-17% with 10; 610, 650, 722, 830 with 11, which 10 matches on the 613)
	// where it adds waves; every other GPU keeps
	// the stock blender and its stock pipeline keys (Adreno 740 at full waves already, 10 costs it 2-4% in the pass;
	// Mali-G57 and G615 1-3%; untested Adrenos stay stock until measured). A GPU measured faster joins the list.
	static const int joey_strip = getenv("N64_DB_STRIP") ? atoi(getenv("N64_DB_STRIP")) : joey_db_strip_for(device);
	if (joey_strip > 0 && joey_strip <= 11 && !caps.ubershader)
		cmd.set_specialization_constant(6, (upscaled ? caps.max_width : Limits::MaxWidth) | (uint32_t(joey_strip) << 16));
}

// The tmem update, indirect clear, span setup, tile binning, the generic rasterizer (no ubershader) and depth blend
// (every framebuffer format, depth at the colour address or not), at 1x and, when upscaling, at the upscale too,
// plus the incoherent-RDRAM resolves. Not here: the rasterizer's specialised variants (the generic one covers them
// meanwhile), the upscaled-domain passes, and the texture pack's programs when the pack is set after this.
// native_only: only the 1x span setup, tile binning, generic rasterizer and depth blend (prewarm_native_draws).
// N64_RDP_KNOWN=0: off.
//
// Joey64 run-ahead: with super-sampled read-back on, an upscaled game draws no 1x pass until run-ahead's native hidden
// frames start (600 clean frames in, rdp.cpp set_hidden_frame), and on Adreno, where the pre-build is off
// (2026-11-07), those then compiled on the spot: span setup, tile binning, the generic rasterizer (173 ms) and depth
// blend, one 282 ms frame on the Odin 3 Portal, 472 ms on the RP5 (N64_RDP_PIPE_LOG, 2026-11-30). So the first
// run-ahead frame at an upscale queues them on the worker in the background; nothing waits for them. Where the
// pre-build ran they are built already and nothing is queued. N64_RA_PREWARM=0: off.
bool joey_known_extended = false;
int joey_snap_phase = 1;
// Joey64 (2026-12-19, combined validation): builds the warm-up will queue in a later phase, counted into its progress.
std::atomic<unsigned> joey_warm_more{0};

void Renderer::prewarm_native_draws()
{
#ifndef PARALLEL_RDP_SHADER_DIR
	const char *env = getenv("N64_RA_PREWARM");
	if (!pipeline_worker || caps.upscaling <= 1 || native_draws_prewarmed || (env && env[0] == '0'))
		return;
	native_draws_prewarmed = true;
	std::vector<Vulkan::DeferredPipelineCompile> list = known_pipelines(true);
	for (auto &compile : list)
	{
		pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
		pipeline_worker->push(std::move(compile));
	}
	LOGE("paraLLEl-RDP: run-ahead: %u native-size pipelines to build in the background.\n", unsigned(list.size()));
#endif
}

std::vector<Vulkan::DeferredPipelineCompile> Renderer::known_pipelines(bool native_only)
{
	std::vector<Vulkan::DeferredPipelineCompile> list;
#ifndef PARALLEL_RDP_SHADER_DIR
	const char *env = getenv("N64_RDP_KNOWN");
	if (env && env[0] == '0')
		return list;
	std::unordered_set<Util::Hash> seen;
	auto cmd_handle = device->request_command_buffer(Vulkan::CommandBuffer::Type::AsyncCompute);
	auto &cmd = *cmd_handle;
	bool later = false; // queue_shaders: what add() takes can wait
	const auto blend_later = [this](uint32_t fmt, unsigned same_addr) {
		return wanted_blends && !(*wanted_blends & (1u << (fmt * 2 + same_addr)));
	};
	const auto add = [&]() {
		Vulkan::DeferredPipelineCompile compile;
		cmd.extract_pipeline_state(compile);
		if (!compile.program || compile.program->get_pipeline(compile.hash).pipeline != VK_NULL_HANDLE ||
		    !seen.insert(compile.hash).second)
			return;
		if (later)
			later_pipelines.insert(compile.hash);
		list.push_back(std::move(compile));
	};

	if (!native_only)
	{
		cmd.set_program(shader_bank->tmem_update);
		cmd.set_specialization_constant_mask(1);
		cmd.set_specialization_constant(0, ImplementationConstants::DefaultWorkgroupSize);
		add();

		cmd.set_program(shader_bank->clear_indirect_buffer);
		cmd.set_specialization_constant_mask(1);
		cmd.set_specialization_constant(0, ImplementationConstants::DefaultWorkgroupSize);
		add();
	}

	// Joey64 (2026-12-07): upscaled, the upscaled pass's pipelines go first (N64_KNOWN_UPSCALED_FIRST=0: native first, as
	// before). A game at 2x draws with those first; built second, Pocket Block Banjo cold 2x compiled four of them in
	// play itself, one for 2.4 s (gb2h-h2off), because the one worker was still on the native ones.
	static const bool upscaled_first = [] { const char *e = getenv("N64_KNOWN_UPSCALED_FIRST"); return !(e && e[0] == '0'); }();
	const unsigned passes = caps.upscaling > 1 && !native_only ? 2u : 1u;
	for (unsigned pass = 0; pass < passes; pass++)
	{
		const unsigned upscaled = passes == 2 && upscaled_first ? 1u - pass : pass;
		// Above 1x the 1x passes draw only without the super-sampled read back.
		const bool pass_later = wanted_blends && passes == 2 && !upscaled && caps.super_sample_readback;
		later = pass_later;
		cmd.set_program(shader_bank->span_setup);
		set_span_setup_constants(cmd, upscaled != 0);
		add();

		set_tile_binning_constants(cmd, upscaled != 0);
		uint32_t subgroup_size = device->get_device_features().vk11_props.subgroupSize;
		// With lean binning on, its two programs stand in for the plain and the hiding one.
		cmd.set_program(lean_program ? lean_program : shader_bank->tile_binning_combined);
		if (caps.subgroup_tile_binning)
		{
			if (supports_subgroup_size_control(32, subgroup_size))
			{
				cmd.enable_subgroup_size_control(true);
				cmd.set_subgroup_size_log2(true, 5, Util::trailing_zeroes(subgroup_size));
			}
		}
		else
			subgroup_size = 32;
		cmd.set_specialization_constant(0, subgroup_size);
		add();
		// Tile hiding (submit_tile_hide): the same constants and one more. The plain one stays, for passes that drop nothing.
		if (hide_program && !native_only)
		{
			cmd.set_program(lean_hide_program ? lean_hide_program : hide_program);
			cmd.set_specialization_constant_mask(0xff);
			cmd.set_specialization_constant(7, tile_hide_memory(upscaled != 0));
			add();
		}
		cmd.enable_subgroup_size_control(false);
		if (coarse_clear_program)
		{
			cmd.set_program(coarse_clear_program);
			cmd.set_specialization_constant_mask(0);
			add();
		}

		if (!caps.ubershader)
		{
			cmd.set_program(texpack_bank ? ((texpack_image || pack_image_programs_only) ? image_rasterizer() : texpack_bank->rasterizer) :
			                shader_bank->rasterizer);
			const uint32_t scale_any_bits = raster_scale_any_bits(upscaled != 0);
			cmd.set_specialization_constant_mask(scale_any_bits ? 0x87 : 7);
			cmd.set_specialization_constant(0, ImplementationConstants::TileWidth);
			cmd.set_specialization_constant(1, group_height());
			cmd.set_specialization_constant(2, raster_scale_log2_bits(upscaled != 0));
			if (scale_any_bits)
				cmd.set_specialization_constant(7, scale_any_bits);
			add();
			// The pack always uses full tiles, even beside GE8300 half tiles for draws
			// using a replacement. Queue both before the game needs either.
			if (warm_pack_rasterizer)
			{
				cmd.set_program(warm_pack_rasterizer);
				cmd.set_specialization_constant(1, ImplementationConstants::TileHeight);
				add();
			}
		}

		if (caps.ubershader)
			cmd.set_program(texpack_bank ? ((texpack_image || pack_image_programs_only) ? texpack_bank->ubershader_img : texpack_bank->ubershader) :
			                shader_bank->ubershader);
		else
			cmd.set_program(upscaled != 0 ? upscaled_blend() : shader_bank->depth_blend);
		for (uint32_t fmt = uint32_t(FBFormat::I4); fmt <= uint32_t(FBFormat::RGBA8888); fmt++)
			for (unsigned same_addr = 0; same_addr < 2; same_addr++)
			{
				set_depth_blend_constants(cmd, fmt, same_addr != 0, upscaled != 0,
				                          upscaled != 0 && caps.super_sample_readback);
				later = pass_later || blend_later(fmt, same_addr);
				add();
			}
		later = pass_later;
		const auto add_skip = [&](Vulkan::Program *program) {
			cmd.set_program(program);
			set_depth_blend_constants(cmd, uint32_t(FBFormat::RGBA5551), false, upscaled != 0, upscaled != 0 && caps.super_sample_readback);
			cmd.set_specialization_constant(7, depth_blend_scaling | DepthSkipBit | (upscaled && fine_dither ? FineBitsAny : 0u));
			add();
		};
		if (depth_skip[upscaled] && !native_only && (!texpack_bank || pack_plain()))
			add_skip(depth_skip[upscaled]);
		if (depth_skip[3] && !upscaled && !native_only && !texpack_bank)
			add_skip(depth_skip[3]);
		// N64_RDP_NATIVE_BLEND=4: its depth blend draws native passes into RGBA5551 with depth elsewhere. Its rasterizer
		// only draws specialised states, which the learned list has (joey.native_rasterizer).
		if (native_depth && !upscaled && !native_only && !texpack_bank)
		{
			cmd.set_program(native_depth);
			set_depth_blend_constants(cmd, uint32_t(FBFormat::RGBA5551), false, false, false);
			add();
		}
	}
	later = false;

	if (!is_host_coherent && !native_only)
	{
		cmd.set_program(shader_bank->masked_rdram_resolve);
		cmd.set_specialization_constant_mask(3);
		cmd.set_specialization_constant(0, ImplementationConstants::IncoherentPageSize / 4);
		cmd.set_specialization_constant(1, ImplementationConstants::IncoherentPageSize / 4);
		add();

		cmd.set_program(shader_bank->clear_write_mask);
		add();
	}

	// Joey64 (rf1-1217, Azahar RF idea 1 (b)): the import warm-up (joey64_rdp_warmup) also builds the super-sampled
	// read-back passes, which Joey64 runs in every upscaled game (the app always sets the option) and which no list
	// above had: a cold Duo 4x start after the warm-up still compiled three compute pipelines in play, one for 230 ms.
	// The same constants as submit_update_upscaled_domain / submit_clear_super_sample_write_mask; only for the warm-up
	// (joey_known_extended), so a game's own load builds what it did before.
	// Joey64 (shader-prep 1221, idea 2): the pre/post passes run in every upscaled render pass, read back or not, so they
	// are listed whenever upscaled; the clear and the SSAA resolve only with read back. N64_KNOWN_FULL=1: also at a game's
	// own load, not only in the warm-up (as parallel-n64).
	static const bool known_full = [] { const char *e = getenv("N64_KNOWN_FULL"); return e && e[0] == '1'; }();
	if ((joey_known_extended || known_full || wanted_blends) && !native_only && caps.upscaling > 1)
	{
		if (caps.super_sample_readback)
		{
			cmd.set_program(shader_bank->clear_super_sampled_write_mask);
			cmd.set_specialization_constant_mask(1);
			cmd.set_specialization_constant(0, ImplementationConstants::DefaultWorkgroupSize);
			add();
		}
		Vulkan::Program *stages[3] = { shader_bank->update_upscaled_domain_pre, shader_bank->update_upscaled_domain_post,
		                               shader_bank->update_upscaled_domain_resolve };
		for (unsigned stage = 0; stage < (caps.super_sample_readback ? 3u : 2u); stage++)
			for (unsigned pixel_size_log2 = 0; pixel_size_log2 <= 2; pixel_size_log2++)
				for (unsigned same_addr = 0; same_addr < 2; same_addr++)
				{
					cmd.set_program(stages[stage]);
					cmd.set_specialization_constant_mask(0x7f);
					cmd.set_specialization_constant(0, uint32_t(rdram_size));
					cmd.set_specialization_constant(1, pixel_size_log2);
					cmd.set_specialization_constant(2, same_addr);
					cmd.set_specialization_constant(3, ImplementationConstants::DefaultWorkgroupSize);
					cmd.set_specialization_constant(4, caps.scale.samples());
					if (stage != 1)
					{
						cmd.set_specialization_constant_mask(0xff);
						cmd.set_specialization_constant(7, uint32_t(joey_up_flat));
					}
					if (stage == 2)
					{
						// As submit_update_upscaled_domain: bit 1 the four-sample read (N64_RESOLVE_VEC, on by default since
						// cd36fb8d; without it the warm-up built a resolve play never binds).
						const char *resolve_vec_env = getenv("N64_RESOLVE_VEC");
						const bool vec = !sample_major() && !(resolve_vec_env && *resolve_vec_env == '0') &&
						                 caps.scale.samples() % 4 == 0;
						cmd.set_specialization_constant(5, uint32_t(caps.super_sample_readback_dither) | (uint32_t(vec) << 1u));
						cmd.set_specialization_constant(6, uint32_t(!is_host_coherent));
					}
					add();
				}
	}

	// Joey64 (shader-prep 1221, idea 2): the fill fast path's part-row program (no constants, one pipeline), compiled by
	// the first part-row fill otherwise. Warm-up (or N64_KNOWN_FULL) only.
	if ((joey_known_extended || known_full || listing_first_draws) && !native_only && fill_rect_ready())
	{
		cmd.set_program(fill_rect_program);
		cmd.set_specialization_constant_mask(0);
		add();
	}

	// Joey64 (2026-12-19, shader lane S1): the import warm-up also builds the snap programs (init_snap, mode 4), which
	// every 2x/4x/8x play uses in place of the generic rasterizer and depth blend and which no list had (they are untagged,
	// so no record can name them). Odin 3 8x F-Zero X after the warm-up still compiled the general snap_r (315 ms),
	// snap_d (104 ms) and the general snap_p (326 ms) in play, frames of 425 and 330 ms. The constants are the ones the
	// draws' fallbacks use: snap_r / snap_p as the generic rasterizer (mask 7), snap_d as the upscaled depth blend, every
	// format, snap_count with none. Same conditions as submit_rasterization's init_snap. Warm-up only, as above.
	// Joey64 (shader-prep 1221, idea 2): a game start builds them too (N64_SNAP_KNOWN=0: warm-up only, as before). Cold
	// starts at 2x on the 735/740/830 compiled the general snap_r / snap_p in play (9e72ea31, fef10d59: 270-410 ms each)
	// even with no-limit pre-build, because the programs did not exist when the known list was made.
	static const bool snap_in_game = [] { const char *e = getenv("N64_SNAP_KNOWN"); return !(e && e[0] == '0'); }();
	if ((joey_known_extended || snap_in_game) && !native_only && caps.upscaling > 1 && !use_planes && !texpack_bank &&
	    !debug_channel && !quad_ready())
	{
		if (!snap_checked)
			init_snap();
		if (snap_r)
		{
			if (snap_d)
				for (uint32_t fmt = uint32_t(FBFormat::I4); fmt <= uint32_t(FBFormat::RGBA8888); fmt++)
					for (unsigned same_addr = 0; same_addr < 2; same_addr++)
					{
						cmd.set_program(snap_d);
						set_depth_blend_constants(cmd, fmt, same_addr != 0, true, caps.super_sample_readback);
						later = blend_later(fmt, same_addr);
						add();
					}
			later = false;
			if (snap_d && depth_skip[2])
			{
				cmd.set_program(depth_skip[2]);
				set_depth_blend_constants(cmd, uint32_t(FBFormat::RGBA5551), false, true, caps.super_sample_readback);
				cmd.set_specialization_constant(7, depth_blend_scaling | DepthSkipBit | (fine_dither ? FineBitsAny : 0u));
				add();
			}
			if (snap_count)
			{
				cmd.set_program(snap_count);
				cmd.set_specialization_constant_mask(0);
				add();
			}
			Vulkan::Program *general[2] = { snap_r, snap_p };
			for (auto *program : general)
			{
				if (!program)
					continue;
				cmd.set_program(program);
				cmd.set_specialization_constant_mask(7);
				cmd.set_specialization_constant(0, ImplementationConstants::TileWidth);
				cmd.set_specialization_constant(1, group_height());
				cmd.set_specialization_constant(2, Util::trailing_zeroes(caps.upscaling) << RASTERIZATION_UPSCALING_LOG2_BIT_OFFSET);
				add();
			}
		}
	}

	if (group_r && !native_only && !texpack_bank)
	{
		cmd.set_program(snap_count);
		cmd.set_specialization_constant_mask(0);
		add();
	}

	// Joey64 (2026-12-19, S1 checkpoint): phase 2 of the warm-up queues the snap programs alone (rdp.cpp saves the cache
	// between the phases, so a game start that ends the warm-up during the snap builds keeps everything before them).
	// Phase 0 leaves them out and counts them (joey_warm_more), so the published progress doesn't read as all built at the
	// end of phase 0 (a game start judged the warm-up done there and waited out its whole limit, cvm intr3.5).
	if (joey_known_extended && joey_snap_phase != 1)
	{
		const Vulkan::Program *snaps[5] = { snap_r, snap_p, snap_d, snap_count, depth_skip[2] };
		auto is_snap = [&snaps](const Vulkan::DeferredPipelineCompile &c) {
			return c.program && (c.program == snaps[0] || c.program == snaps[1] || c.program == snaps[2] || c.program == snaps[3] || c.program == snaps[4]);
		};
		const size_t before = list.size();
		if (joey_snap_phase == 2)
			list.erase(std::remove_if(list.begin(), list.end(), [&is_snap](const Vulkan::DeferredPipelineCompile &c) { return !is_snap(c); }), list.end());
		else
			list.erase(std::remove_if(list.begin(), list.end(), is_snap), list.end());
		joey_warm_more.store(joey_snap_phase == 0 ? unsigned(before - list.size()) : 0u, std::memory_order_relaxed);
	}
	cmd.set_specialization_constant_mask(0);
	device->submit(cmd_handle);

	// The draws' generic rasterizers first (the stand-ins every first draw needs, 270-410 ms each cold), so a no-wait
	// build at load has them before the first draw. N64_KNOWN_GENERAL_FIRST=0: list order as before.
	static const bool general_first = [] { const char *e = getenv("N64_KNOWN_GENERAL_FIRST"); return !(e && e[0] == '0'); }();
	if (general_first)
	{
		// Right after them, waited for by nothing: the snap depth blends a game's first second draws with.
		std::stable_partition(list.begin(), list.end(), [this](const Vulkan::DeferredPipelineCompile &c) {
			return early_fine_blend(c);
		});
		std::stable_partition(list.begin(), list.end(), [this](const Vulkan::DeferredPipelineCompile &c) {
			return early_snap_blend(c);
		});
		std::stable_partition(list.begin(), list.end(), [this](const Vulkan::DeferredPipelineCompile &c) {
			const bool raster = c.program && (c.program == shader_bank->rasterizer || c.program == snap_r || c.program == snap_p);
			return raster && c.potential_static_state.spec_constant_mask == 7;
		});
	}

	if (!native_only && !joey_extra_known.empty())
	{
		unsigned added = 0;
		for (auto &compile : joey_extra_known)
			if (compile.program && compile.program->get_pipeline(compile.hash).pipeline == VK_NULL_HANDLE &&
			    seen.insert(compile.hash).second)
			{
				list.push_back(std::move(compile));
				added++;
			}
		LOGI("paraLLEl-RDP: known: %u scan-out pipelines added.\n", added);
		joey_extra_known.clear();
	}

	// Joey64 (2026-12-07, low-end cold freeze): the general rasterizer first. It is by far the slowest to compile (RG353P
	// Mali-G52 6.1 s, Pocket Block 2.4 s, the rest 10-500 ms) and the game's first draws need it, so the worker starts it
	// the moment the game loads instead of after the small ones (lc1-353: the draw had to compile it itself 2.5 s later).
	// Upscaled-first order is kept within it. N64_RDP_RASTER_FIRST=0 = the order above.
	static const bool raster_first = [] { const char *e = getenv("N64_RDP_RASTER_FIRST"); return !(e && e[0] == '0'); }();
	if (raster_first && !caps.ubershader)
	{
		const Vulkan::Program *r = texpack_bank ? ((texpack_image || pack_image_programs_only) ? image_rasterizer() : texpack_bank->rasterizer) :
		                           shader_bank->rasterizer;
		std::stable_partition(list.begin(), list.end(),
		                      [r](const Vulkan::DeferredPipelineCompile &c) { return c.program == r; });
	}
#endif
	return list;
}

// Joey64 (2026-12-18, RG477M Mario Party 2): a list record for a program this run never binds is not built ahead.
// The ubershader is bound only with caps.ubershader; a list learned with it on (or on another driver) still held its
// records, and building them ahead aborted malisx2 in j64-rdp-pipe at load (10 ubershader records alone: 2/2 SIGABRT,
// the list without them 2/2 alive). N64_RDP_PREBUILD_UNUSED=1 builds them as before.
bool Renderer::program_unused_this_run(const Vulkan::Program *program) const
{
	static const bool keep = [] { const char *e = getenv("N64_RDP_PREBUILD_UNUSED"); return e && e[0] == '1'; }();
	if (keep || caps.ubershader)
		return false;
#ifndef PARALLEL_RDP_SHADER_DIR
	if (shader_bank && program == shader_bank->ubershader)
		return true;
	if (texpack_bank && (program == texpack_bank->ubershader || program == texpack_bank->ubershader_img))
		return true;
	// With a pack and N64_RDP_PACK_PLAIN=0 every draw binds the pack's rasterizer, never the stock one's variants.
	if (texpack_bank && !pack_plain() && shader_bank && program == shader_bank->rasterizer)
		return true;
#else
	(void)program;
#endif
	return false;
}

bool Renderer::queue_shaders(uint32_t blends, unsigned &needed, unsigned &rest)
{
	needed = rest = 0;
	if (!pipeline_worker)
		return false;
	wanted_blends = &blends;
	std::vector<Vulkan::DeferredPipelineCompile> list = known_pipelines();
	wanted_blends = nullptr;
	const auto wait_for = [this](const Vulkan::DeferredPipelineCompile &c) { return later_pipelines.count(c.hash) == 0; };
	needed = unsigned(std::stable_partition(list.begin(), list.end(), wait_for) - list.begin());
	const unsigned known = needed;
	needed += seen_pipelines(list, needed);
	for (size_t i = 0; i < list.size(); i++)
		build_parts.add(list[i].hash, i < known ? BuildParts::Known : i < needed ? BuildParts::Seen : BuildParts::Rest);
	rest = unsigned(list.size()) - needed;
	pipelines_pushed.store(unsigned(list.size()), std::memory_order_relaxed);
	for (auto &compile : list)
		pipeline_worker->push(std::move(compile));
	// A second thread: the play's own variants are many small ones. Where the driver builds one at a time it only takes turns.
	if (needed > known && std::thread::hardware_concurrency() > 4)
		prebuild_threads.emplace_back([this] {
			joey_name_thread("j64-rdp-switch");
			pipeline_worker->help([this] { return pipeline_worker_stop.load(std::memory_order_acquire); });
		});
	return !list.empty();
}

// Joey64 (2026-12-26): the general rasterizers (the plain one per pass, snap_r, snap_p) cost 0.2 to 2 s each with an empty
// cache, all others together less, and the first draws need them. The one worker built them one after the other, so launch's
// 1 s limit ended before the third and the draw built it: the picture stood still for 0.6 to 2 s in the first seconds
// (Mali-G52, G57, G615, Adreno 710). Launch waits for these few, built side by side, and for nothing more than before
// otherwise. With a warm cache each takes well under 1 ms. N64_GENERALS_WAIT_MS: the longest wait (5000; 0 = off).
static long generals_wait_ms()
{
	static const long ms = [] { const char *e = getenv("N64_GENERALS_WAIT_MS"); return e && *e ? strtol(e, nullptr, 0) : 5000L; }();
	return ms;
}

// snap_d for a 16-bit picture (every game), the same with colour and depth at one address (Conker, Resident Evil 2) and for
// an 8-bit picture (Conker). The first draws need them and built them themselves (Mali-G52 190 ms, G57 100 ms, Adreno 710
// 90 ms each), 0.8 to 1 s after the wait. Built right after the general rasterizers they are there by then; waiting for the
// first too made the start 40 ms (Adreno 735) to 80 ms (G57) longer.
bool Renderer::early_snap_blend(const Vulkan::DeferredPipelineCompile &c) const
{
	const uint32_t *constants = c.potential_static_state.spec_constants;
	return snap_d && c.program == snap_d &&
	       (constants[1] == uint32_t(FBFormat::RGBA5551) || (constants[1] == uint32_t(FBFormat::I8) && constants[2] == 0));
}

// Where simple blends have their own path, the blend its passes take until their own variant is built, and passes without
// simple blends always: first needed a few frames in, so before the other first draws' programs.
bool Renderer::early_fine_blend(const Vulkan::DeferredPipelineCompile &c) const
{
	const uint32_t *constants = c.potential_static_state.spec_constants;
	return simple_blend && fine_blend && c.program == fine_blend && constants[1] == uint32_t(FBFormat::RGBA5551) &&
	       constants[2] == 0;
}

unsigned Renderer::find_generals(const std::vector<Vulkan::DeferredPipelineCompile> &known)
{
	generals.clear();
#ifndef PARALLEL_RDP_SHADER_DIR
	if (generals_wait_ms() <= 0 || caps.ubershader)
		return 0;
	const Vulkan::Program *plain = texpack_bank ? (texpack_image ? image_rasterizer() : texpack_bank->rasterizer) :
	                               shader_bank->rasterizer;
	for (auto &item : known)
	{
		const uint32_t mask = item.potential_static_state.spec_constant_mask;
		if (item.program && (item.program == plain || item.program == snap_r || item.program == snap_p) &&
		    (mask == 7 || mask == 0x87))
			generals.push_back({ item.program, item.hash });
	}
#else
	(void)known;
#endif
	return unsigned(generals.size());
}

unsigned Renderer::generals_built() const
{
	unsigned n = 0;
	for (auto &g : generals)
		if (g.first->get_pipeline(g.second).pipeline != VK_NULL_HANDLE)
			n++;
	return n;
}

void Renderer::build_first_draws()
{
	if (first_draw_list.empty())
		return;
	LOGI("paraLLEl-RDP: first draws: %u programs for the worker.\n", unsigned(first_draw_list.size()));
	for (auto &item : first_draw_list)
	{
		pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
		pipeline_worker->push(std::move(item));
	}
	first_draw_list.clear();
}

// Where a program comes in a game's first second of draws (build_generals_ahead); -1: not among them.
int Renderer::first_draw_rank(const Vulkan::DeferredPipelineCompile &c) const
{
#ifndef PARALLEL_RDP_SHADER_DIR
	const uint32_t *constants = c.potential_static_state.spec_constants;
	const Vulkan::Program *p = c.program;
	if (!p)
		return -1;
	if (early_snap_blend(c) || early_fine_blend(c))
		return 0;
	if (p == shader_bank->update_upscaled_domain_pre || p == shader_bank->update_upscaled_domain_resolve)
	{
		// By pixel size and whether colour and depth share an address. The picture read-out runs the first with one address.
		const bool pre = p == shader_bank->update_upscaled_domain_pre, same_addr = constants[2] != 0;
		if (constants[1] == 1)
			return pre ? (same_addr ? 1 : 3) : same_addr ? 8 : 6;
		return constants[1] == 0 && !same_addr ? (pre ? 7 : 8) : -1;
	}
	if (p == shader_bank->span_setup || p == (lean_program ? lean_program : shader_bank->tile_binning_combined) ||
	    p == coarse_clear_program || p == shader_bank->clear_indirect_buffer || p == fill_rect_program ||
	    p == shader_bank->clear_super_sampled_write_mask || p == shader_bank->masked_rdram_resolve ||
	    p == shader_bank->clear_write_mask)
		return 2;
	if (p == shader_bank->tmem_update)
		return 4;
	if (p == shader_bank->depth_blend || p == native_depth || (fine_blend && p == fine_blend) || is_depth_skip(p))
		return constants[1] == uint32_t(FBFormat::RGBA5551) && constants[2] == 0 ? 5 : 8;
	if (p == snap_count || (hide_program && p == (lean_hide_program ? lean_hide_program : hide_program)))
		return 6;
#else
	(void)c;
#endif
	return -1;
}

bool Renderer::build_generals_ahead()
{
	if (!pipeline_worker)
		return false;
	// The worker also builds the other programs of a game's first draws (N64_RDP_FIRST_DRAWS=0: no), from the end of the first
	// frame on. It has nothing to do until those come, and they built each of these on their own thread. Not earlier: beside
	// the general rasterizers and the first frame it takes a fast core from them (Adreno 613: a first frame of 172 ms of
	// processor time instead of 95).
	static const bool first_draws = [] { const char *e = getenv("N64_RDP_FIRST_DRAWS"); return !(e && e[0] == '0'); }();
	const uint32_t blends = (3u << (uint32_t(FBFormat::RGBA5551) * 2)) | (1u << (uint32_t(FBFormat::I8) * 2));
	if (first_draws)
	{
		wanted_blends = &blends;
		listing_first_draws = true;
	}
	std::vector<Vulkan::DeferredPipelineCompile> known = known_pipelines();
	wanted_blends = nullptr;
	listing_first_draws = false;
	if (!find_generals(known))
		return false;
	for (auto &item : known)
		for (auto &g : generals)
			if (item.program == g.first && item.hash == g.second)
			{
				pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
				pipeline_worker->push(std::move(item));
				break;
			}
	pipelines_ahead_target = pipelines_pushed.load(std::memory_order_relaxed);
	// The worker builds these after them, and nothing waits for them.
	if (first_draws)
	{
		std::stable_sort(known.begin(), known.end(), [this](const Vulkan::DeferredPipelineCompile &a,
		                                                    const Vulkan::DeferredPipelineCompile &b) {
			return first_draw_rank(a) < first_draw_rank(b);
		});
		first_draw_list.clear();
		for (auto &item : known)
			if (first_draw_rank(item) > 0 && !later_pipelines.count(item.hash))
				first_draw_list.push_back(std::move(item));
	}
	for (int fine = 0; fine < 2; fine++)
		for (auto &item : known)
			if (item.program && (fine ? early_fine_blend(item) : early_snap_blend(item)))
			{
				pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
				pipeline_worker->push(std::move(item));
			}
	return true;
}

void Renderer::build_pipelines_ahead(const Vulkan::PipelineRecord *records, size_t count,
                                     unsigned &num_urgent, unsigned &num_background)
{
	std::vector<Vulkan::DeferredPipelineCompile> background;
	num_urgent = 0;
	num_background = 0;
	if (!pipeline_worker)
		return;

	// The known pipelines first: no draw can do without them.
	std::vector<Vulkan::DeferredPipelineCompile> known = known_pipelines();
	// Joey64 (2026-12-17, RP5 cold start): with pre-build off (Adreno), the worker still starts on the exact general
	// rasterizer at load, while the boot frames before a state load run, and then on the first few of this game's
	// learned specialised rasterizer variants. Nothing waits for them at load; a fallback draw that needs the general
	// while the worker has it waits for that build instead of compiling it a second time. Every other variant is
	// requested on demand as before. N64_RDP_PREBUILD=g (general only) / h (general + learned) pick it with pre-build
	// otherwise on; N64_RDP_EARLY=0 turns it off with pre-build off; N64_RDP_EARLY_KEYS=<n> learned variants (4).
	const char *mode = getenv("N64_RDP_PREBUILD");
	static const bool early_on = [] { const char *e = getenv("N64_RDP_EARLY"); return e && (e[0] == '1' || e[0] == '2'); }();
	static const unsigned early_keys = [] {
		const char *e = getenv("N64_RDP_EARLY_KEYS");
		return e ? unsigned(strtoul(e, nullptr, 0)) : 4u;
	}();
	const bool early_learned = mode && (mode[0] == 'h' || (mode[0] == '0' && early_on));
    if (mode && (mode[0] == 'g' || early_learned))
    {
        cbef_general_only = true;
        // First exact general shader only. Retain normal lazy compilation if unavailable.
        if (!caps.ubershader && !texpack_bank)
            for (auto &item : known)
                if (item.program == shader_bank->rasterizer && item.hash &&
                    item.program->get_pipeline(item.hash).pipeline == VK_NULL_HANDLE)
                {
                    cbef_early_key.store(item.hash, std::memory_order_release);
                    LOGI("paraLLEl-RDP early: general queued %016llx\n", (unsigned long long)item.hash);
                    pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
                    pipeline_worker->push(std::move(item));
                    break;
                }
        // N64_RDP_EARLY=2 (2026-12-17, RP5 cold-start design 2): the other known pipelines and every learned record
        // go to N64_RDP_EARLY_THREADS (2) helper threads at nice 5, no wait; after that list the helpers take the
        // worker's demand requests beside it for N64_RDP_EARLY_HELP_MS (15000) from load. MM cold 2x on the 865: the
        // known pipelines still compiled synchronously at first use (~140 ms in the first gameplay gap) and the first
        // demand variants queued behind each other on the one worker (83 ms intervals on the general shader).
        static const int early_level = [] { const char *e = getenv("N64_RDP_EARLY"); return e ? atoi(e) : 1; }();
        if (early_level >= 2 && mode[0] == '0' && !caps.ubershader && !texpack_bank && !caps.force_sync)
        {
            const uint64_t general = cbef_early_key.load(std::memory_order_acquire);
            auto job = std::make_shared<PrebuildJob>();
            for (auto &item : known)
                if (item.hash && item.hash != general && item.program->get_pipeline(item.hash).pipeline == VK_NULL_HANDLE)
                    job->list.push_back(std::move(item));
            job->num_known = unsigned(job->list.size());
            for (size_t i = 0; i < count; ++i)
            {
                Vulkan::DeferredPipelineCompile item;
                if (!resolve_record(records[i], item) || item.hash == general ||
                    program_unused_this_run(item.program) ||
                    item.program->get_pipeline(item.hash).pipeline != VK_NULL_HANDLE)
                    continue;
                if (item.program == shader_bank->rasterizer && item.potential_static_state.spec_constant_mask == 0xff &&
                    !raster_at_scale(item.potential_static_state.spec_constants))
                    continue;
                job->list.push_back(std::move(item));
            }
            num_background = unsigned(job->list.size());
            static const unsigned threads = [] {
                const char *e = getenv("N64_RDP_EARLY_THREADS");
                return joey_one_compile::on() ? 1u : e ? std::min(unsigned(strtoul(e, nullptr, 0)), 4u) : 2u;
            }();
            static const long help_ms = [] {
                const char *e = getenv("N64_RDP_EARLY_HELP_MS");
                return e ? strtol(e, nullptr, 0) : 15000L;
            }();
            LOGI("paraLLEl-RDP early: %u known and %u learned on %u helper threads, helping demand for %ld ms\n",
                 job->num_known, unsigned(job->list.size()) - job->num_known, threads, help_ms);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(help_ms);
            PipelineExecutor exec = { device, &pipelines_done, &pipeline_worker_stop, nullptr, nullptr, nullptr, nullptr };
            auto *worker = pipeline_worker.get();
            for (unsigned t = 0; t < threads; t++)
            {
                prebuild_threads.emplace_back([job, exec, worker, deadline]() {
                    joey_name_thread("j64-rdp-early");
#if defined(__linux__) || defined(__ANDROID__)
                    setpriority(PRIO_PROCESS, 0, 5);
#endif
                    const auto t0 = std::chrono::steady_clock::now();
                    unsigned built = 0;
                    for (;;)
                    {
                        unsigned i = job->next.fetch_add(1, std::memory_order_relaxed);
                        if (i >= job->list.size() || exec.stop->load(std::memory_order_acquire))
                            break;
                        exec.perform_work(job->list[i]);
                        built++;
                    }
                    const long list_ms = long(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count());
                    unsigned helped = 0;
                    auto stop = [&]() {
                        return exec.stop->load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= deadline;
                    };
                    while (!stop())
                    {
                        helped += worker->help(stop);
                        std::this_thread::sleep_for(std::chrono::milliseconds(4));
                    }
                    LOGI("paraLLEl-RDP early: helper built %u of the list in %ld ms, then %u demand requests\n",
                         built, list_ms, helped);
                });
            }
            return;
        }
        if (early_learned && !caps.ubershader && !texpack_bank && !caps.force_sync)
        {
            // Same worker, bounded prefix of the local game's previously built variants.
            // Retain normal demand scheduling and fallback for late or rejected variants.
            for (size_t i = 0; i < count && num_background < early_keys; ++i)
            {
                Vulkan::DeferredPipelineCompile item;
                if (!device->resolve_pipeline_record(records[i], item) ||
                    item.program != shader_bank->rasterizer ||
                    item.potential_static_state.spec_constant_mask != 0xff ||
                    !raster_at_scale(item.potential_static_state.spec_constants) ||
                    item.program->get_pipeline(item.hash).pipeline != VK_NULL_HANDLE)
                    continue;
                LOGI("paraLLEl-RDP early: learned queued %016llx from %u\n", (unsigned long long)item.hash, unsigned(i));
                pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
                pipeline_worker->push(std::move(item));
                ++num_background;
            }
        }
        return;
    }
	if (!known.empty())
		LOGI("paraLLEl-RDP: %u known pipelines to build at load.\n", unsigned(known.size()));
	find_generals(known);

	// EXPERIMENT: N64_RDP_PREBUILD_THREADS=<n> (n >= 2) builds the list on n threads of its own instead of on
	// the worker; the worker keeps taking the draws' own requests and skips whatever is built already.
	std::shared_ptr<PrebuildJob> job;
	if (const char *env = getenv("N64_RDP_PREBUILD_THREADS"))
		if (strtoul(env, nullptr, 0) >= 2)
			job = std::make_shared<PrebuildJob>();

	{
		// Which they are, by Granite's hash (as "Stalled compile" names them), to match a stall in play to the list.
		std::string names;
		char one[24];
		for (auto &compile : known)
		{
			snprintf(one, sizeof(one), " %016llx", (unsigned long long)compile.hash);
			names += one;
		}
		if (!names.empty())
			LOGI("paraLLEl-RDP: known pipelines:%s\n", names.c_str());
	}

	for (auto &compile : known)
	{
		if (job)
		{
			job->list.push_back(std::move(compile));
			job->num_urgent++;
		}
		else
		{
			pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
			pipeline_worker->push(std::move(compile));
		}
		num_urgent++;
	}
	pipelines_known_target = pipelines_pushed.load(std::memory_order_relaxed);
	if (job)
		job->num_known = job->num_urgent;

	for (size_t i = 0; i < count; i++)
	{
		Vulkan::DeferredPipelineCompile compile;
		// Skip what this run no longer has, or has built already.
		if (!resolve_record(records[i], compile) ||
		    program_unused_this_run(compile.program) ||
		    compile.program->get_pipeline(compile.hash).pipeline != VK_NULL_HANDLE)
			continue;

		// The rasterizer's specialised variants: a draw that misses one runs on the
		// ubershader meanwhile and asks the worker for it, which finds it built by
		// then (the worker takes its work in order).
		bool has_fallback = false;
#ifndef PARALLEL_RDP_SHADER_DIR
		has_fallback = !caps.force_sync && compile.program == shader_bank->rasterizer &&
		               compile.potential_static_state.spec_constant_mask == 0xff;
#endif
		if (has_fallback)
			background.push_back(std::move(compile));
		else if (job)
		{
			job->list.push_back(std::move(compile));
			job->num_urgent++;
			num_urgent++;
		}
		else
		{
			pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
			pipeline_worker->push(std::move(compile));
			num_urgent++;
		}
	}

	if (job)
	{
		// Urgent entries first in the list, then the background ones; each thread takes the next entry.
		for (auto &compile : background)
		{
			job->list.push_back(std::move(compile));
			num_background++;
		}
		unsigned threads = unsigned(strtoul(getenv("N64_RDP_PREBUILD_THREADS"), nullptr, 0));
		PipelineExecutor exec = { device, &pipelines_done, &pipeline_worker_stop, nullptr, nullptr, nullptr, nullptr };
		for (unsigned t = 0; t < threads; t++)
		{
			prebuild_threads.emplace_back([job, exec]() {
				joey_name_thread("j64-rdp-prebld");
				for (;;)
				{
					unsigned i = job->next.fetch_add(1, std::memory_order_relaxed);
					if (i >= job->list.size() || exec.stop->load(std::memory_order_acquire))
						break;
					if (i >= job->num_urgent)
						compile_thread_idle("a pre-build thread");
					exec.perform_work(job->list[i]);
					if (i < job->num_urgent)
					{
						std::lock_guard<std::mutex> holder{job->lock};
						if (i < job->num_known)
							job->known_done++;
						job->urgent_done++;
						job->cond.notify_all();
					}
				}
			});
		}
		prebuild_job = std::move(job);
		return;
	}

	// The worker is first in, first out: once it has done this many items,
	// the urgent ones are built.
	pipelines_ahead_target = pipelines_pushed.load(std::memory_order_relaxed);

	for (auto &compile : background)
	{
		pipelines_pushed.fetch_add(1, std::memory_order_relaxed);
		pipeline_worker->push(std::move(compile));
		num_background++;
	}
}

// Joey64 (2026-12-06): how long launch waits for the urgent list, N64_AHEAD_WAIT_MS (default 1000; 0 = no limit, as
// before). From the pipeline cache the urgent list takes 3-36 ms (short lists, Pocket Block and RG 476H); with a cold
// cache (an app or driver update, a cleared cache) it compiled for 3.6 s (RG 476H) to 14.6 s (Pocket Block, Banjo 2x,
// 98 urgent of a 1931-entry list kept across every game played) before the first frame. Past the limit the game starts:
// the rest of the urgent list keeps building on the worker, in order, and a draw that needs one of them first builds it
// itself (what N64_RDP_PREBUILD=0 did: Banjo cold 2x started 14 s sooner for 3 s of such builds).
static std::chrono::milliseconds ahead_wait_limit()
{
	static const long ms = [] {
		const char *e = getenv("N64_AHEAD_WAIT_MS");
		return e ? strtol(e, nullptr, 0) : 1000L;
	}();
	return std::chrono::milliseconds(ms > 0 ? ms : 0);
}

// Joey64 (2026-12-19, launch handoff): the warm-up's progress, built (bits 0-31) and queued (32-63), for the :warm
// process to publish so a game start can wait for it on Preparing graphics instead of killing it. 0 until it waits.
static std::atomic<uint64_t> joey_warm_progress{0};
extern "C" __attribute__((visibility("default"))) uint64_t joey64_rdp_warm_progress()
{
	return joey_warm_progress.load(std::memory_order_relaxed);
}

// joey64_rdp_warm_stop(): a game start that won't wait for all of it asks the warm-up to stop early: builds in flight
// finish, queued ones are skipped (the worker's teardown flag), and rdp.cpp saves what was built (rc 3).
static std::atomic<bool> joey_warm_stop_asked{false};
static std::atomic<bool> joey_warm_saved{false};
static std::atomic<bool> joey_warm_stopped{false};
// Joey64 (CX-1219-039): set by rdp.cpp once the boundary checkpoint (everything before the snap programs) is on disk.
std::atomic<bool> joey_warm_ckpt_ready{false};
extern "C" __attribute__((visibility("default"))) void joey64_rdp_warm_stop()
{
	joey_warm_stop_asked.store(true, std::memory_order_release);
	// In the snap phase the checkpoint is the save: answered at once (bit 63), so the :warm process can end now. The
	// thread running the warm-up looked at the ask only after setting up the snap builds, 0.7-1 s on the Odin 3's
	// system driver (cvt/c8t/tr2: 1110-1317 ms waits at the phase boundary, checkpoint writes 3-6 ms).
	if (joey_warm_ckpt_ready.load(std::memory_order_acquire))
	{
		joey_warm_saved.store(true, std::memory_order_release);
		joey_warm_progress.fetch_or(1ull << 63, std::memory_order_acq_rel);
	}
}
bool joey_warm_stop_was_asked()
{
	return joey_warm_stop_asked.load(std::memory_order_acquire);
}
bool joey_warm_was_stopped()
{
	return joey_warm_stopped.load(std::memory_order_acquire);
}
// Set by rdp.cpp's warm-up: saves the driver's pipeline cache as it is now (builds still in flight are left out). Called
// on the stop ask, so the :warm process can end at once with what was built (the long builds in flight, the general
// rasterizer variants on Mali, held an ask 3 s and more: the process was then killed and nothing kept, h2m).
std::function<bool()> joey_warm_checkpoint;

// Joey64 (2026-12-17): the warm-up without a game (rdp.cpp joey64_rdp_warmup) builds the known pipelines and a list
// into the driver's pipeline cache, then waits here for all of them, [helpers] threads taking builds beside the worker.
unsigned Renderer::wait_all_pipelines(unsigned helpers)
{
	if (!pipeline_worker)
		return 0;
	std::atomic_bool helping{true};
	std::vector<std::thread> threads;
	if (joey_one_compile::on())
		helpers = 0;
	for (unsigned i = 0; i < helpers; i++)
		threads.emplace_back([this, &helping]() {
			joey_name_thread("j64-rdp-warm");
			pipeline_worker->help([this, &helping]() {
				return !helping.load(std::memory_order_acquire) || pipeline_worker_stop.load(std::memory_order_acquire);
			});
		});
	auto all_done = [this]() {
		return pipelines_done.load(std::memory_order_acquire) >= pipelines_pushed.load(std::memory_order_acquire);
	};
	auto publish = [this]() {
		// bit 63: the stop ask's checkpoint is saved (the process may end now)
		joey_warm_progress.store(uint64_t(pipelines_done.load(std::memory_order_acquire)) |
		                         (uint64_t((pipelines_pushed.load(std::memory_order_acquire) + joey_warm_more.load(std::memory_order_relaxed)) & 0x7fffffffu) << 32) |
		                         (joey_warm_saved.load(std::memory_order_acquire) ? (1ull << 63) : 0ull), std::memory_order_relaxed);
	};
	auto stop_if_asked = [this]() {
		if (joey_warm_stop_asked.load(std::memory_order_acquire) && !joey_warm_stopped.load(std::memory_order_relaxed))
		{
			joey_warm_stopped.store(true, std::memory_order_release);
			pipeline_worker_stop.store(true, std::memory_order_release);
			LOGI("paraLLEl-RDP: warm-up asked to stop at %u of %u: the rest are skipped, the cache saved as it is.\n",
			     pipelines_done.load(std::memory_order_acquire), pipelines_pushed.load(std::memory_order_acquire));
			if (joey_warm_checkpoint && joey_warm_checkpoint())
				joey_warm_saved.store(true, std::memory_order_release);
		}
	};
	publish();
	stop_if_asked();
	while (!pipeline_worker->wait_for(std::chrono::milliseconds(25), all_done))
	{
		publish();
		stop_if_asked();
	}
	publish();
	helping.store(false, std::memory_order_release);
	for (auto &t : threads)
		t.join();
	return pipelines_done.load(std::memory_order_acquire);
}

// The urgent list is done. The worker takes the queue in order and the helpers of [wait_generals] take urgent ones only,
// so the count says so once no helper is at one: until then the worker may be at background ones already.
bool Renderer::urgent_done() const
{
	return generals_helpers.load(std::memory_order_acquire) == 0 &&
	       pipelines_done.load(std::memory_order_acquire) >= pipelines_ahead_target;
}

void Renderer::wait_generals()
{
	const unsigned total = unsigned(generals.size());
	if (!total || !pipeline_worker)
		return;
	const auto t0 = std::chrono::steady_clock::now();
	const auto limit = std::chrono::milliseconds(generals_wait_ms());
	// From a warm cache the worker has them in well under this: no threads then.
	auto built = [this, total]() { return generals_built() >= total; };
	if (!pipeline_worker->wait_for(std::chrono::milliseconds(20), built))
	{
		auto helping = std::make_shared<std::atomic_bool>(true);
		const unsigned cores = std::thread::hardware_concurrency();
		const unsigned threads = joey_one_compile::on() || cores < 2 ? 0u : std::min(std::min(total, cores) - 1, 3u);
		auto *worker = pipeline_worker.get();
		// The background ones, pushed last, stay the worker's: one of them done must not count as an urgent one.
		const size_t background = pipelines_pushed.load(std::memory_order_relaxed) - pipelines_ahead_target;
		generals_helpers.store(threads, std::memory_order_release);
		for (unsigned i = 0; i < threads; i++)
			prebuild_threads.emplace_back([this, worker, helping, background]() {
				joey_name_thread("j64-rdp-prep");
				worker->help([this, &helping]() {
					return !helping->load(std::memory_order_acquire) || pipeline_worker_stop.load(std::memory_order_acquire);
				}, background);
				generals_helpers.fetch_sub(1, std::memory_order_acq_rel);
			});
		joey_prep_skip.store(false, std::memory_order_relaxed);
		bool shown = false, over = false;
		while (!over && !joey_prep_skip.load(std::memory_order_acquire))
		{
			// One the driver refuses never shows up as built: with every urgent one done the wait ends too.
			over = pipeline_worker->wait_for(std::chrono::milliseconds(50), [&]() { return built() || urgent_done(); });
			const auto waited = std::chrono::steady_clock::now() - t0;
			// A long one (over 2 s) reports itself as the Preparing graphics wait does, so the app can say so.
			if (!over && waited >= std::chrono::seconds(2))
			{
				joey_prep_total.store(total, std::memory_order_relaxed);
				joey_prep_done.store(generals_built(), std::memory_order_relaxed);
				if (!shown)
					joey_prep_state.store(2, std::memory_order_release);
				shown = true;
			}
			if (waited >= limit)
				break;
		}
		helping->store(false, std::memory_order_release);
		if (shown)
		{
			joey_prep_done.store(generals_built(), std::memory_order_relaxed);
			joey_prep_state.store(0, std::memory_order_release);
		}
		LOGI("paraLLEl-RDP: waited %ld ms for the general rasterizers: %u of %u built, %u threads beside the worker.\n",
		     long(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()),
		     generals_built(), total, threads);
	}
	generals.clear();
}

void Renderer::wait_pipelines_ahead()
{
    if (cbef_general_only)
        return;
	if (!pipeline_worker)
		return;
	static const bool prepare = [] { const char *e = getenv("N64_RDP_PREPARE"); return e && e[0] == '1'; }();
	if (prepare && !prebuild_job)
	{
		// Everything pushed so far: the known pipelines, this game's list and its background part.
		const unsigned target = pipelines_pushed.load(std::memory_order_relaxed);
		if (pipelines_done.load(std::memory_order_acquire) < target)
		{
			joey_prep_skip.store(false, std::memory_order_relaxed);
			joey_prep_compiles.store(0, std::memory_order_relaxed);
			joey_prep_total.store(target, std::memory_order_relaxed);
			joey_prep_done.store(pipelines_done.load(std::memory_order_acquire), std::memory_order_relaxed);
			joey_prep_state.store(1, std::memory_order_release);
			const auto t0 = std::chrono::steady_clock::now();
			// Joey64 (2026-12-08): more threads take the list's builds beside the worker while the game waits for them (it
			// does nothing else then): every other core, up to 3 (RG353P, GoldenEye after an update: 106 s with the worker
			// alone, 35 s with 3 more, 40 s with 2). N64_RDP_PREPARE_THREADS=<n> sets the number (0 = none). They run at
			// nice 5 so the window keeps a core, stop when the wait ends or Skip is pressed (after the build in hand) and
			// are joined at teardown with the pre-build threads.
			static const unsigned prep_threads = [] {
				if (joey_one_compile::on())
					return 0u;
				if (const char *e = getenv("N64_RDP_PREPARE_THREADS"))
					return std::min(unsigned(strtoul(e, nullptr, 0)), 7u);
				const unsigned cores = std::thread::hardware_concurrency();
				return cores > 1 ? std::min(cores - 1, 3u) : 0u;
			}();
			if (prep_threads)
			{
				joey_prep_helped.store(0, std::memory_order_relaxed);
				joey_prep_helping.store(true, std::memory_order_release);
				for (unsigned i = 0; i < prep_threads; i++)
				{
					prebuild_threads.emplace_back([this]() {
						joey_name_thread("j64-rdp-prep");
#if defined(__linux__) || defined(__ANDROID__)
						setpriority(PRIO_PROCESS, 0, 5);
#endif
						const unsigned n = pipeline_worker->help([this]() {
							return !joey_prep_helping.load(std::memory_order_acquire) ||
							       joey_prep_skip.load(std::memory_order_acquire) ||
							       pipeline_worker_stop.load(std::memory_order_acquire);
						});
						joey_prep_helped.fetch_add(n, std::memory_order_relaxed);
					});
				}
				LOGI("paraLLEl-RDP: preparing with %u more threads beside the worker (nice 5).\n", prep_threads);
			}
			auto finished = [this, target]() {
				return pipelines_done.load(std::memory_order_acquire) >= target || joey_prep_skip.load(std::memory_order_acquire);
			};
			// Woken after each build, and every 100 ms for the progress and a Skip; the cache saved every 3 s and the
			// progress logged every 5 s.
			auto last_tick = t0, last_log = t0;
			unsigned joey_seen_done = pipelines_done.load(std::memory_order_acquire);
			auto joey_seen_at = t0;
			while (!pipeline_worker->wait_for(std::chrono::milliseconds(100), finished))
			{
				const unsigned now_done = pipelines_done.load(std::memory_order_acquire);
				joey_prep_done.store(now_done, std::memory_order_relaxed);
				const auto now = std::chrono::steady_clock::now();
				// Joey64 (2026-12-08): no build finished for 150 ms = a real compile is going on: the window shows now, not when
				// that compile ends (the general rasterizer, built first, takes ~6 s on the RG353P: the screen stayed black).
				if (now_done != joey_seen_done)
				{
					joey_seen_done = now_done;
					joey_seen_at = now;
				}
				else if (now - joey_seen_at >= std::chrono::milliseconds(150))
				{
					int waiting = 1;
					joey_prep_state.compare_exchange_strong(waiting, 2, std::memory_order_acq_rel);
				}
				if (joey_prepare_tick && now - last_tick >= std::chrono::seconds(3))
				{
					last_tick = now;
					joey_prepare_tick();
				}
				if (now - last_log >= std::chrono::seconds(5))
				{
					last_log = now;
					LOGI("paraLLEl-RDP: preparing, %u of %u pipelines after %ld ms, %u real compiles.\n", now_done, target,
					     long(std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count()),
					     joey_prep_compiles.load(std::memory_order_relaxed));
				}
			}
			if (joey_prepare_tick)
				joey_prepare_tick();
			if (prep_threads)
			{
				joey_prep_helping.store(false, std::memory_order_release);
				LOGI("paraLLEl-RDP: preparing: %u of the builds made by the %u more threads (so far).\n",
				     joey_prep_helped.load(std::memory_order_relaxed), prep_threads);
			}
			const unsigned done = pipelines_done.load(std::memory_order_acquire);
			joey_prep_done.store(done, std::memory_order_relaxed);
			joey_prep_state.store(0, std::memory_order_release);
			const long ms = long(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
			LOGI("paraLLEl-RDP: prepared %u of %u pipelines before the first frame in %ld ms, %u real compiles%s.\n",
			     std::min(done, target), target, ms, joey_prep_compiles.load(std::memory_order_relaxed),
			     done < target ? " (skipped: the rest build while the game runs)" : "");
		}
		pipeline_worker_may_idle.store(true, std::memory_order_release);
		return;
	}
	const auto wait_from = std::chrono::steady_clock::now();
	if (!prebuild_job)
		wait_generals();
	const bool bounded = ahead_wait_limit().count() > 0;
	// The time the general ones took counts for the rest's limit.
	const auto limit = std::max(std::chrono::milliseconds(0), ahead_wait_limit() -
	                            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wait_from));
	static const bool known_first = [] { const char *e = getenv("N64_KNOWN_FIRST"); return e && e[0] == '1'; }();
	if (prebuild_job)
	{
		// Wait for the job threads to build the urgent entries (the worker may get to some first; either is fine).
		auto job = prebuild_job;
		std::unique_lock<std::mutex> holder{job->lock};
		auto done = [&]() { return job->urgent_done >= job->num_urgent; };
		// As below: the known ones in full first (on the job's threads, in parallel).
		if (bounded && known_first && job->num_known)
		{
			const auto t0 = std::chrono::steady_clock::now();
			job->cond.wait(holder, [&]() { return job->known_done >= job->num_known; });
			const long ms = long(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
			if (ms >= 100)
				LOGI("paraLLEl-RDP: the %u known pipelines took %ld ms before the limit started.\n", job->num_known, ms);
		}
		if (!bounded)
			job->cond.wait(holder, done);
		else if (!job->cond.wait_for(holder, limit, done))
			LOGI("paraLLEl-RDP: stopped waiting for the urgent pipelines after %ld ms: %u of %u built, the rest build while the game runs.\n",
			     long(limit.count()), job->urgent_done, job->num_urgent);
		pipeline_worker_may_idle.store(true, std::memory_order_release);
		return;
	}
	const unsigned target = pipelines_ahead_target;
	auto done = [this]() { return urgent_done(); };
	// In steps: a helper's end wakes nobody.
	auto wait_done = [&](std::chrono::milliseconds most) {
		const auto until = std::chrono::steady_clock::now() + most;
		while (!pipeline_worker->wait_for(std::chrono::milliseconds(5), done))
			if (bounded && std::chrono::steady_clock::now() >= until)
				return false;
		return true;
	};
	// Joey64 (2026-12-07): the known pipelines (pushed first) are waited for in full before the limit starts: every
	// draw needs them, so one not built yet is compiled by the draw itself. Pocket Block Banjo cold 2x with the 1 s
	// limit: first frame at 1.5 s, then one 2.4 s stall in play compiling compute 07455c268d0ed781 (gb2h-h1def).
	// Measured (h2/h3, Pocket Block): the 30 known take 7.2 s on the worker (5.8 s on 4 pre-build threads), so the first
	// frame came at 7-9 s instead of 1.5-2 s for 2.4-2.7 s less stalling: off by default, N64_KNOWN_FIRST=1 turns it on.
	if (bounded && known_first && pipelines_known_target)
	{
		const unsigned known = pipelines_known_target;
		const auto t0 = std::chrono::steady_clock::now();
		pipeline_worker->wait([this, known]() { return pipelines_done.load(std::memory_order_acquire) >= known; });
		const long ms = long(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
		if (ms >= 100)
			LOGI("paraLLEl-RDP: the %u known pipelines took %ld ms before the limit started.\n", known, ms);
	}
	if (!wait_done(limit))
		LOGI("paraLLEl-RDP: stopped waiting for the urgent pipelines after %ld ms: %u of %u built, the rest build while the game runs.\n",
		     long(limit.count()), pipelines_done.load(std::memory_order_acquire), target);
	pipeline_worker_may_idle.store(true, std::memory_order_release);
}
}
