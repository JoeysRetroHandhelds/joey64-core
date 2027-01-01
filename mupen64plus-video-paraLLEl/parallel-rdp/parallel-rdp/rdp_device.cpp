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

#include "rdp_device.hpp"
#include "pack_start.hpp"
#include "joey_gpu_note.hpp"
#include "rdp_window.hpp"
#include "rdp_common.hpp"
#include <chrono>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <stdlib.h>
#include <mutex>
#include <vector>
#include <sched.h>

#ifdef __SSE2__
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifndef PARALLEL_RDP_SHADER_DIR
#include "shaders/slangmosh.hpp"
#include "shaders/slangmosh_texpack.hpp"
#include "../../joey/zstd/zstd.h"
#include "sample_bank.hpp"
#endif

using namespace Vulkan;

#define STATE_MASK(flag, cond, mask) do { \
    (flag) &= ~(mask); \
    if (cond) (flag) |= (mask); \
} while(0)

// arMLEt (mupen64plus-rsp-armlet/src/hle/f3d.c): 0 with automatic widescreen off. Weak: arm64 only.
extern "C" __attribute__((weak)) int joey64_wide_shape(void);

namespace RDP
{
CommandProcessor::CommandProcessor(Vulkan::Device &device_, void *rdram_ptr,
                                   size_t rdram_offset_, size_t rdram_size_, size_t hidden_rdram_size,
                                   CommandProcessorFlags flags_)
	: device(device_), rdram_offset(rdram_offset_), rdram_size(rdram_size_), flags(flags_), renderer(*this),
#ifdef PARALLEL_RDP_SHADER_DIR
	  timeline_worker(Granite::Global::create_thread_context(), FenceExecutor{&device, &thread_timeline_value, &thread_landed_draws, (flags_ & COMMAND_PROCESSOR_FLAG_SECOND_BIT) == 0})
#else
	  timeline_worker(FenceExecutor{&device, &thread_timeline_value, &thread_landed_draws, (flags_ & COMMAND_PROCESSOR_FLAG_SECOND_BIT) == 0})
#endif
{
	BufferCreateInfo info = {};
	info.size = rdram_size;
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	info.domain = BufferDomain::CachedCoherentHostPreferCached;
	info.misc = BUFFER_MISC_ZERO_INITIALIZE_BIT;

	if (const char *env = getenv("PARALLEL_RDP_DUMP_PATH"))
	{
		dump_writer.reset(new RDPDumpWriter);
		if (!dump_writer->init(env, rdram_size, hidden_rdram_size))
		{
			LOGE("Failed to init RDP dump: %s.\n", env);
			dump_writer.reset();
		}
		else
		{
			LOGI("Dumping RDP commands to: %s.\n", env);
			flags |= COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_HIDDEN_RDRAM_BIT;
		}
	}

	if (rdram_ptr)
	{
		bool allow_memory_host = (flags & COMMAND_PROCESSOR_FLAG_NO_HOST_IMPORT_BIT) == 0;

		if (allow_memory_host && device.get_device_features().supports_external_memory_host)
		{
			size_t import_size = rdram_size + rdram_offset;
			size_t align = device.get_device_features().host_memory_properties.minImportedHostPointerAlignment;
			import_size = (import_size + align - 1) & ~(align - 1);
			info.size = import_size;
			rdram = device.create_imported_host_buffer(info, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, rdram_ptr);
			if (!rdram)
				LOGE("Failed to allocate RDRAM with VK_EXT_external_memory_host.\n");
		}

		if (!rdram)
		{
			LOGW("VK_EXT_external_memory_host not supported or failed, falling back to a slower path.\n");
			is_host_coherent = false;
			rdram_offset = 0;
			host_rdram = static_cast<uint8_t *>(rdram_ptr) + rdram_offset_;

			BufferCreateInfo device_rdram = {};
			device_rdram.size = rdram_size * 2; // Need twice the memory amount so we can also store a writemask.
			device_rdram.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT |
			                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
			                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

			if (device.get_gpu_properties().deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
				device_rdram.domain = BufferDomain::CachedCoherentHostPreferCached;
			else
				device_rdram.domain = BufferDomain::Device;

			device_rdram.misc = BUFFER_MISC_ZERO_INITIALIZE_BIT;
			rdram = device.create_buffer(device_rdram);
		}
	}
	else
		rdram = device.create_buffer(info);

	if (!rdram)
		LOGE("Failed to allocate RDRAM.\n");

	// Without 8-bit SSBO access the shaders keep hidden RDRAM as one 16-bit
	// element per entry, so neighbouring pixels never share a word.
	// vk12_features, not storage_8bit_features: on a Vulkan 1.2+ device the context fills only vk12_features (on 1.1
	// it copies the KHR struct into it), so the KHR struct read 0 there and every 1.2+ GPU took the fallback (release
	// audit 2026-11-22, Odin 2 Portal Turnip: "8-bit storage for SSBOs is not used"). init_caps reads the same field.
	no_storage_8bit = !device.get_device_features().vk12_features.storageBuffer8BitAccess;
	if (const char *env = getenv("PARALLEL_RDP_NO_STORAGE_8BIT"))
	{
		no_storage_8bit = strtol(env, nullptr, 0) > 0;
		LOGI("Overriding no 8-bit storage = %d.\n", int(no_storage_8bit));
	}

	// Without 16-bit SSBO access either (Adreno 610-640), one 32-bit element.
	no_storage_16bit = !device.get_device_features().vk11_features.storageBuffer16BitAccess;
	if (const char *env = getenv("PARALLEL_RDP_NO_STORAGE_16BIT"))
	{
		no_storage_16bit = strtol(env, nullptr, 0) > 0;
		LOGI("Overriding no 16-bit storage = %d.\n", int(no_storage_16bit));
	}
	if (no_storage_16bit)
		no_storage_8bit = true;

	info.size = hidden_rdram_size * (no_storage_16bit ? 4 : no_storage_8bit ? 2 : 1);
	// Should be CachedHost, but seeing some insane bug on incoherent Arm systems for time being,
	// so just forcing coherent memory here for now. Not sure what is going on.
	info.domain = (flags & COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_HIDDEN_RDRAM_BIT) != 0 ?
	              BufferDomain::CachedCoherentHostPreferCoherent : BufferDomain::Device;
	info.misc = 0;
	hidden_rdram = device.create_buffer(info);

	info.size = 0x1000;
	info.domain = (flags & COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_TMEM_BIT) != 0 ?
	              BufferDomain::CachedCoherentHostPreferCoherent : BufferDomain::Device;
	if (Renderer::texel_data_wanted())
		info.usage |= VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
	tmem = device.create_buffer(info);

	clear_hidden_rdram();
	clear_tmem();
	init_renderer();

	if (const char *env = getenv("PARALLEL_RDP_BENCH"))
	{
		measure_stall_time = strtol(env, nullptr, 0) > 0;
		if (measure_stall_time)
			LOGI("Will measure stall timings.\n");
	}

	if (const char *env = getenv("PARALLEL_RDP_SINGLE_THREADED_COMMAND"))
	{
		single_threaded_processing = strtol(env, nullptr, 0) > 0;
		if (single_threaded_processing)
			LOGI("Will use single threaded command processing.\n");
	}

	if (!single_threaded_processing)
	{
		ring.init(
#ifdef PARALLEL_RDP_SHADER_DIR
				Granite::Global::create_thread_context(),
#endif
				this, 4 * 1024);
	}
	// The app turns lazy waking off on non-Adreno GPUs (N64_RDP_RING_LAZY=0); log what this run got.
	if (const char *env = getenv("N64_RDP_RING_LAZY"))
		LOGI("Command ring: lazy waking %s (N64_RDP_RING_LAZY=%s)%s.\n", env[0] == '0' ? "off" : "on", env,
		     single_threaded_processing ? ", unused: single threaded" : "");
	else
		LOGI("Command ring: lazy waking on (default)%s.\n", single_threaded_processing ? ", unused: single threaded" : "");

	if (const char *env = getenv("PARALLEL_RDP_BENCH"))
		timestamp = strtol(env, nullptr, 0) > 0;
}

CommandProcessor::CommandProcessor(CommandProcessor &running, CommandProcessorFlags flags_)
	: device(running.device), rdram_offset(running.rdram_offset), rdram_size(running.rdram_size), flags(flags_), renderer(*this),
#ifdef PARALLEL_RDP_SHADER_DIR
	  timeline_worker(Granite::Global::create_thread_context(), FenceExecutor{&device, &thread_timeline_value, &thread_landed_draws, false}, false)
#else
	  timeline_worker(FenceExecutor{&device, &thread_timeline_value, &thread_landed_draws, false}, false)
#endif
{
	shaders_only = single_threaded_processing = true;
	rdram = running.rdram;
	hidden_rdram = running.hidden_rdram;
	tmem = running.tmem;
	host_rdram = running.host_rdram;
	is_host_coherent = running.is_host_coherent;
	no_storage_8bit = running.no_storage_8bit;
	no_storage_16bit = running.no_storage_16bit;
	init_renderer();
}

// SwitchWait, before listing pipelines. Resolve against the new scale (including
// the arbitrary-scale bank), without allocating or retaining any pack storage.
bool CommandProcessor::match_pack_programs(bool image)
{
#ifdef PARALLEL_RDP_SHADER_DIR
	(void)image;
	return false;
#else
	if (!shaders_only || !is_supported || texpack_bank)
		return false;
	Vulkan::ResourceLayout layout;
	BankDevice bank_device{device, renderer.sample_major(), renderer.get_upscale().any()};
	texpack_bank.reset(new TexpackShaderBank(bank_device, layout, [&](const char *name, const char *define) -> int {
		return renderer.resolve_shader_define(name, define);
	}));
	renderer.set_texpack(texpack_bank.get(), {}, {}, image);
	LOGI("SwitchWait: pack programs (%s).\n", image ? "image" : "buffer");
	return true;
#endif
}

bool CommandProcessor::queue_shaders(uint32_t blends, unsigned &needed, unsigned &rest)
{
	needed = rest = 0;
	bool queued = false;
	if (is_supported)
	{
		vi.known_pipelines(renderer.joey_extra_known, renderer.get_upscale());
		queued = renderer.queue_shaders(blends, needed, rest);
	}
	rdram.reset();
	hidden_rdram.reset();
	tmem.reset();
	return queued;
}

CommandProcessor::~CommandProcessor()
{
	if (!shaders_only)
		idle();
}

void CommandProcessor::begin_frame_context()
{
	flush();
	drain_command_ring();
	device.next_frame_context();
	vi.begin_frame_context();
	renderer.build_first_draws();
	renderer.next_seen_frame();
}

void CommandProcessor::follow_frame_context()
{
	vi.begin_frame_context();
}

extern bool joey_known_extended;

void CommandProcessor::build_pipelines_ahead(const Vulkan::PipelineRecord *records, size_t count,
                                             unsigned &num_urgent, unsigned &num_background)
{
	num_urgent = 0;
	num_background = 0;
	if (!is_supported)
		return;
	// Joey64 (shader-prep 1221, idea 2): the import warm-up also builds the scan-out's pipelines (graphics, never
	// recorded); the renderer adds them to its known set.
	static const bool known_full = [] { const char *e = getenv("N64_KNOWN_FULL"); return e && e[0] == '1'; }();
	// Joey64 (shader-prep 1221, idea 2): game starts add the VI scan-out pipelines too (N64_VI_KNOWN_GAME=0: warm-up
	// only). Cold starts on the 735/740/830 compiled the VI graphics pipeline e9e0ecce (8-12 ms) in play every time.
	static const bool vi_in_game = [] { const char *e = getenv("N64_VI_KNOWN_GAME"); return !(e && e[0] == '0'); }();
	if (joey_known_extended || known_full || vi_in_game)
		vi.known_pipelines(renderer.joey_extra_known, renderer.get_upscale());
	renderer.build_pipelines_ahead(records, count, num_urgent, num_background);
	// The warm-up waits for every build itself (wait_all_pipelines, with its helper threads); a launch's bounded wait
	// before that left the worker building alone for 1 s in each of its two phases. N64_WARM_AHEAD_WAIT=1: as before.
	static const bool warm_waits = [] { const char *e = getenv("N64_WARM_AHEAD_WAIT"); return e && e[0] == '1'; }();
	if (!joey_known_extended || warm_waits)
		renderer.wait_pipelines_ahead();
}

unsigned CommandProcessor::wait_all_pipelines(unsigned helpers)
{
	return is_supported ? renderer.wait_all_pipelines(helpers) : 0;
}

void CommandProcessor::build_generals_ahead()
{
	if (is_supported && renderer.build_generals_ahead())
		renderer.wait_pipelines_ahead();
}

void CommandProcessor::allow_idle_compiles()
{
	if (is_supported)
		renderer.allow_idle_compiles();
}

void CommandProcessor::init_renderer()
{
	if (!rdram)
	{
		is_supported = false;
		return;
	}

	renderer.set_device(&device);
	renderer.set_rdram(rdram.get(), host_rdram, rdram_offset, rdram_size, is_host_coherent);
	renderer.set_hidden_rdram(hidden_rdram.get());
	renderer.set_tmem(tmem.get());

	Upscale factor;
	if (flags & COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT)
		factor = Upscale(8);
	else if (flags & COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT)
		factor = Upscale(4);
	else if (flags & COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT)
		factor = Upscale(2);
	else if (flags & COMMAND_PROCESSOR_UPSCALING_FACTOR_MASK)
		factor = Upscale(unsigned(flags & COMMAND_PROCESSOR_UPSCALING_FACTOR_MASK) >> COMMAND_PROCESSOR_UPSCALING_FACTOR_SHIFT);

	factor.x = std::min(MaxUpscale, factor.x);
	factor.y = std::min(MaxUpscale, factor.y);
	if (factor.up())
		LOGI("Enabling upscaling: %u across, %u down.\n", factor.x, factor.y);

	RendererOptions opts;
	opts.upscaling = factor;
	opts.super_sampled_readback = (flags & COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_READ_BACK_BIT) != 0;
	opts.super_sampled_readback_dither = (flags & COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_DITHER_BIT) != 0;
	opts.no_storage_8bit = no_storage_8bit;
	opts.no_storage_16bit = no_storage_16bit;

	opts.shaders_only = shaders_only;
	is_supported = renderer.init_renderer(opts);
	if (shaders_only && !is_supported)
		return;

	vi.set_device(&device);
	vi.set_rdram(rdram.get(), rdram_offset, rdram_size);
	vi.set_hidden_rdram(hidden_rdram.get());
	vi.set_renderer(&renderer);

#ifndef PARALLEL_RDP_SHADER_DIR
	Vulkan::ResourceLayout layout;
	BankDevice bank_device{device, renderer.sample_major(), renderer.get_upscale().any()};
	shader_bank.reset(new ShaderBank(bank_device, layout, [&](const char *name, const char *define) -> int {
		if (strncmp(name, "vi_", 3) == 0)
			return vi.resolve_shader_define(name, define);
		else
			return renderer.resolve_shader_define(name, define);
	}));
	// Which GroupRasterizer matches the rasterizer in use (joey/any_scale.py's order).
	bool small_depth = false;
	int group = no_storage_16bit ? 3 : no_storage_8bit ? 2 : renderer.resolve_shader_define("rasterizer", "SMALL_TYPES");
	// Joey64 DEV N64_RDP_SMALL_ARITH=1 (2026-12-19): on a GPU without 8/16-bit
	// storage buffers (the NO_STORAGE_16BIT fallback) that has shaderInt8 and shaderInt16, the rasterizer and
	// depth_blend use 8/16-bit arithmetic over the same 32-bit buffers (joey/small_arith.inc), so the compiler can keep
	// the small values in half registers. Same bindings, so the bank's layouts are reused. Off unless set.
	{
		const char *e = getenv("N64_RDP_SMALL_ARITH");
		if (e && e[0] == '1')
		{
			auto &f = device.get_device_features();
			const bool ints = f.enabled_features.shaderInt16 && f.vk12_features.shaderInt8;
			if (!no_storage_16bit || !ints)
				LOGI("small arithmetic: not used (%s)\n", !no_storage_16bit ? "the GPU has 16-bit storage" : "no shaderInt8/16");
			else
			{
#include "../../joey/small_arith.inc"
				auto rl = shader_bank->rasterizer->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
				auto dl = shader_bank->depth_blend->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
				const bool sg = renderer.resolve_shader_define("depth_blend", "SUBGROUP") != 0;
				auto *r = bank_device.request_extra(AnyExtra::SmallRasterizer, sa_rasterizer_spirv, sizeof(sa_rasterizer_spirv), &rl);
				auto *d = sg ? bank_device.request_extra(AnyExtra::SmallDepthBlend1, sa_depth_blend_spirv_sg1, sizeof(sa_depth_blend_spirv_sg1), &dl)
				             : bank_device.request_extra(AnyExtra::SmallDepthBlend0, sa_depth_blend_spirv_sg0, sizeof(sa_depth_blend_spirv_sg0), &dl);
				if (r && d)
				{
					small_depth = true;
					group = 4;
					shader_bank->rasterizer = r;
					shader_bank->depth_blend = d;
				}
				LOGI("small arithmetic: rasterizer and depth_blend %s (subgroup %d)\n", r && d ? "on" : "failed, stock kept", int(sg));
			}
		}
	}
	// Joey64 DEV N64_RDP_NATIVE_BLEND=1-4: exact shortcuts for native RGBA5551 blending and CI8 rectangle strips on the
	// 32-bit storage fallback (joey/native_blend.inc). 1-3 swap the bank's programs for the whole game; 4 is 3 used only
	// by the passes and raster states that take a shortcut, every other one runs the bank's own programs.
	const char *nb = getenv("N64_RDP_NATIVE_BLEND");
	const int nb_mode = nb ? atoi(nb) : 0;
	Vulkan::Program *native_d = nullptr;
	if (nb_mode >= 1 && nb_mode <= 4 && !factor.up() && no_storage_16bit && no_storage_8bit)
	{
#include "../../joey/native_blend.inc"
		auto dl = shader_bank->depth_blend->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
		auto rl = shader_bank->rasterizer->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
		const bool sg = renderer.resolve_shader_define("depth_blend", "SUBGROUP") != 0;
		auto *d = sg ? device.request_program(nb_depth_blend_spirv_sg1, sizeof(nb_depth_blend_spirv_sg1), &dl)
		             : device.request_program(nb_depth_blend_spirv_sg0, sizeof(nb_depth_blend_spirv_sg0), &dl);
		auto *r = nb_mode >= 2 ? device.request_program(nb_rasterizer_spirv, sizeof(nb_rasterizer_spirv), &rl) : nullptr;
		if (d && (r || nb_mode == 1))
		{
			renderer.enable_native_blend();
			if (r)
				renderer.enable_native_strip(nb_mode >= 3);
			if (nb_mode == 4)
			{
				renderer.set_native_programs(r, d);
				native_d = d;
				device.tag_program(d, "joey.native_depth_blend");
				device.tag_program(r, "joey.native_rasterizer");
			}
			else
			{
				shader_bank->depth_blend = d;
				if (r)
					shader_bank->rasterizer = r;
			}
		}
		LOGI("native blend %s sg=%d mode %d\n", d ? "ready" : "failed", int(sg), nb_mode);
	}
	// Read setup data four words at a time and texture memory a halfword at a time.
	// The shader must match the output buffers, including the width of the coverage elements.
	if (Renderer::texel_data_wanted())
	{
		const auto &gpu = device.get_gpu_properties();
		const int model = gpu.vendorID == 0x5143 ? joey_adreno_model(gpu.deviceName) : 0;
		const char *setting = getenv("N64_RDP_TYPED16");
		const bool bundled = std::strstr(gpu.deviceName, "Turnip") &&
		                     std::strstr(device.get_device_features().vk12_props.driverInfo, "git-ours");
		const bool automatic = (factor.x == 4 && (model == 722 || model == 735)) ||
		                       (factor.x == 2 && model == 710);
		const bool trial = (factor.x == 4 && model == 740) || (factor.x == 2 && model == 650);
		const bool use16 = group == 2 && !factor.any() && bundled &&
		                   (setting && *setting ? *setting == '1' && (automatic || trial) : automatic);
		auto texel_layout = [&]() {
			auto tl = shader_bank->rasterizer->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
			tl.sets[0].storage_buffer_mask &= ~Renderer::TexelDataMask;
			tl.sets[0].sampled_texel_buffer_mask |= Renderer::TexelDataMask;
			return tl;
		};
		if (use16)
		{
			bool typed16 = false;
#include "../../joey/typed16.inc"
			auto tl = texel_layout();
			std::vector<uint32_t> code(typed16_size / sizeof(uint32_t));
			if (ZSTD_decompress(code.data(), typed16_size, typed16_packed, sizeof(typed16_packed)) == typed16_size)
			{
				auto *r = device.request_program(code.data(), typed16_size, &tl);
				if (r && r->get_shader(Vulkan::ShaderStage::Compute)->get_module() && renderer.init_texel_data())
				{
					shader_bank->rasterizer = r;
					typed16 = true;
				}
			}
			LOGI("texel data: 16-bit rasterizer %s\n", typed16 ? "on" : "failed, storage buffers kept");
		}
		else if (no_storage_16bit)
		{
			bool on = false;
			auto tl = texel_layout();
#include "../../joey/texel_data.inc"
			auto &f = device.get_device_features();
			const char *e = getenv("N64_RDP_SMALL_ARITH");
			const bool small = e && e[0] == '1' && f.enabled_features.shaderInt16 && f.vk12_features.shaderInt8;
			auto *r = small ? bank_device.request_extra(AnyExtra::TexelRasterizer1, td_rasterizer_spirv_st1, sizeof(td_rasterizer_spirv_st1), &tl)
			                : bank_device.request_extra(AnyExtra::TexelRasterizer0, td_rasterizer_spirv_st0, sizeof(td_rasterizer_spirv_st0), &tl);
			if (r && renderer.init_texel_data())
			{
				shader_bank->rasterizer = r;
				group = small ? 6 : 5;
				on = true;
				if (native_d)
				{
					auto *n = device.request_program(td_native_rasterizer_spirv, sizeof(td_native_rasterizer_spirv), &tl);
					renderer.set_native_programs(n, native_d);
					device.tag_program(n, "joey.native_rasterizer");
				}
			}
			LOGI("texel data: rasterizer %s (small arithmetic %d)\n", on ? "on" : "failed, storage buffers kept", int(small));
		}
		else
			LOGI("texel data: not used (the GPU has 16-bit storage)\n");
	}
	// The combiner's inputs sign-extended only where that can change them (joey/sign_source_shaders.py), at 1x on the
	// GPUs it was measured faster on. The same bindings, and the same pictures. N64_RDP_SIGN_SOURCE=0 leaves it off.
	if (const int sign = factor.up() || group < 0 ? -1 : sign_source_module(device.get_gpu_properties().vendorID,
	                                                          device.get_gpu_properties().deviceName, group); sign >= 0)
	{
		auto sl = shader_bank->rasterizer->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
		size_t size = 0;
		const std::vector<uint32_t> code = sign_source_code(sign, size);
		auto *r = code.empty() ? nullptr : device.request_program(code.data(), size, &sl);
		const bool ok = r && r->get_shader(Vulkan::ShaderStage::Compute)->get_module();
		if (ok)
			shader_bank->rasterizer = r;
		LOGI("combiner sign extension at the source: %s (module %d)\n", ok ? "on" : "failed, stock kept", sign);
	}
	renderer.set_shader_bank(shader_bank.get());
	renderer.set_single_bank(group);
	if (factor.any())
	{
		auto gl = shader_bank->rasterizer->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
		gl.sets[1].storage_buffer_mask |= 2;
		gl.sets[1].array_size[1] = 1;
		renderer.init_group(bank_device.request_extra(AnyExtra(int(AnyExtra::GroupRasterizer0) + group), nullptr, 0, &gl));
	}
	renderer.init_pack(group == 1 ? 0 : group == 6 ? 1 : -1);
	renderer.init_fine_blend(small_depth);
	renderer.init_tile_hide();
	vi.set_shader_bank(shader_bank.get());
	vi.joey_make_skip_programs(factor);
	// Names for the pipeline lists, which outlive the SPIR-V (Device::tag_program).
	device.tag_program(shader_bank->tmem_update, "tmem_update");
	device.tag_program(shader_bank->span_setup, "span_setup");
	device.tag_program(shader_bank->clear_indirect_buffer, "clear_indirect_buffer");
	device.tag_program(shader_bank->tile_binning_combined, "tile_binning_combined");
	device.tag_program(shader_bank->ubershader, "ubershader");
	device.tag_program(shader_bank->depth_blend, "depth_blend");
	device.tag_program(shader_bank->rasterizer, "rasterizer");
	device.tag_program(shader_bank->extract_vram, "extract_vram");
	device.tag_program(shader_bank->masked_rdram_resolve, "masked_rdram_resolve");
	device.tag_program(shader_bank->clear_write_mask, "clear_write_mask");
	device.tag_program(shader_bank->update_upscaled_domain_post, "update_upscaled_domain_post");
	device.tag_program(shader_bank->update_upscaled_domain_pre, "update_upscaled_domain_pre");
	device.tag_program(shader_bank->update_upscaled_domain_resolve, "update_upscaled_domain_resolve");
	device.tag_program(shader_bank->clear_super_sampled_write_mask, "clear_super_sampled_write_mask");
#endif
}

#ifndef PARALLEL_RDP_SHADER_DIR
// The texture-pack image (R8G8B8A8, linear, host-visible, mapped for writing): nullptr where the driver can't make it
// or would need a staging copy the loader does not make.
static Vulkan::LinearHostImageHandle make_texpack_image(Vulkan::Device &device, unsigned w, unsigned h, bool transfer,
														void *&ptr)
{
	ptr = nullptr;
	Vulkan::LinearHostImageCreateInfo info;
	info.width = w;
	info.height = h;
	info.format = VK_FORMAT_R8G8B8A8_UNORM;
	info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
	if (transfer)
		info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	info.stages = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	info.flags = Vulkan::LINEAR_HOST_IMAGE_REQUIRE_LINEAR_FILTER_BIT;
	auto img = device.create_linear_host_image(info);
	if (img && !img->need_staging_copy())
		ptr = device.map_linear_host_image(*img, Vulkan::MEMORY_ACCESS_WRITE_BIT);
	if (!ptr)
		return {};
	ptr = static_cast<uint8_t *>(ptr) + img->get_offset();
	return img;
}
#endif

#ifndef PARALLEL_RDP_SHADER_DIR
// A replacement image nothing draws from, or null where enable_texpack would take the buffer.
static Vulkan::LinearHostImageHandle small_texpack_image(Vulkan::Device &device)
{
	const char *env = getenv("N64_RDP_TEXPACK_IMAGE");
	if (env && env[0] == '0')
		return {};
	// the same usage as the real one asks for, so a driver that refuses that one refuses this one
	const bool can_copy = device.image_format_is_supported(VK_FORMAT_R8G8B8A8_UNORM,
	                                                       VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
	                                                       VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT,
	                                                       VK_IMAGE_TILING_LINEAR);
	const unsigned w = std::min(8192u, device.get_gpu_properties().limits.maxImageDimension2D);
	void *ptr = nullptr;
	auto img = make_texpack_image(device, w, 16, can_copy, ptr);
	if (!img && can_copy)
		img = make_texpack_image(device, w, 16, false, ptr);
	return img;
}
#endif

bool CommandProcessor::texpack_takes_image()
{
#ifdef PARALLEL_RDP_SHADER_DIR
	return false;
#else
	return bool(small_texpack_image(device));
#endif
}

// Joey64 (2026-12-26): the texture pack programs without a pack, for the warm-up (N64_WARM_TEXPACK=1): a small replacement
// image (else buffer, chosen as enable_texpack does) that nothing draws from, so the known pipelines are the ones a play
// with a pack binds. Its rasterizers are programs of their own, up to 3 s each on a Mali-G52.
bool CommandProcessor::enable_texpack_programs(bool alongside)
{
#ifdef PARALLEL_RDP_SHADER_DIR
	return false;
#else
	if (!is_supported || texpack_bank)
		return false;
	Vulkan::LinearHostImageHandle img = small_texpack_image(device);
	Vulkan::BufferHandle texels;
	if (!img)
	{
		Vulkan::BufferCreateInfo info = {};
		info.size = 64 * 1024;
		info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		info.domain = Vulkan::BufferDomain::LinkedDeviceHost;
		texels = device.create_buffer(info);
		if (!texels)
			return false;
	}
	Vulkan::ResourceLayout layout;
	BankDevice bank_device{device, renderer.sample_major(), renderer.get_upscale().any()};
	texpack_bank.reset(new TexpackShaderBank(bank_device, layout, [&](const char *name, const char *define) -> int {
		return renderer.resolve_shader_define(name, define);
	}));
	LOGI("Texture packs: the pack's programs only (%s).\n", img ? "image" : "buffer");
	texpack_image = img;
	texpack_texels = texels;
	if (alongside)
		renderer.warm_pack_rasterizer = img ? texpack_bank->rasterizer_img : texpack_bank->rasterizer;
	else
		renderer.set_texpack(texpack_bank.get(), std::move(texels), std::move(img));
	return true;
#endif
}

void *CommandProcessor::enable_texpack(size_t max_bytes, size_t &bytes, TexpackImage *image, size_t start_bytes)
{
	bytes = 0;
	if (image)
		*image = {};
#ifdef PARALLEL_RDP_SHADER_DIR
	(void)max_bytes;
	(void)start_bytes;
	return nullptr;
#else
	if (!is_supported || texpack_bank)
		return nullptr;
	// Without 8-bit (or 16-bit) storage the texpack bank picks its NO_STORAGE_8BIT variants as the stock bank does, so
	// its rasterizer packs coverage and shade alpha the way the fallback's depth_blend reads them (texpack_shaders.py).
	if (no_storage_8bit || no_storage_16bit)
		LOGI("Texture packs: the no %d-bit storage shaders.\n", no_storage_16bit ? 16 : 8);

	const char *env = getenv("N64_RDP_TEXPACK_IMAGE");
	if (image && !(env && env[0] == '0'))
	{
		const unsigned max_dim = device.get_gpu_properties().limits.maxImageDimension2D;
		// Growth (2026-12-06): start at 128 MB and grow by 128 MB as the pack needs, up to max_bytes, where the
		// driver can copy linear RGBA8 images (N64_RDP_TEXPACK_GROW=0, dev: the whole max_bytes at start, as before).
		// A cap of 1 GB or more takes a 16384-wide image where the GPU allows one (8192 x 16384 is 512 MB).
		const char *genv = getenv("N64_RDP_TEXPACK_GROW");
		const bool can_copy = !(genv && genv[0] == '0') &&
							  device.image_format_is_supported(VK_FORMAT_R8G8B8A8_UNORM,
															   VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
															   VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT,
															   VK_IMAGE_TILING_LINEAR);
		const bool wide = can_copy && max_bytes >= (size_t(1) << 30) && max_dim >= 16384;
		// N64_RDP_TEXPACK_GROW_MB (dev, test only): a smaller start and step, so a small pack grows the image
		const char *genv_mb = getenv("N64_RDP_TEXPACK_GROW_MB");
		const size_t step_mb = genv_mb ? std::max<size_t>(8, strtoul(genv_mb, nullptr, 0)) : 128;
		// (8 MB at 16384 wide is 128 rows: a taller replacement grows the image before it is placed)
		const unsigned min_start = genv_mb ? 66u : 1026u;
		Vulkan::LinearHostImageHandle img;
		void *ptr = nullptr;
		unsigned w = 0, h = 0, start = 0;
		bool grows = false;
		// The 16384-wide try falls back to 8192 if the driver refuses it (audit 0.2.13 M12), before the buffer.
		for (unsigned attempt = wide ? 0u : 1u; attempt < 2 && !img; attempt++)
		{
			w = attempt == 0 ? 16384u : std::min(8192u, max_dim);
			h = unsigned(std::min<size_t>(max_dim, max_bytes / (size_t(w) * 4)));
			const unsigned step = unsigned((step_mb << 20) / (size_t(w) * 4));
			start = h;
			grows = false;
			if (can_copy && h > step && step >= min_start)
			{
				// pre-size: the last play's size in whole steps (N64_RDP_TEXPACK_PRESIZE=0, dev: off)
				const char *penv = getenv("N64_RDP_TEXPACK_PRESIZE");
				const unsigned want = pack_start_rows(w, h, step, penv && penv[0] == '0' ? 0 : start_bytes, !genv_mb);
				if (want > step)
				{
					img = make_texpack_image(device, w, want, true, ptr);
					if (img)
						LOGI("Texture packs: pre-sized to %u MB.\n",
							 unsigned((size_t(w) * 4 * want) >> 20));
					else
						LOGW("Texture packs: a %u MB start was refused, starting at one step.\n",
							 unsigned((size_t(w) * 4 * want) >> 20));
				}
				if (img)
					start = want;
				else
				{
					img = make_texpack_image(device, w, step, true, ptr);
					start = step;
				}
				if (img)
					grows = start < h;
				else
					start = h;
			}
			// a staging fallback would need copies the loader does not make: use the buffer then
			if (!img && h >= 4098)
				img = make_texpack_image(device, w, h, false, ptr);
			if (!img && attempt == 0)
				LOGW("Texture packs: no 16384-wide replacement image here, trying 8192.\n");
		}
		if (img)
		{
			texpack_image = img;
			Vulkan::ResourceLayout layout;
			BankDevice bank_device{device, renderer.sample_major(), renderer.get_upscale().any()};			texpack_bank.reset(new TexpackShaderBank(bank_device, layout, [&](const char *name, const char *define) -> int {
				return renderer.resolve_shader_define(name, define);
			}));
			renderer.set_texpack(texpack_bank.get(), {}, img);
			image->width = w;
			image->height = start;
			image->row_pitch = img->get_row_pitch_bytes();
			image->max_height = grows ? h : 0;
			image->grow_rows = grows ? unsigned((step_mb << 20) / (size_t(w) * 4)) : 0;
			bytes = image->row_pitch * start;
			LOGI("Texture packs: %ux%u replacement image (%u MB, row pitch %u), %s %u MB.\n", w, start,
				 unsigned(bytes >> 20), unsigned(image->row_pitch), grows ? "grows to" : "fixed at",
				 unsigned((image->row_pitch * h) >> 20));
			return ptr;
		}
		LOGW("Texture packs: no linear replacement image here, using the buffer.\n");
	}

	size_t size = std::min<size_t>(max_bytes, device.get_gpu_properties().limits.maxStorageBufferRange) & ~size_t(255);
	if (size == 0)
		return nullptr;

	Vulkan::BufferCreateInfo info = {};
	info.size = size;
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	info.domain = Vulkan::BufferDomain::LinkedDeviceHost;
	auto texels = device.create_buffer(info);
	if (!texels)
		return nullptr;
	device.set_name(*texels, "texpack-texels");
	void *ptr = device.map_host_buffer(*texels, Vulkan::MEMORY_ACCESS_WRITE_BIT);
	if (!ptr)
		return nullptr;

	Vulkan::ResourceLayout layout;
	BankDevice bank_device{device, renderer.sample_major(), renderer.get_upscale().any()};	texpack_bank.reset(new TexpackShaderBank(bank_device, layout, [&](const char *name, const char *define) -> int {
		return renderer.resolve_shader_define(name, define);
	}));
	texpack_texels = texels;
	renderer.set_texpack(texpack_bank.get(), std::move(texels), {});
	bytes = size;
	LOGI("Texture packs: %u MB replacement buffer.\n", unsigned(size >> 20));
	return ptr;
#endif
}

void *CommandProcessor::texpack_grow(unsigned height, unsigned copy_rows, size_t &row_pitch,
									 const std::function<bool()> &give_up)
{
	row_pitch = 0;
#ifdef PARALLEL_RDP_SHADER_DIR
	(void)height;
	(void)copy_rows;
	(void)give_up;
	return nullptr;
#else
	std::unique_lock<std::mutex> l(texpack_grow_lock);
	texpack_grow_req = {};
	texpack_grow_req.height = height;
	texpack_grow_req.copy_rows = copy_rows;
	texpack_grow_req.pending = true;
	texpack_grow_wanted.store(true, std::memory_order_release);
	unsigned waited_after_give_up = 0;
	while (!texpack_grow_req.done)
	{
		if (texpack_grow_cv.wait_for(l, std::chrono::milliseconds(50)) != std::cv_status::timeout)
			continue;
		l.unlock();
		const bool stop = give_up();
		l.lock();
		if (!stop || texpack_grow_req.done)
			continue;
		// Not queued yet: drop it. Queued: the command thread runs it soon; wait up to 2 s more for it.
		if (!texpack_grow_req.queued || ++waited_after_give_up > 40)
		{
			texpack_grow_req.pending = false;
			texpack_grow_wanted.store(false, std::memory_order_relaxed);
			return nullptr;
		}
	}
	void *ptr = texpack_grow_req.ptr;
	row_pitch = texpack_grow_req.row_pitch;
	Vulkan::Fence fence = std::move(texpack_grow_req.fence);
	texpack_grow_req = {};
	l.unlock();
	// The copy of the old rows must land before the loader writes any of them again.
	if (fence)
		fence->wait();
	return ptr;
#endif
}

void CommandProcessor::texpack_grow_poll()
{
	if (!texpack_grow_wanted.load(std::memory_order_acquire))
		return;
	{
		std::lock_guard<std::mutex> l(texpack_grow_lock);
		texpack_grow_wanted.store(false, std::memory_order_relaxed);
		if (!texpack_grow_req.pending || texpack_grow_req.queued)
			return;
		texpack_grow_req.queued = true;
	}
	// MetaTileReplace with bit 5: the grow (texpack_grow_run), in order with the draws around it.
	const uint32_t words[4] = { (uint32_t(Op::MetaTileReplace) << 24u) | 32u, 0, 0, 0 };
	enqueue_command_inner(4, words);
}

// Command thread: the taller image, the GPU copy of the old rows into it (the loader waits on its fence), and the swap:
// the renderer binds the new image for every draw it records from here (recorded ones keep the old one, alive until
// they ran). The copy's semaphore holds back the renderer's next compute submission.
void CommandProcessor::texpack_grow_run()
{
#ifndef PARALLEL_RDP_SHADER_DIR
	unsigned height, copy_rows;
	{
		std::lock_guard<std::mutex> l(texpack_grow_lock);
		if (!texpack_grow_req.pending || texpack_grow_req.done)
			return;
		height = texpack_grow_req.height;
		copy_rows = texpack_grow_req.copy_rows;
	}
	void *ptr = nullptr;
	size_t pitch = 0;
	Vulkan::Fence fence;
	Vulkan::LinearHostImageHandle old = texpack_image;
	if (old && height > old->get_image().get_height())
	{
		const unsigned w = old->get_image().get_width();
		auto img = make_texpack_image(device, w, height, true, ptr);
		if (img)
		{
			auto cmd = device.request_command_buffer();
			copy_rows = std::min(copy_rows, old->get_image().get_height());
			if (copy_rows)
			{
				const VkImageSubresourceLayers sub = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
				Vulkan::JoeyGpuNote::work().textures.fetch_add(1, std::memory_order_relaxed);
				cmd->copy_image(img->get_image(), old->get_image(), { 0, 0, 0 }, { 0, 0, 0 }, { w, copy_rows, 1 }, sub, sub);
			}
			cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
						 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
			Vulkan::Semaphore sem;
			device.submit(cmd, &fence, 1, &sem);
			device.add_wait_semaphore(Vulkan::CommandBuffer::Type::AsyncCompute, std::move(sem),
									  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, true);
			texpack_image = img;
			renderer.set_texpack(texpack_bank.get(), {}, img);
			pitch = img->get_row_pitch_bytes();
			LOGI("Texture packs: replacement image grown to %ux%u (%u MB), %u rows copied.\n", w, height,
				 unsigned((pitch * height) >> 20), copy_rows);
		}
		else
			LOGW("Texture packs: could not grow the replacement image to %ux%u.\n", w, height);
	}
	std::lock_guard<std::mutex> l(texpack_grow_lock);
	texpack_grow_req.done = true;
	texpack_grow_req.ptr = ptr;
	texpack_grow_req.row_pitch = pitch;
	texpack_grow_req.fence = std::move(fence);
	texpack_grow_cv.notify_all();
#endif
}

void CommandProcessor::get_texpack(Vulkan::LinearHostImageHandle &image, Vulkan::BufferHandle &texels) const
{
#ifndef PARALLEL_RDP_SHADER_DIR
	image = texpack_image;
	texels = texpack_texels;
#else
	(void)image;
	(void)texels;
#endif
}

void CommandProcessor::share_texpack(Vulkan::LinearHostImageHandle image, Vulkan::BufferHandle texels)
{
#ifndef PARALLEL_RDP_SHADER_DIR
	if (!is_supported || (!image && !texels))
		return;
	{
		std::lock_guard<std::mutex> l(texpack_grow_lock);
		texpack_shared_image = std::move(image);
		texpack_shared_texels = std::move(texels);
	}
	// MetaTileReplace with bit 7 (texpack_share_run), in order with the draws around it.
	const uint32_t words[4] = { (uint32_t(Op::MetaTileReplace) << 24u) | 128u, 0, 0, 0 };
	enqueue_command_inner(4, words);
#else
	(void)image;
	(void)texels;
#endif
}

// Command thread.
void CommandProcessor::texpack_share_run()
{
#ifndef PARALLEL_RDP_SHADER_DIR
	Vulkan::LinearHostImageHandle image;
	Vulkan::BufferHandle texels;
	{
		std::lock_guard<std::mutex> l(texpack_grow_lock);
		image = std::move(texpack_shared_image);
		texels = std::move(texpack_shared_texels);
	}
	if (!image && !texels)
		return; // two on their way at once: the first took the newer one
	if (!texpack_bank)
	{
		Vulkan::ResourceLayout layout;
		BankDevice bank_device{device, renderer.sample_major(), renderer.get_upscale().any()};
		texpack_bank.reset(new TexpackShaderBank(bank_device, layout, [&](const char *name, const char *define) {
			return renderer.resolve_shader_define(name, define);
		}));
	}
	renderer.set_texpack(texpack_bank.get(), std::move(texels), std::move(image));
#endif
}

void CommandProcessor::texpack_flush(size_t offset, size_t size)
{
	if (!texpack_image || size == 0)
		return;
	const auto &alloc = texpack_image->get_host_visible_allocation();
	const VkDeviceSize atom = std::max<VkDeviceSize>(1, device.get_gpu_properties().limits.nonCoherentAtomSize);
	VkDeviceSize begin = alloc.get_offset() + texpack_image->get_offset() + offset;
	VkDeviceSize end = begin + size;
	begin -= begin % atom;
	end = std::min<VkDeviceSize>((end + atom - 1) / atom * atom, alloc.get_offset() + alloc.get_size());
	VkMappedMemoryRange range = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
	range.memory = alloc.get_memory();
	range.offset = begin;
	range.size = end - begin;
	device.get_device_table().vkFlushMappedMemoryRanges(device.get_device(), 1, &range);
}

void CommandProcessor::set_tile_replace(uint32_t tile, bool present, uint32_t offset, uint32_t size, uint32_t orig, bool mips)
{
	const uint32_t words[4] = {
		(uint32_t(Op::MetaTileReplace) << 24u) | (tile & 7u) | (present ? 8u : 0u) | (mips ? 16u : 0u),
		offset, size, orig,
	};
	enqueue_command_inner(4, words);
}

// Joey64 forwarded writes (N64_AGUARD_FORWARD, 2026-12-09; the idea is armN64's gpuWrite, src/rdp.c, written anew for
// parallel-RDP's copy-backs). The async guard used to wait for the GPU (a whole drain) before an RSP DMA wrote into
// bytes a queued pass draws, so the late masked copy-back couldn't land on the DMA's bytes (a write-after-write
// hazard). Forwarding lets the DMA land and keeps those bytes out of every copy-back queued up to the timeline value
// that covers the drawing before it; copy-backs after that value come after the upload (forward_upload), which put
// the DMA's bytes in the GPU's RDRAM and cleared their write mask. The fence worker runs copy-backs and timeline
// signals in queue order, so a copy-back it runs while the value it has reached is below [value] is one of the
// earlier ones.
namespace
{
struct ForwardRange
{
	uint32_t addr, len;
	uint64_t value;
};
static std::atomic<bool> forward_on{false}; // written under forward_lock, read without it by the fence worker
static std::mutex forward_lock; // held over the list and every copy-back while forwarding is on
static std::vector<ForwardRange> forward_list;
static std::vector<uint8_t> forward_mask_tmp;
static std::atomic<uint64_t> forward_masked;
}

void CommandProcessor::enable_forwarding()
{
	std::lock_guard<std::mutex> hold(forward_lock);
	forward_list.clear(); // values from an earlier CommandProcessor's timeline mean nothing here
	forward_on = !is_host_coherent;
}

void CommandProcessor::disable_forwarding()
{
	std::lock_guard<std::mutex> hold(forward_lock);
	forward_list.clear();
	forward_on = false;
}

bool CommandProcessor::forward_register(uint32_t addr, uint32_t len, uint64_t value)
{
	if (!forward_on || !len)
		return false;
	// Waits for a copy-back the worker is doing right now, so none is half done when the write lands.
	std::lock_guard<std::mutex> hold(forward_lock);
	if (timeline_reached(value))
		return false; // every copy-back up to [value] has landed: nothing to keep out, no upload needed
	forward_list.push_back({ addr, len, value });
	return true;
}

// Joey64 kept pictures (the async guard's small pictures): see rdp_device.hpp. The worker writes a kept page's copy-backs into
// keep_live as well (before the forwarded bytes are left out), and at the next timeline signal the pages it wrote go to
// keep_done, so a reader only ever sees whole pictures, with their own mask: keep_mask already has the bytes of copy-backs
// that aren't in keep_done yet. All under forward_lock; the buffers are RDRAM sized and only
// their used pages are ever touched.
namespace
{
constexpr uint32_t keep_bytes = 0x800000, keep_pages = keep_bytes >> 12;
static std::atomic<uint8_t> keep_page[keep_pages]; // set by the emulation thread, read by the worker
static std::atomic<bool> keep_on{false};
static uint8_t *keep_live, *keep_mask; // mask: bytes the GPU has drawn since the page was first kept
static uint8_t *keep_done, *keep_done_mask; // both as of the last signal
static uint64_t keep_value[keep_pages]; // the timeline value whose picture is in keep_done, 0 = none
static bool keep_dirty[keep_pages];
static std::vector<uint32_t> keep_dirty_list;
}

void CommandProcessor::keep_reset(bool on)
{
	std::lock_guard<std::mutex> hold(forward_lock);
	if (on && !keep_live)
	{
		keep_live = static_cast<uint8_t *>(calloc(keep_bytes, 1));
		keep_done = static_cast<uint8_t *>(calloc(keep_bytes, 1));
		keep_mask = static_cast<uint8_t *>(calloc(keep_bytes, 1));
		keep_done_mask = static_cast<uint8_t *>(calloc(keep_bytes, 1));
	}
	for (uint32_t p = 0; p < keep_pages; p++)
	{
		if (keep_page[p].load(std::memory_order_relaxed))
			for (uint8_t *mask : { keep_mask, keep_done_mask })
				if (mask)
					memset(mask + (size_t(p) << 12), 0, 0x1000);
		keep_page[p].store(0, std::memory_order_relaxed);
		keep_value[p] = 0;
		keep_dirty[p] = false;
	}
	keep_dirty_list.clear();
	keep_on = on && keep_live && keep_done && keep_mask && keep_done_mask;
}

void CommandProcessor::keep_picture(uint32_t page)
{
	if (page < keep_pages)
		keep_page[page].store(1, std::memory_order_release);
}

bool CommandProcessor::keep_serve(uint8_t *rdram_base, KeepSpan *spans, size_t count)
{
	// Waits for a copy-back the worker is doing right now, so none is half done when the kept bytes go in, and holds off the
	// next signal, so all spans come from the same pictures.
	std::lock_guard<std::mutex> hold(forward_lock);
	if (!forward_on || !keep_on)
		return false;
	uint64_t landed = 0; // the newest value found landed: the same answer for every span of it
	for (size_t s = 0; s < count; s++)
	{
		KeepSpan &k = spans[s];
		k.kept = 0;
		if (!k.len || uint64_t(k.addr) + k.len > keep_bytes)
			return false;
		if (k.value <= landed || timeline_reached(k.value))
		{
			landed = std::max(landed, k.value);
			continue;
		}
		k.kept = keep_value[k.addr >> 12];
		if (!k.kept)
			return false;
		// Every byte, not only some of a block: one the kept picture doesn't have would come from RDRAM, before or after
		// the late copy-back, and that copy-back leaves the whole span alone from here on.
		if (memchr(keep_done_mask + k.addr, 0, k.len))
			return false;
	}
	for (size_t s = 0; s < count; s++)
	{
		KeepSpan &k = spans[s];
		if (k.value <= landed)
			k.kept = 0; // it has landed after all: RDRAM is right as it is
		if (!k.kept)
			continue;
		forward_list.push_back({ k.addr, k.len, k.value });
		memcpy(rdram_base + k.addr, keep_done + k.addr, k.len);
	}
	return true;
}

// Joey64 depth snapshots (N64_PD_ZOLD, 2026-12-11): see rdp_device.hpp. The fence worker takes a requested
// snapshot when it runs the timeline signal it belongs to: it runs copy-backs and signals in queue order, so at that
// point every copy-back before the signal has landed and none after it has. Slots are a seqlock: tag 0 while one is
// written; a reader copies, then checks the tag again.
namespace
{
struct SnapRequest
{
	uint64_t value;
	const uint8_t *src;
	uint32_t addr, len;
};
struct SnapSlot
{
	std::atomic<uint64_t> tag{0};
	uint32_t addr = 0, len = 0;
	std::vector<uint8_t> data;
};
static std::atomic<bool> snap_on{false};
static std::mutex snap_lock; // over snap_requests and the worker's writing of a slot
static std::vector<SnapRequest> snap_requests;
static SnapSlot snap_slots[4];
static unsigned snap_next;

static void snapshot_take(uint64_t value)
{
	std::lock_guard<std::mutex> hold(snap_lock);
	for (size_t i = 0; i < snap_requests.size(); i++)
	{
		const SnapRequest r = snap_requests[i];
		if (r.value != value)
			continue;
		// A slot's buffer is made once at the largest range (the caller sends 1 MB at most) and never resized: a
		// reader past its tag check may still be copying from it (audit S5, a larger range reallocated under it).
		constexpr uint32_t snap_max = 0x100000;
		if (r.len > snap_max)
			break;
		SnapSlot &slot = snap_slots[snap_next++ & 3];
		slot.tag.store(0, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		if (slot.data.empty())
			slot.data.resize(snap_max); // first use: no reader has seen this slot tagged yet
		memcpy(slot.data.data(), r.src, r.len);
		slot.addr = r.addr;
		slot.len = r.len;
		slot.tag.store(value, std::memory_order_release);
		break;
	}
	snap_requests.erase(std::remove_if(snap_requests.begin(), snap_requests.end(),
	                                   [value](const SnapRequest &r) { return r.value <= value; }),
	                    snap_requests.end());
}
}

uint64_t CommandProcessor::signal_timeline_snapshot(const uint8_t *src, uint32_t addr, uint32_t len)
{
	if (src && len)
	{
		// Registered before the signal is queued, so the worker can't run the signal first.
		std::lock_guard<std::mutex> hold(snap_lock);
		snap_requests.push_back({ timeline_value + 1, src, addr, len });
		snap_on.store(true, std::memory_order_release);
	}
	return signal_timeline();
}

bool CommandProcessor::snapshot_read(uint32_t addr, uint64_t value, uint8_t out[8]) const
{
	if (!value || !snap_on.load(std::memory_order_acquire))
		return false;
	const uint32_t a = addr & ~7u;
	for (const SnapSlot &slot : snap_slots)
	{
		if (slot.tag.load(std::memory_order_acquire) != value)
			continue;
		if (a < slot.addr || a + 8 > slot.addr + slot.len)
			return false;
		memcpy(out, slot.data.data() + (a - slot.addr), 8);
		std::atomic_thread_fence(std::memory_order_acquire);
		return slot.tag.load(std::memory_order_relaxed) == value;
	}
	return false;
}

void CommandProcessor::snapshot_reset()
{
	std::lock_guard<std::mutex> hold(snap_lock);
	snap_requests.clear();
	for (SnapSlot &slot : snap_slots)
		slot.tag.store(0, std::memory_order_release);
	snap_on.store(false, std::memory_order_release);
}

void CommandProcessor::forward_upload(uint32_t addr, uint32_t len)
{
	if (!forward_on || !len)
		return;
	const uint32_t words[4] = { (uint32_t(Op::MetaTileReplace) << 24u) | 64u, addr, len, 0 };
	enqueue_command_inner(4, words);
}

uint64_t CommandProcessor::forward_masked_bytes() const
{
	return forward_masked.load(std::memory_order_relaxed);
}

// Dumps keep one byte per hidden RDRAM entry in either layout.
void CommandProcessor::flush_hidden_dram_to_dump()
{
	const void *hidden = begin_read_hidden_rdram();
	size_t size = hidden_rdram->get_create_info().size;

	if (no_storage_16bit)
	{
		const uint32_t *wide = static_cast<const uint32_t *>(hidden);
		std::vector<uint8_t> narrow(size / 4);
		for (size_t i = 0; i < narrow.size(); i++)
			narrow[i] = uint8_t(wide[i]);
		dump_writer->flush_hidden_dram(narrow.data(), uint32_t(narrow.size()));
	}
	else if (no_storage_8bit)
	{
		const uint16_t *wide = static_cast<const uint16_t *>(hidden);
		std::vector<uint8_t> narrow(size / 2);
		for (size_t i = 0; i < narrow.size(); i++)
			narrow[i] = uint8_t(wide[i]);
		dump_writer->flush_hidden_dram(narrow.data(), uint32_t(narrow.size()));
	}
	else
		dump_writer->flush_hidden_dram(hidden, uint32_t(size));
}

bool CommandProcessor::device_is_supported() const
{
	return is_supported;
}

void CommandProcessor::set_validation_interface(ValidationInterface *iface)
{
	renderer.set_validation_interface(iface);
}

void CommandProcessor::clear_hidden_rdram()
{
	clear_buffer(*hidden_rdram, no_storage_16bit ? 0x00000003u : no_storage_8bit ? 0x00030003u : 0x03030303u);
}

void CommandProcessor::clear_tmem()
{
	clear_buffer(*tmem, 0);
}

void CommandProcessor::clear_buffer(Vulkan::Buffer &buffer, uint32_t value)
{
	if (!buffer.get_allocation().is_host_allocation())
	{
		auto cmd = device.request_command_buffer();
		cmd->fill_buffer(buffer, value);
		Fence fence;
		device.submit(cmd, &fence);
		fence->wait();
	}
	else
	{
		// The whole 32-bit pattern, as fill_buffer writes it: the 16- and 32-bit hidden layouts are not byte-replicated
		// (a byte memset of 0x00030003 gave every 16-bit hidden entry 0x0303, which the VI read as full coverage).
		auto *mapped = static_cast<uint32_t *>(device.map_host_buffer(buffer, MEMORY_ACCESS_WRITE_BIT));
		const size_t words = buffer.get_create_info().size / sizeof(uint32_t);
		for (size_t i = 0; i < words; i++)
			mapped[i] = value;
		device.unmap_host_buffer(buffer, MEMORY_ACCESS_WRITE_BIT);
	}
}

void CommandProcessor::op_sync_full(const uint32_t *)
{
	renderer.flush_and_signal(true);
}

void CommandProcessor::decode_triangle_setup(TriangleSetup &setup, const uint32_t *words) const
{
	bool copy_cycle = (static_state.flags & RASTERIZATION_COPY_BIT) != 0;
	bool flip = (words[0] & 0x800000u) != 0;
	bool sign_dxhdy = (words[5] & 0x80000000u) != 0;
	bool do_offset = flip == sign_dxhdy;

	setup.flags |= flip ? TRIANGLE_SETUP_FLIP_BIT : 0;
	setup.flags |= do_offset ? TRIANGLE_SETUP_DO_OFFSET_BIT : 0;
	setup.flags |= copy_cycle ? TRIANGLE_SETUP_SKIP_XFRAC_BIT : 0;
	setup.flags |= quirks.u.options.native_texture_lod ? TRIANGLE_SETUP_NATIVE_LOD_BIT : 0;

	setup.tile = (words[0] >> 16) & 63;

	setup.yl = sext<14>(words[0]);
	setup.ym = sext<14>(words[1] >> 16);
	setup.yh = sext<14>(words[1]);

	// The lower bit is ignored, so shift here to obtain an extra bit of subpixel precision.
	// This is very useful for upscaling, since we can obtain 8x before we overflow instead of 4x.
	setup.xl = sext<28>(words[2]) >> 1;
	setup.xh = sext<28>(words[4]) >> 1;
	setup.xm = sext<28>(words[6]) >> 1;
	setup.dxldy = sext<28>(words[3] >> 2) >> 1;
	setup.dxhdy = sext<28>(words[5] >> 2) >> 1;
	setup.dxmdy = sext<28>(words[7] >> 2) >> 1;
}

static void decode_tex_setup(AttributeSetup &attr, const uint32_t *words)
{
	attr.s = (words[0] & 0xffff0000u) | ((words[4] >> 16) & 0x0000ffffu);
	attr.t = ((words[0] << 16) & 0xffff0000u) | (words[4] & 0x0000ffffu);
	attr.w = (words[1] & 0xffff0000u) | ((words[5] >> 16) & 0x0000ffffu);

	attr.dsdx = (words[2] & 0xffff0000u) | ((words[6] >> 16) & 0x0000ffffu);
	attr.dtdx = ((words[2] << 16) & 0xffff0000u) | (words[6] & 0x0000ffffu);
	attr.dwdx = (words[3] & 0xffff0000u) | ((words[7] >> 16) & 0x0000ffffu);

	attr.dsde = (words[8] & 0xffff0000u) | ((words[12] >> 16) & 0x0000ffffu);
	attr.dtde = ((words[8] << 16) & 0xffff0000u) | (words[12] & 0x0000ffffu);
	attr.dwde = (words[9] & 0xffff0000u) | ((words[13] >> 16) & 0x0000ffffu);

	attr.dsdy = (words[10] & 0xffff0000u) | ((words[14] >> 16) & 0x0000ffffu);
	attr.dtdy = ((words[10] << 16) & 0xffff0000u) | (words[14] & 0x0000ffffu);
	attr.dwdy = (words[11] & 0xffff0000u) | ((words[15] >> 16) & 0x0000ffffu);
}

static void decode_rgba_setup(AttributeSetup &attr, const uint32_t *words)
{
	attr.r = (words[0] & 0xffff0000u) | ((words[4] >> 16) & 0xffff);
	attr.g = (words[0] << 16) | (words[4] & 0xffff);
	attr.b = (words[1] & 0xffff0000u) | ((words[5] >> 16) & 0xffff);
	attr.a = (words[1] << 16) | (words[5] & 0xffff);

	attr.drdx = (words[2] & 0xffff0000u) | ((words[6] >> 16) & 0xffff);
	attr.dgdx = (words[2] << 16) | (words[6] & 0xffff);
	attr.dbdx = (words[3] & 0xffff0000u) | ((words[7] >> 16) & 0xffff);
	attr.dadx = (words[3] << 16) | (words[7] & 0xffff);

	attr.drde = (words[8] & 0xffff0000u) | ((words[12] >> 16) & 0xffff);
	attr.dgde = (words[8] << 16) | (words[12] & 0xffff);
	attr.dbde = (words[9] & 0xffff0000u) | ((words[13] >> 16) & 0xffff);
	attr.dade = (words[9] << 16) | (words[13] & 0xffff);

	attr.drdy = (words[10] & 0xffff0000u) | ((words[14] >> 16) & 0xffff);
	attr.dgdy = (words[10] << 16) | (words[14] & 0xffff);
	attr.dbdy = (words[11] & 0xffff0000u) | ((words[15] >> 16) & 0xffff);
	attr.dady = (words[11] << 16) | (words[15] & 0xffff);
}

static void decode_z_setup(AttributeSetup &attr, const uint32_t *words)
{
	attr.z = words[0];
	attr.dzdx = words[1];
	attr.dzde = words[2];
	attr.dzdy = words[3];
}

void CommandProcessor::op_fill_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	decode_triangle_setup(setup, words);
	renderer.draw_flat_primitive(setup);
}

void CommandProcessor::op_shade_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_rgba_setup(attr, words + 8);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_shade_z_buffer_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_rgba_setup(attr, words + 8);
	decode_z_setup(attr, words + 24);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_shade_texture_z_buffer_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_rgba_setup(attr, words + 8);
	decode_tex_setup(attr, words + 24);
	decode_z_setup(attr, words + 40);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_fill_z_buffer_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_z_setup(attr, words + 8);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_texture_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_tex_setup(attr, words + 8);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_texture_z_buffer_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_tex_setup(attr, words + 8);
	decode_z_setup(attr, words + 24);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_shade_texture_triangle(const uint32_t *words)
{
	TriangleSetup setup = {};
	AttributeSetup attr = {};
	decode_triangle_setup(setup, words);
	decode_rgba_setup(attr, words + 8);
	decode_tex_setup(attr, words + 24);
	renderer.draw_shaded_primitive(setup, attr);
}

void CommandProcessor::op_set_color_image(const uint32_t *words)
{
	unsigned fmt = (words[0] >> 21) & 7;
	unsigned size = (words[0] >> 19) & 3;
	unsigned width = (words[0] & 1023) + 1;
	unsigned addr = words[1] & 0xffffff;

	FBFormat fbfmt;
	switch (size)
	{
	case 0:
		fbfmt = FBFormat::I4;
		break;

	case 1:
		fbfmt = FBFormat::I8;
		break;

	case 2:
		fbfmt = fmt ? FBFormat::IA88 : FBFormat::RGBA5551;
		break;

	case 3:
		fbfmt = FBFormat::RGBA8888;
		break;

	default:
		LOGE("Invalid pixel size %u.\n", size);
		return;
	}

	renderer.set_color_framebuffer(addr, width, fbfmt);
}

void CommandProcessor::op_set_mask_image(const uint32_t *words)
{
	unsigned addr = words[1] & 0xffffff;
	renderer.set_depth_framebuffer(addr);
}

void CommandProcessor::op_set_scissor(const uint32_t *words)
{
	scissor_state.xlo = (words[0] >> 12) & 0xfff;
	scissor_state.xhi = (words[1] >> 12) & 0xfff;
	scissor_state.ylo = (words[0] >> 0) & 0xfff;
	scissor_state.yhi = (words[1] >> 0) & 0xfff;

	STATE_MASK(static_state.flags, bool(words[1] & (1 << 25)), RASTERIZATION_INTERLACE_FIELD_BIT);
	STATE_MASK(static_state.flags, bool(words[1] & (1 << 24)), RASTERIZATION_INTERLACE_KEEP_ODD_BIT);
	renderer.set_scissor_state(scissor_state);
	renderer.set_static_rasterization_state(static_state);
}

void CommandProcessor::op_set_other_modes(const uint32_t *words)
{
	// Joey64 (2026-12-08): colour-combiner chroma key (other modes bit 8, G_MDSFT_COMBKEY), emulated since the port of
	// parallel-rdp PR 78. Log the first time a game turns it on, so device runs and player logs say which games use it.
	{
		static bool key_logged;
		if ((words[0] & (1u << 8)) && !key_logged)
		{
			key_logged = true;
			LOGW("RDP: the game turned on the colour-combiner chroma key.\n");
		}
	}
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 19)), RASTERIZATION_PERSPECTIVE_CORRECT_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 18)), RASTERIZATION_DETAIL_LOD_ENABLE_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 17)), RASTERIZATION_SHARPEN_LOD_ENABLE_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 16)), RASTERIZATION_TEX_LOD_ENABLE_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 15)), RASTERIZATION_TLUT_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 14)), RASTERIZATION_TLUT_TYPE_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 13)), RASTERIZATION_SAMPLE_MODE_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 12)), RASTERIZATION_SAMPLE_MID_TEXEL_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 11)), RASTERIZATION_BILERP_0_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 10)), RASTERIZATION_BILERP_1_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 9)), RASTERIZATION_CONVERT_ONE_BIT);
	STATE_MASK(static_state.flags, bool(words[0] & (1 << 8)), RASTERIZATION_KEY_ENABLE_BIT);
	STATE_MASK(depth_blend.flags, bool(words[1] & (1 << 14)), DEPTH_BLEND_FORCE_BLEND_BIT);
	STATE_MASK(static_state.flags, bool(words[1] & (1 << 13)), RASTERIZATION_ALPHA_CVG_SELECT_BIT);
	STATE_MASK(static_state.flags, bool(words[1] & (1 << 12)), RASTERIZATION_CVG_TIMES_ALPHA_BIT);
	STATE_MASK(depth_blend.flags, bool(words[1] & (1 << 7)), DEPTH_BLEND_COLOR_ON_COVERAGE_BIT);
	STATE_MASK(depth_blend.flags, bool(words[1] & (1 << 6)), DEPTH_BLEND_IMAGE_READ_ENABLE_BIT);
	STATE_MASK(depth_blend.flags, bool(words[1] & (1 << 5)), DEPTH_BLEND_DEPTH_UPDATE_BIT);
	STATE_MASK(depth_blend.flags, bool(words[1] & (1 << 4)), DEPTH_BLEND_DEPTH_TEST_BIT);
	STATE_MASK(static_state.flags, bool(words[1] & (1 << 3)), RASTERIZATION_AA_BIT);
	STATE_MASK(depth_blend.flags, bool(words[1] & (1 << 3)), DEPTH_BLEND_AA_BIT);

	STATE_MASK(static_state.flags, bool(words[1] & (1 << 1)), RASTERIZATION_ALPHA_TEST_DITHER_BIT);
	STATE_MASK(static_state.flags, bool(words[1] & (1 << 0)), RASTERIZATION_ALPHA_TEST_BIT);
	static_state.dither = (words[0] >> 4) & 0x0f;
	STATE_MASK(depth_blend.flags, RGBDitherMode(static_state.dither >> 2) != RGBDitherMode::Off, DEPTH_BLEND_DITHER_ENABLE_BIT);
	depth_blend.coverage_mode = static_cast<CoverageMode>((words[1] >> 8) & 3);
	depth_blend.z_mode = static_cast<ZMode>((words[1] >> 10) & 3);

	static_state.flags &= ~(RASTERIZATION_MULTI_CYCLE_BIT |
	                        RASTERIZATION_FILL_BIT |
	                        RASTERIZATION_COPY_BIT);
	depth_blend.flags &= ~DEPTH_BLEND_MULTI_CYCLE_BIT;

	switch (CycleType((words[0] >> 20) & 3))
	{
	case CycleType::Cycle2:
		static_state.flags |= RASTERIZATION_MULTI_CYCLE_BIT;
		depth_blend.flags |= DEPTH_BLEND_MULTI_CYCLE_BIT;
		break;

	case CycleType::Fill:
		static_state.flags |= RASTERIZATION_FILL_BIT;
		break;

	case CycleType::Copy:
		static_state.flags |= RASTERIZATION_COPY_BIT;
		break;

	default:
		break;
	}

	depth_blend.blend_cycles[0].blend_1a = static_cast<BlendMode1A>((words[1] >> 30) & 3);
	depth_blend.blend_cycles[1].blend_1a = static_cast<BlendMode1A>((words[1] >> 28) & 3);
	depth_blend.blend_cycles[0].blend_1b = static_cast<BlendMode1B>((words[1] >> 26) & 3);
	depth_blend.blend_cycles[1].blend_1b = static_cast<BlendMode1B>((words[1] >> 24) & 3);
	depth_blend.blend_cycles[0].blend_2a = static_cast<BlendMode2A>((words[1] >> 22) & 3);
	depth_blend.blend_cycles[1].blend_2a = static_cast<BlendMode2A>((words[1] >> 20) & 3);
	depth_blend.blend_cycles[0].blend_2b = static_cast<BlendMode2B>((words[1] >> 18) & 3);
	depth_blend.blend_cycles[1].blend_2b = static_cast<BlendMode2B>((words[1] >> 16) & 3);

	renderer.set_static_rasterization_state(static_state);
	renderer.set_depth_blend_state(depth_blend);
	renderer.set_enable_primitive_depth(bool(words[1] & (1 << 2)));
}

void CommandProcessor::op_set_texture_image(const uint32_t *words)
{
	auto fmt = TextureFormat((words[0] >> 21) & 7);
	auto size = TextureSize((words[0] >> 19) & 3);
	uint32_t width = (words[0] & 0x3ff) + 1;
	uint32_t addr = words[1] & 0x00ffffffu;

	texture_image.addr = addr;
	texture_image.width = width;
	texture_image.size = size;
	texture_image.fmt = fmt;
}

void CommandProcessor::op_set_tile(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;

	TileMeta info = {};
	info.offset = ((words[0] >> 0) & 511) << 3;
	info.stride = ((words[0] >> 9) & 511) << 3;
	info.size = TextureSize((words[0] >> 19) & 3);
	info.fmt = TextureFormat((words[0] >> 21) & 7);

	info.palette = (words[1] >> 20) & 15;

	info.shift_s = (words[1] >> 0) & 15;
	info.mask_s = (words[1] >> 4) & 15;
	info.shift_t = (words[1] >> 10) & 15;
	info.mask_t = (words[1] >> 14) & 15;

	if (words[1] & (1 << 8))
		info.flags |= TILE_INFO_MIRROR_S_BIT;
	if (words[1] & (1 << 9))
		info.flags |= TILE_INFO_CLAMP_S_BIT;
	if (words[1] & (1 << 18))
		info.flags |= TILE_INFO_MIRROR_T_BIT;
	if (words[1] & (1 << 19))
		info.flags |= TILE_INFO_CLAMP_T_BIT;

	if (info.mask_s > 10)
		info.mask_s = 10;
	else if (info.mask_s == 0)
		info.flags |= TILE_INFO_CLAMP_S_BIT;

	if (info.mask_t > 10)
		info.mask_t = 10;
	else if (info.mask_t == 0)
		info.flags |= TILE_INFO_CLAMP_T_BIT;

	renderer.set_tile(tile, info);
}

void CommandProcessor::op_load_tile(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;

	LoadTileInfo info = {};

	info.tex_addr = texture_image.addr;
	info.tex_width = texture_image.width;
	info.fmt = texture_image.fmt;
	info.size = texture_image.size;
	info.slo = (words[0] >> 12) & 0xfff;
	info.shi = (words[1] >> 12) & 0xfff;
	info.tlo = (words[0] >> 0) & 0xfff;
	info.thi = (words[1] >> 0) & 0xfff;
	info.mode = UploadMode::Tile;

	renderer.load_tile(tile, info);
}

void CommandProcessor::op_load_tlut(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;

	LoadTileInfo info = {};

	info.tex_addr = texture_image.addr;
	info.tex_width = texture_image.width;
	info.fmt = texture_image.fmt;
	info.size = texture_image.size;
	info.slo = (words[0] >> 12) & 0xfff;
	info.shi = (words[1] >> 12) & 0xfff;
	info.tlo = (words[0] >> 0) & 0xfff;
	info.thi = (words[1] >> 0) & 0xfff;
	info.mode = UploadMode::TLUT;

	renderer.load_tile(tile, info);
}

void CommandProcessor::op_load_block(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;

	LoadTileInfo info = {};

	info.tex_addr = texture_image.addr;
	info.tex_width = texture_image.width;
	info.fmt = texture_image.fmt;
	info.size = texture_image.size;
	info.slo = (words[0] >> 12) & 0xfff;
	info.shi = (words[1] >> 12) & 0xfff;
	info.tlo = (words[0] >> 0) & 0xfff;
	info.thi = (words[1] >> 0) & 0xfff;
	info.mode = UploadMode::Block;

	renderer.load_tile(tile, info);
}

void CommandProcessor::op_set_tile_size(const uint32_t *words)
{
	uint32_t tile = (words[1] >> 24) & 7;
	auto slo = (words[0] >> 12) & 0xfff;
	auto shi = (words[1] >> 12) & 0xfff;
	auto tlo = (words[0] >> 0) & 0xfff;
	auto thi = (words[1] >> 0) & 0xfff;
	renderer.set_tile_size(tile, slo, shi, tlo, thi);
}

void CommandProcessor::op_set_combine(const uint32_t *words)
{
	static_state.combiner[0].rgb.muladd = static_cast<RGBMulAdd>((words[0] >> 20) & 0xf);
	static_state.combiner[0].rgb.mul = static_cast<RGBMul>((words[0] >> 15) & 0x1f);
	static_state.combiner[0].rgb.mulsub = static_cast<RGBMulSub>((words[1] >> 28) & 0xf);
	static_state.combiner[0].rgb.add = static_cast<RGBAdd>(words[1] >> 15 & 0x7);

	static_state.combiner[0].alpha.muladd = static_cast<AlphaAddSub>((words[0] >> 12) & 0x7);
	static_state.combiner[0].alpha.mulsub = static_cast<AlphaAddSub>((words[1] >> 12) & 0x7);
	static_state.combiner[0].alpha.mul = static_cast<AlphaMul>((words[0] >> 9) & 0x7);
	static_state.combiner[0].alpha.add = static_cast<AlphaAddSub>((words[1] >> 9) & 0x7);

	static_state.combiner[1].rgb.muladd = static_cast<RGBMulAdd>((words[0] >> 5) & 0xf);
	static_state.combiner[1].rgb.mul = static_cast<RGBMul>((words[0] >> 0) & 0x1f);
	static_state.combiner[1].rgb.mulsub = static_cast<RGBMulSub>((words[1] >> 24) & 0xf);
	static_state.combiner[1].rgb.add = static_cast<RGBAdd>(words[1] >> 6 & 0x7);

	static_state.combiner[1].alpha.muladd = static_cast<AlphaAddSub>((words[1] >> 21) & 0x7);
	static_state.combiner[1].alpha.mulsub = static_cast<AlphaAddSub>((words[1] >> 3) & 0x7);
	static_state.combiner[1].alpha.mul = static_cast<AlphaMul>((words[1] >> 18) & 0x7);
	static_state.combiner[1].alpha.add = static_cast<AlphaAddSub>((words[1] >> 0) & 0x7);

	renderer.set_static_rasterization_state(static_state);
}

void CommandProcessor::op_set_blend_color(const uint32_t *words)
{
	renderer.set_blend_color(words[1]);
}

void CommandProcessor::op_set_env_color(const uint32_t *words)
{
	renderer.set_env_color(words[1]);
}

void CommandProcessor::op_set_fog_color(const uint32_t *words)
{
	renderer.set_fog_color(words[1]);
}

void CommandProcessor::op_set_prim_color(const uint32_t *words)
{
	uint8_t prim_min_level = (words[0] >> 8) & 31;
	uint8_t prim_level_frac = (words[0] >> 0) & 0xff;
	renderer.set_primitive_color(prim_min_level, prim_level_frac, words[1]);
}

void CommandProcessor::op_set_fill_color(const uint32_t *words)
{
	renderer.set_fill_color(words[1]);
}

void CommandProcessor::op_fill_rectangle(const uint32_t *words)
{
	uint32_t xl = (words[0] >> 12) & 0xfff;
	uint32_t yl = (words[0] >> 0) & 0xfff;
	uint32_t xh = (words[1] >> 12) & 0xfff;
	uint32_t yh = (words[1] >> 0) & 0xfff;

	if ((static_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) != 0)
		yl |= 3;

	TriangleSetup setup = {};
	setup.xh = xh << 13;
	setup.xl = xl << 13;
	setup.xm = xl << 13;
	setup.ym = yl;
	setup.yl = yl;
	setup.yh = yh;
	setup.flags = TRIANGLE_SETUP_FLIP_BIT | TRIANGLE_SETUP_DISABLE_UPSCALING_BIT;

	if (renderer.fill_rectangle_fast(xh, yh, xl, yl))
		return;
	renderer.draw_flat_primitive(setup);
}

// Joey64 texture packs: GLideN64 draws a textured rectangle whose texture coordinates stay inside the texture with the
// texture clamped to its edge. Upscaled, our replaced rectangles sample at sub-pixel centres, so the first and last
// sub-rows/columns read up to (SF - 1) / (2 SF) of a texel past the end; on a repeating tile the bilinear filter blends
// in the far edge: a dark line through Mario Kart 64's "(C) 1996 Nintendo" (drawn in strips) and white dashes above it
// (pack check layer 2, 2026-12-06, MK64 Reloaded). So for this draw only, an axis of a replaced tile whose native sample
// positions all lie inside the tile's texels (and inside its mask) is clamped; the tile is put back after the draw.
// s, t: s10.5 at the first pixel; ds, dt: s5.10 per pixel along the axis s/t move on; ns, nt: pixels along those axes.
unsigned CommandProcessor::texpack_rect_clamp(uint32_t tile, int32_t s, int32_t t, int32_t ds, int32_t dt, int ns, int nt, TileMeta saved[2])
{
	if (renderer.get_scaling_factor() <= 1 || (static_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) != 0)
		return 0;
	unsigned changed = 0;
	const unsigned count = (static_state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0 ? 2 : 1;
	for (unsigned i = 0; i < count; i++)
	{
		const uint32_t ti = (tile + i) & 7;
		// Every tile the draw samples, replaced or not (audit 0.2.13 M11): the centring shift moves both tiles of a 2-cycle
		// rectangle, so a TMEM tile beside a replaced one would read up to (SF-1)/(2 SF) of a texel before texel 0 and wrap
		// on a repeating tile. Only axes whose native samples all stay inside are clamped, as for the replaced one.
		const TileInfo &info = renderer.get_tile(ti);
		TileMeta meta = info.meta;
		auto inside = [](int32_t start, int32_t step, int n, unsigned shift, uint32_t lo, uint32_t hi, unsigned mask) {
			// texel positions in 1/1024 texel: s10.5 -> << 5, s5.10 step as is; then the tile shift
			int64_t a = int64_t(start) << 5, b = a + int64_t(step) * (n > 0 ? n - 1 : 0);
			if (shift <= 10) { a >>= shift; b >>= shift; }
			else { a <<= (16 - shift); b <<= (16 - shift); }
			if (a > b) std::swap(a, b);
			int64_t span = int64_t(((hi >> 2) - (lo >> 2)) & 0x3ff) + 1;
			if (mask) span = std::min<int64_t>(span, int64_t(1) << mask);
			const int64_t first = int64_t(lo >> 2) << 10;
			return a >= first && b <= first + ((span - 1) << 10);
		};
		if ((meta.flags & TILE_INFO_CLAMP_S_BIT) == 0 && inside(s, ds, ns, meta.shift_s, info.size.slo, info.size.shi, meta.mask_s))
			meta.flags |= TILE_INFO_CLAMP_S_BIT;
		if ((meta.flags & TILE_INFO_CLAMP_T_BIT) == 0 && inside(t, dt, nt, meta.shift_t, info.size.tlo, info.size.thi, meta.mask_t))
			meta.flags |= TILE_INFO_CLAMP_T_BIT;
		if (meta.flags != info.meta.flags)
		{
			saved[i] = info.meta;
			renderer.set_tile(ti, meta);
			changed |= 1u << i;
		}
	}
	return changed;
}

void CommandProcessor::texpack_rect_unclamp(uint32_t tile, unsigned changed, const TileMeta saved[2])
{
	for (unsigned i = 0; i < 2; i++)
		if (changed & (1u << i))
			renderer.set_tile((tile + i) & 7, saved[i]);
}

void CommandProcessor::op_texture_rectangle(const uint32_t *words)
{
	uint32_t xl = (words[0] >> 12) & 0xfff;
	uint32_t yl = (words[0] >> 0) & 0xfff;
	uint32_t xh = (words[1] >> 12) & 0xfff;
	uint32_t yh = (words[1] >> 0) & 0xfff;
	uint32_t tile = (words[1] >> 24) & 0x7;

	int32_t s = (words[2] >> 16) & 0xffff;
	int32_t t = (words[2] >> 0) & 0xffff;
	int32_t dsdx = (words[3] >> 16) & 0xffff;
	int32_t dtdy = (words[3] >> 0) & 0xffff;
	dsdx = sext<16>(dsdx);
	dtdy = sext<16>(dtdy);

	if ((static_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) != 0)
		yl |= 3;

	TriangleSetup setup = {};
	AttributeSetup attr = {};

	setup.xh = xh << 13;
	setup.xl = xl << 13;
	setup.xm = xl << 13;
	setup.ym = yl;
	setup.yl = yl;
	setup.yh = yh;
	// Joey64 texture packs: a rectangle drawing a replaced tile is upscaled even with native-resolution rectangles on
	// (Paper Mario's HUD and menu text: else the replacement is sampled once per N64 pixel and looks blocky).
	const bool rect_replaced = renderer.tile_replaced(tile) ||
	                           ((static_state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0 && renderer.tile_replaced(tile + 1));
	// Joey64 widescreen: a point sampled rectangle squeezed by arMLEt (WIDE2D_FINE in wide2d.h; the RDP ignores the bit) is
	// sampled once per upscaled pixel: once per native pixel loses a texel in four. Only with it on: a game can set the bit itself.
	const bool wide_fine = (words[1] & 0x40000000u) != 0 && renderer.get_scaling_factor() > 1 && joey64_wide_shape && joey64_wide_shape() != 0;
	setup.flags = TRIANGLE_SETUP_FLIP_BIT |
	              (quirks.u.options.native_resolution_tex_rect && !rect_replaced && !wide_fine ? TRIANGLE_SETUP_DISABLE_UPSCALING_BIT : 0) |
	              (quirks.u.options.native_texture_lod ? TRIANGLE_SETUP_NATIVE_LOD_BIT : 0);
	setup.tile = tile;

	attr.s = s << 16;
	attr.t = t << 16;
	attr.dsdx = dsdx << 11;
	attr.dtde = dtdy << 11;
	attr.dtdy = dtdy << 11;

	// Joey64 texture packs: an upscaled replaced rectangle samples each sub-pixel at its centre, as GLideN64 does,
	// instead of from the native pixel's corner. Corner sampling reaches (SF - 1) / (2 SF) of a texel past the last
	// texel at the right and bottom edges (3/8 at 4x), so a repeating tile pulled in its other edge there: thin dark
	// dashes after Paper Mario's HUD numbers, the glyph's left outline showing at the last digit's right (report 431).
	// Shifting s and t back by that much centres the samples: the replacement is then read at exactly GLideN64's places
	// (sub-pixel centres from 1/(2 SF) to N - 1/(2 SF) of an N-texel span), all inside the texture.
	const Upscale sf = renderer.get_upscale();
	if (rect_replaced && sf.up() && (static_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) == 0)
	{
		// Bilinear reads take a whole s as a texel's centre, point reads as its corner (floor): from the native sample,
		// a sub-pixel's centre is (k + 1/2) / SF - 1/2 of a step away for the first, (k + 1/2) / SF for the second.
		// The filter mode (sample type), as sample_replacement reads it; bi_lerp_0 only picks filtering over colour
		// conversion and is on in point mode too (code review 2026-12-08: point-sampled replaced rectangles were
		// centred as bilinear, half an N64 texel up and left, their last replacement columns and rows never drawn).
		const bool bil = (static_state.flags & RASTERIZATION_BILERP_0_BIT) != 0 &&
		                 (static_state.flags & RASTERIZATION_SAMPLE_MODE_BIT) != 0;
		attr.s += bil ? -int32_t((int64_t(attr.dsdx) * (sf.x - 1)) / int64_t(2 * sf.x)) : int32_t(int64_t(attr.dsdx) / int64_t(2 * sf.x));
		attr.t += bil ? -int32_t((int64_t(attr.dtdy) * (sf.y - 1)) / int64_t(2 * sf.y)) : int32_t(int64_t(attr.dtdy) / int64_t(2 * sf.y));
	}
	else if (wide_fine && !rect_replaced)
	{
		// (filtered, a whole s is a texel's centre, as above)
		const bool bil = (static_state.flags & RASTERIZATION_BILERP_0_BIT) != 0 &&
		                 (static_state.flags & RASTERIZATION_SAMPLE_MODE_BIT) != 0 &&
		                 (static_state.flags & RASTERIZATION_COPY_BIT) == 0;
		attr.s += bil ? -int32_t((int64_t(attr.dsdx) * (sf.x - 1)) / int64_t(2 * sf.x)) : int32_t(int64_t(attr.dsdx) / int64_t(2 * sf.x));
		attr.t += bil ? -int32_t((int64_t(attr.dtdy) * (sf.y - 1)) / int64_t(2 * sf.y)) : int32_t(int64_t(attr.dtdy) / int64_t(2 * sf.y));
	}
	// (copy mode: centred in shading.h, where the replacement is sampled, so the stock copy path keeps its rows)

	if ((static_state.flags & RASTERIZATION_COPY_BIT) != 0)
	{
		setup.flags |= TRIANGLE_SETUP_SKIP_XFRAC_BIT;
		// Joey64: copy mode covers its whole last line (yl |= 3), but upscaled, that line's last sub-row has all four
		// sub-scanlines at yl * SF or past and was clipped: one undrawn row per rectangle, light lines every 6 rows
		// across Paper Mario's title background with a pack (strips of 6 lines; found by the pack check's frame parity,
		// 2026-12-06). Ending at the next line's start draws all of it; native drawing is the same (the next line's
		// sub-scanlines all start there and stay clipped).
		// The same for its last column (2026-12-07, player video): copy mode covers the pixel at xl, but upscaled the
		// span ends at xl * SF, so only that pixel's first sub-column was drawn and SF - 1 stayed empty: a dark
		// vertical line where Paper Mario's sky backdrop (two copy rectangles per 6-line strip, meeting at the scroll
		// wrap) joins with a pack. Ending at the pixel's last sub-column draws all of it and nothing past it.
		if ((setup.flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) == 0 && renderer.get_scaling_factor() > 1)
		{
			setup.yl = setup.yl + 1;
			const int32_t sf_x = int32_t(renderer.get_upscale().x);
			setup.xl += (((sf_x - 1) << 15) + sf_x - 1) / sf_x; // up: times sf_x it has to reach that sub-column
			setup.xm = setup.xl;
		}
	}

	TileMeta clamp_saved[2];
	const unsigned clamped = rect_replaced ? texpack_rect_clamp(tile, sext<16>(s), sext<16>(t), dsdx, dtdy, int(xl >> 2) - int(xh >> 2), int(yl >> 2) - int(yh >> 2), clamp_saved) : 0;
	renderer.draw_shaded_primitive(setup, attr);
	texpack_rect_unclamp(tile, clamped, clamp_saved);
}

void CommandProcessor::op_texture_rectangle_flip(const uint32_t *words)
{
	uint32_t xl = (words[0] >> 12) & 0xfff;
	uint32_t yl = (words[0] >> 0) & 0xfff;
	uint32_t xh = (words[1] >> 12) & 0xfff;
	uint32_t yh = (words[1] >> 0) & 0xfff;
	uint32_t tile = (words[1] >> 24) & 0x7;

	int32_t s = (words[2] >> 16) & 0xffff;
	int32_t t = (words[2] >> 0) & 0xffff;
	int32_t dsdx = (words[3] >> 16) & 0xffff;
	int32_t dtdy = (words[3] >> 0) & 0xffff;
	dsdx = sext<16>(dsdx);
	dtdy = sext<16>(dtdy);

	if ((static_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) != 0)
		yl |= 3;

	TriangleSetup setup = {};
	AttributeSetup attr = {};

	setup.xh = xh << 13;
	setup.xl = xl << 13;
	setup.xm = xl << 13;
	setup.ym = yl;
	setup.yl = yl;
	setup.yh = yh;
	// Joey64 texture packs: flipped rectangles are always drawn at native resolution (as imported in 2020), but one
	// drawing a replaced tile is upscaled and centre-sampled like op_texture_rectangle (pack check layer 3, report 431).
	// Without a pack nothing changes.
	const bool rect_replaced = renderer.tile_replaced(tile) ||
	                           ((static_state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0 && renderer.tile_replaced(tile + 1));
	setup.flags = TRIANGLE_SETUP_FLIP_BIT | (rect_replaced ? 0 : TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) |
	              (quirks.u.options.native_resolution_tex_rect && !rect_replaced ? TRIANGLE_SETUP_DISABLE_UPSCALING_BIT : 0) |
	              (quirks.u.options.native_texture_lod ? TRIANGLE_SETUP_NATIVE_LOD_BIT : 0);
	setup.tile = tile;

	attr.s = s << 16;
	attr.t = t << 16;
	attr.dtdx = dtdy << 11;
	attr.dsde = dsdx << 11;
	attr.dsdy = dsdx << 11;

	// flipped: t steps along x, s along y
	const Upscale sf = renderer.get_upscale();
	if (rect_replaced && sf.up() && (static_state.flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT)) == 0)
	{
		const bool bil = (static_state.flags & RASTERIZATION_BILERP_0_BIT) != 0 &&
		                 (static_state.flags & RASTERIZATION_SAMPLE_MODE_BIT) != 0; // as op_texture_rectangle
		attr.t += bil ? -int32_t((int64_t(attr.dtdx) * (sf.x - 1)) / int64_t(2 * sf.x)) : int32_t(int64_t(attr.dtdx) / int64_t(2 * sf.x));
		attr.s += bil ? -int32_t((int64_t(attr.dsdy) * (sf.y - 1)) / int64_t(2 * sf.y)) : int32_t(int64_t(attr.dsdy) / int64_t(2 * sf.y));
	}

	if ((static_state.flags & RASTERIZATION_COPY_BIT) != 0)
	{
		setup.flags |= TRIANGLE_SETUP_SKIP_XFRAC_BIT;
		// Joey64: copy mode covers its whole last line (yl |= 3), but upscaled, that line's last sub-row has all four
		// sub-scanlines at yl * SF or past and was clipped: one undrawn row per rectangle, light lines every 6 rows
		// across Paper Mario's title background with a pack (strips of 6 lines; found by the pack check's frame parity,
		// 2026-12-06). Ending at the next line's start draws all of it; native drawing is the same (the next line's
		// sub-scanlines all start there and stay clipped).
		// The same for its last column (2026-12-07, player video): copy mode covers the pixel at xl, but upscaled the
		// span ends at xl * SF, so only that pixel's first sub-column was drawn and SF - 1 stayed empty: a dark
		// vertical line where Paper Mario's sky backdrop (two copy rectangles per 6-line strip, meeting at the scroll
		// wrap) joins with a pack. Ending at the pixel's last sub-column draws all of it and nothing past it.
		if ((setup.flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) == 0 && renderer.get_scaling_factor() > 1)
		{
			setup.yl = setup.yl + 1;
			const int32_t sf_x = int32_t(renderer.get_upscale().x);
			setup.xl += (((sf_x - 1) << 15) + sf_x - 1) / sf_x; // up: times sf_x it has to reach that sub-column
			setup.xm = setup.xl;
		}
	}

	TileMeta clamp_saved[2];
	const unsigned clamped = rect_replaced ? texpack_rect_clamp(tile, sext<16>(s), sext<16>(t), dsdx, dtdy, int(yl >> 2) - int(yh >> 2), int(xl >> 2) - int(xh >> 2), clamp_saved) : 0;
	renderer.draw_shaded_primitive(setup, attr);
	texpack_rect_unclamp(tile, clamped, clamp_saved);
}

void CommandProcessor::op_set_prim_depth(const uint32_t *words)
{
	renderer.set_primitive_depth((words[1] >> 16) & 0xffff, words[1] & 0xffff);
}

void CommandProcessor::op_set_convert(const uint32_t *words)
{
	uint64_t merged = (uint64_t(words[0]) << 32) | words[1];

	uint16_t k5 = (merged >> 0) & 0x1ff;
	uint16_t k4 = (merged >> 9) & 0x1ff;
	uint16_t k3 = (merged >> 18) & 0x1ff;
	uint16_t k2 = (merged >> 27) & 0x1ff;
	uint16_t k1 = (merged >> 36) & 0x1ff;
	uint16_t k0 = (merged >> 45) & 0x1ff;
	renderer.set_convert(k0, k1, k2, k3, k4, k5);
}

void CommandProcessor::op_set_key_gb(const uint32_t *words)
{
	uint32_t g_width = (words[0] >> 12) & 0xfff;
	uint32_t b_width = (words[0] >> 0) & 0xfff;
	uint32_t g_center = (words[1] >> 24) & 0xff;
	uint32_t g_scale = (words[1] >> 16) & 0xff;
	uint32_t b_center = (words[1] >> 8) & 0xff;
	uint32_t b_scale = (words[1] >> 0) & 0xff;
	renderer.set_color_key(1, g_width, g_center, g_scale);
	renderer.set_color_key(2, b_width, b_center, b_scale);
}

void CommandProcessor::op_set_key_r(const uint32_t *words)
{
	uint32_t r_width = (words[1] >> 16) & 0xfff;
	uint32_t r_center = (words[1] >> 8) & 0xff;
	uint32_t r_scale = (words[1] >> 0) & 0xff;
	renderer.set_color_key(0, r_width, r_center, r_scale);
}

#define OP(x) void CommandProcessor::op_##x(const uint32_t *) {}
OP(sync_load) OP(sync_pipe)
OP(sync_tile)
#undef OP

void CommandProcessor::enqueue_command_inner(unsigned num_words, const uint32_t *words)
{
	if (single_threaded_processing)
		enqueue_command_direct(num_words, words);
	else
		ring.enqueue_command(num_words, words);
}

void CommandProcessor::enqueue_command(unsigned num_words, const uint32_t *words)
{
	if (dump_writer && !dump_in_command_list)
	{
		wait_for_timeline(signal_timeline());
		dump_writer->flush_dram(begin_read_rdram(), rdram_size);
		flush_hidden_dram_to_dump();
		dump_in_command_list = true;
	}

	enqueue_command_inner(num_words, words);
	{
		// Draw numbers (wait_for_draws): counted the same way here and in enqueue_command_direct.
		const uint32_t op = (words[0] >> 24) & 63;
		window_triangles += unsigned(op >= 0x08 && op <= 0x0f);
		if ((op >= 0x08 && op <= 0x0f) || op == 0x24 || op == 0x25 || op == 0x36)
			enqueued_draws++;
	}

	if (dump_writer)
	{
		uint32_t cmd_id = (words[0] >> 24) & 63;
		if (Op(cmd_id) == Op::SyncFull)
		{
			dump_writer->signal_complete();
			dump_in_command_list = false;
		}
		else
			dump_writer->emit_command(cmd_id, words, num_words);
	}
}

void CommandProcessor::enqueue_command_direct(unsigned, const uint32_t *words)
{
#define OP(x) &CommandProcessor::op_##x
	using CommandFunc = void (CommandProcessor::*)(const uint32_t *words);
	static const CommandFunc funcs[64] = {
		/* 0x00 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x04 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x08 */ OP(fill_triangle), OP(fill_z_buffer_triangle), OP(texture_triangle), OP(texture_z_buffer_triangle),
		/* 0x0c */ OP(shade_triangle), OP(shade_z_buffer_triangle), OP(shade_texture_triangle), OP(shade_texture_z_buffer_triangle),
		/* 0x10 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x14 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x18 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x1c */ nullptr, nullptr, nullptr, nullptr,
		/* 0x20 */ nullptr, nullptr, nullptr, nullptr,
		/* 0x24 */ OP(texture_rectangle), OP(texture_rectangle_flip), OP(sync_load), OP(sync_pipe),
		/* 0x28 */ OP(sync_tile), OP(sync_full), OP(set_key_gb), OP(set_key_r),
		/* 0x2c */ OP(set_convert), OP(set_scissor), OP(set_prim_depth), OP(set_other_modes),
		/* 0x30 */ OP(load_tlut), nullptr, OP(set_tile_size), OP(load_block),
		/* 0x34 */ OP(load_tile), OP(set_tile), OP(fill_rectangle), OP(set_fill_color),
		/* 0x38 */ OP(set_fog_color), OP(set_blend_color), OP(set_prim_color), OP(set_env_color),
		/* 0x3c */ OP(set_combine), OP(set_texture_image), OP(set_mask_image), OP(set_color_image),
	};
#undef OP

	unsigned op = (words[0] >> 24) & 63;
	switch (Op(op))
	{
	case Op::MetaSignalTimeline:
	{
		renderer.flush_and_signal();
		uint64_t val = words[1] | (uint64_t(words[2]) << 32);
		CoherencyOperation signal_op;
		signal_op.timeline_value = val;
		signal_op.draw_seq = renderer.draws_submitted(); // every draw so far went to the GPU above
		timeline_worker.push(std::move(signal_op));
		break;
	}

	case Op::MetaFlush:
	{
		renderer.flush_and_signal_all();
		break;
	}

	case Op::MetaIdle:
	{
		renderer.notify_idle_command_thread();
		break;
	}

	case Op::MetaSetQuirks:
	{
		quirks.u.words[0] = words[1];
		renderer.set_auto_texture_lod(quirks.u.options.auto_texture_lod);
		break;
	}

	case Op::MetaSetSkipUpscaled:
	{
		if (words[1] == 2)
			renderer.prewarm_native_draws();
		else
			renderer.set_skip_upscaled(words[1] != 0);
		break;
	}

	case Op::MetaRaState:
	{
		const bool restore = (words[1] & 1u) != 0;
		const unsigned slot = std::min(words[1] >> 1, RaSlots - 1);
		auto &saved = ra_saved[slot];
		if (!restore)
		{
			saved.scissor_state = scissor_state;
			saved.static_state = static_state;
			saved.depth_blend = depth_blend;
			saved.texture_image = texture_image;
			saved.valid = true;
		}
		else if (saved.valid)
		{
			scissor_state = saved.scissor_state;
			static_state = saved.static_state;
			depth_blend = saved.depth_blend;
			texture_image = saved.texture_image;
		}
		renderer.ra_state(restore, slot);
		break;
	}

	case Op::MetaTileReplace:
	{
		if (words[0] & 32u)
		{
			texpack_grow_run();
			break;
		}
		if (words[0] & 128u)
		{
			texpack_share_run();
			break;
		}
		if (words[0] & 64u)
		{
			// Joey64 forwarded write (forward_upload): words[1] address, words[2] length.
			renderer.forward_host_write(words[1], words[2]);
			break;
		}
		renderer.set_tile_replace(words[0] & 7u, (words[0] & 8u) != 0, words[1], words[2], words[3], (words[0] & 16u) != 0);
		break;
	}

	default:
		if (funcs[op])
			(this->*funcs[op])(words);
		// After the draw is in the renderer's queue (draws_processed; a flush inside the call leaves it out, which
		// only makes its submission's number lower).
		if ((op >= 0x08 && op <= 0x0f) || op == 0x24 || op == 0x25 || op == 0x36)
			worker_draws.store(worker_draws.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
		break;
	}
}

void CommandProcessor::set_quirks(const Quirks &quirks_)
{
	const uint32_t words[2] = {
		uint32_t(Op::MetaSetQuirks) << 24u,
		quirks_.u.words[0],
	};
	enqueue_command_inner(2, words);
}

void CommandProcessor::prewarm_native_draws()
{
	const uint32_t words[2] = {
		uint32_t(Op::MetaSetSkipUpscaled) << 24u,
		2u,
	};
	enqueue_command_inner(2, words);
}

void CommandProcessor::set_skip_upscaled(bool skip)
{
	const uint32_t words[2] = {
		uint32_t(Op::MetaSetSkipUpscaled) << 24u,
		skip ? 1u : 0u,
	};
	enqueue_command_inner(2, words);
}

bool CommandProcessor::ra_prepare(unsigned slot)
{
	if (slot >= RaSlots)
		return false;
	// Buffer sizes are fixed for the life of this processor. Wait for
	// the command worker only on first use of a slot, never for the GPU.
	if (!ra_ready[slot])
	{
		drain_command_ring();
		ra_ready[slot] = renderer.ra_prepare(slot);
		if (!ra_ready[slot])
		{
			static bool logged;
			if (!logged)
				LOGE("Run-ahead: cannot reserve graphics memory for a state.\n");
			logged = true;
		}
	}
	return ra_ready[slot];
}

void CommandProcessor::ra_state(bool restore, unsigned slot)
{
	const uint32_t words[2] = {
		uint32_t(Op::MetaRaState) << 24u,
		(restore ? 1u : 0u) | (slot << 1),
	};
	enqueue_command_inner(2, words);
}

void CommandProcessor::set_vi_register(VIRegister reg, uint32_t value)
{
	vi.set_vi_register(reg, value);
	if (dump_writer)
		dump_writer->set_vi_register(uint32_t(reg), value);
}

void CommandProcessor::begin_vi_register_per_scanline(VideoInterface::PerScanlineRegisterFlags vi_flags)
{
	vi.begin_vi_register_per_scanline(vi_flags);
}

void CommandProcessor::set_vi_register_for_scanline(VideoInterface::PerScanlineRegisterBits reg, uint32_t value)
{
	vi.set_vi_register_for_scanline(reg, value);
}

void CommandProcessor::latch_vi_register_for_scanline(unsigned vi_line)
{
	vi.latch_vi_register_for_scanline(vi_line);
}

void CommandProcessor::end_vi_register_per_scanline()
{
	vi.end_vi_register_per_scanline();
}

void *CommandProcessor::begin_read_rdram()
{
	if (rdram)
		return device.map_host_buffer(*rdram, MEMORY_ACCESS_READ_BIT);
	else
		return nullptr;
}

void CommandProcessor::end_write_rdram()
{
	if (rdram)
		device.unmap_host_buffer(*rdram, MEMORY_ACCESS_WRITE_BIT);
}

void *CommandProcessor::begin_read_hidden_rdram()
{
	return device.map_host_buffer(*hidden_rdram, MEMORY_ACCESS_READ_BIT);
}

void CommandProcessor::end_write_hidden_rdram()
{
	device.unmap_host_buffer(*hidden_rdram, MEMORY_ACCESS_WRITE_BIT);
}

size_t CommandProcessor::get_rdram_size() const
{
	if (is_host_coherent)
		return rdram->get_create_info().size;
	else
		return rdram->get_create_info().size / 2;
}

size_t CommandProcessor::get_hidden_rdram_size() const
{
	return hidden_rdram->get_create_info().size;
}

void *CommandProcessor::get_tmem()
{
	return device.map_host_buffer(*tmem, MEMORY_ACCESS_READ_BIT);
}

void CommandProcessor::idle()
{
	flush();
	wait_for_timeline(signal_timeline());
}

void CommandProcessor::flush()
{
	const uint32_t words[1] = {
		uint32_t(Op::MetaFlush) << 24,
	};
	enqueue_command_inner(1, words);
	if (!single_threaded_processing)
		ring.kick();
}

uint64_t CommandProcessor::signal_timeline()
{
	timeline_value++;

	const uint32_t words[3] = {
		uint32_t(Op::MetaSignalTimeline) << 24,
		uint32_t(timeline_value),
		uint32_t(timeline_value >> 32),
	};
	enqueue_command_inner(3, words);
	if (!single_threaded_processing)
		ring.kick();

	return timeline_value;
}

// Joey64 EXPERIMENT N64_RDP_WAITSTATS=1: time the emulation thread spends draining the command ring (waiting for the
// worker's CPU work) and waiting for timeline values (GPU work), read and reset by the plugin every 300 scanouts.
std::atomic<uint64_t> joey_drain_ns{0}, joey_timeline_ns{0};
std::atomic<uint32_t> joey_timeline_waits{0};
// Every wait for the GPU since start, always counted (the app's stats line splits a frame's emulation time into the
// part spent waiting for the GPU; joey64_rdp_wait_ns, report idea 2, 2026-11-16).
std::atomic<uint64_t> joey_wait_total_ns{0};
// The part of it spent waiting for a free render pass slot (joey64_rdp_slot_wait_ns).
std::atomic<uint64_t> joey_slot_wait_total_ns{0};
// Set on the thread that runs the game (process_commands), so a wait elsewhere isn't counted as its own.
thread_local bool joey_emulation_thread = false;
// Joey64 (thread items, 2026-12-11): the GPU-wait spin set by the app; UINT64_MAX = not set (N64_RDP_WAIT_SPIN_US holds).
std::atomic<uint64_t> joey_spin_set_ns{UINT64_MAX};
extern "C" __attribute__((visibility("default"))) void joey64_rdp_set_wait_spin_us(unsigned us)
{
	joey_spin_set_ns.store(uint64_t(us) * 1000, std::memory_order_relaxed);
}
// Joey64 DEV N64_GPU_TIME=1 (azahar-rf deep dive idea 2, 2026-12-05): the GPU's own time on the RDP's render passes,
// from two timestamps around each (what PARALLEL_RDP_BENCH=1 writes, without its CPU fence timings), summed as the
// frame contexts are recycled (2-3 frames late); joey64_rdp_gpu_ns, for the app's performance hint.
std::atomic<uint64_t> joey_gpu_total_ns{0};
bool joey_gpu_time_on()
{
	static const bool on = getenv("N64_GPU_TIME") && *getenv("N64_GPU_TIME") == '1';
	return on;
}
bool joey_waitstats_on()
{
	static const bool on = getenv("N64_RDP_WAITSTATS") && *getenv("N64_RDP_WAITSTATS") == '1';
	return on;
}
static inline uint64_t joey_now_ns()
{
	return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
	        std::chrono::steady_clock::now().time_since_epoch()).count());
}

void CommandProcessor::wait_for_timeline(uint64_t index)
{
	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (measure_stall_time)
		start_ts = device.write_calibrated_timestamp();
	if (!single_threaded_processing)
	{
		if (!timeline_reached(index))
			ring.note_wait();
		ring.kick();
	}
	const uint64_t joey_t0 = joey_now_ns();
	// Joey64 DEV (2026-12-11): N64_RDP_WAIT_SPIN_US=<n>: poll the timeline for up to n microseconds before the sleeping
	// wait. A thread that sleeps in GPU waits shows the CPU governor less load and runs at a lower clock (Odin 2 Portal,
	// Conker: 2.48 against 3.19 GHz on the prime core when arMLEt's faster task left more of the frame to wait).
	// The app may set it while running (joey64_rdp_set_wait_spin_us, N64_SPIN_SHORT: spin only while frames run short
	// of time); until it does, the environment's value holds.
	static const uint64_t joey_spin_env_ns = [] {
		const char *e = getenv("N64_RDP_WAIT_SPIN_US");
		return e && *e ? uint64_t(strtoul(e, nullptr, 0)) * 1000 : uint64_t(0);
	}();
	const uint64_t joey_spin_live = joey_spin_set_ns.load(std::memory_order_relaxed);
	const uint64_t joey_spin_ns = joey_spin_live == UINT64_MAX ? joey_spin_env_ns : joey_spin_live;
	// N64_RDP_SPIN_MODE (2026-12-12, the Odin 2 Portal Yoshi loss): 0 = the first spin (bare poll, then the locked wait
	// even when the poll saw the value: the fence worker still holds to_main_mutex while it stores, so the emulation
	// thread blocked on that mutex and slept anyway); 1 = a yield hint in the poll and no locked wait once the value is
	// reached (did not help: Yoshi 462 vs 495 off); 2 (default) = as 1 with sched_yield() in the poll, which gives the core
	// back to whatever the poll was keeping off it (Yoshi 498 = off, Perfect Dark's spin gain kept).
	static const int joey_spin_mode = [] {
		const char *e = getenv("N64_RDP_SPIN_MODE");
		return e && *e ? int(strtol(e, nullptr, 0)) : 2;
	}();
	bool joey_spun = false;
	const bool pending = !timeline_reached(index);
	if (pending)
		draw_window().add(DrawWindow::Waits);
	if (joey_spin_ns && pending)
	{
		static bool joey_spin_logged = false;
		if (!joey_spin_logged)
		{
			joey_spin_logged = true;
			LOGI("GPU wait spin mode %d, %u us.\n", joey_spin_mode, unsigned(joey_spin_ns / 1000));
		}
		while (!timeline_reached(index) && joey_now_ns() - joey_t0 < joey_spin_ns)
		{
			if (joey_spin_mode == 2)
				sched_yield();
			else if (joey_spin_mode == 1)
			{
#if defined(__aarch64__) || defined(__arm__)
				__asm__ __volatile__("yield");
#endif
			}
		}
		joey_spun = joey_spin_mode != 0 && timeline_reached(index);
	}
	if (!joey_spun)
		timeline_worker.wait([this, index]() -> bool {
			return thread_timeline_value >= index;
		});
	const uint64_t joey_dt = joey_now_ns() - joey_t0;
	joey_wait_total_ns.fetch_add(joey_dt, std::memory_order_relaxed);
	if (joey_waitstats_on())
	{
		joey_timeline_ns += joey_dt;
		++joey_timeline_waits;
	}
	if (measure_stall_time)
	{
		end_ts = device.write_calibrated_timestamp();
		device.register_time_interval("RDP CPU", std::move(start_ts), std::move(end_ts), "wait-for-timeline");
	}
}

void CommandProcessor::wait_for_draws(uint64_t n, uint64_t index)
{
	if (!single_threaded_processing)
	{
		if (!draws_landed(n) && !timeline_reached(index))
			ring.note_wait();
		ring.kick();
	}
	const uint64_t joey_t0 = joey_now_ns();
	if (!draws_landed(n) && !timeline_reached(index))
		draw_window().add(DrawWindow::Waits);
	timeline_worker.wait([this, n, index]() -> bool {
		return thread_landed_draws >= n || thread_timeline_value >= index;
	});
	const uint64_t joey_dt = joey_now_ns() - joey_t0;
	joey_wait_total_ns.fetch_add(joey_dt, std::memory_order_relaxed);
	if (joey_waitstats_on())
	{
		joey_timeline_ns += joey_dt;
		++joey_timeline_waits;
	}
}

Vulkan::ImageHandle CommandProcessor::scanout(const ScanoutOptions &opts, VkImageLayout target_layout)
{
	Vulkan::QueryPoolHandle start_ts, end_ts;
	drain_command_ring();

	if (dump_writer)
	{
		wait_for_timeline(signal_timeline());
		dump_writer->flush_dram(begin_read_rdram(), rdram_size);
		flush_hidden_dram_to_dump();
		dump_writer->end_frame();
	}

	// Block idle callbacks triggering while we're doing this.
	renderer.lock_command_processing();
	{
		renderer.tick_upscale_growth();
		renderer.flush_and_signal_all();
		if (!is_host_coherent)
		{
			unsigned offset, length;
			vi.scanout_memory_range(offset, length);
			renderer.resolve_coherency_external(offset, length);
		}
	}
	renderer.unlock_command_processing();

	Vulkan::ImageHandle scanout;
	if (!renderer.hold_upscale_picture())
		scanout = vi.scanout(target_layout, opts, renderer.get_upscale());
	// VI fetch can itself be the first use of a new page.
	if (renderer.hold_upscale_picture())
	{
		// The command ring is drained. Waiting inside a draw would wait on its own open command buffer.
		vi.discard_scanout();
		if (renderer.reclaim_upscale_memory())
			device.wait_idle();
		renderer.lock_command_processing();
		renderer.retry_upscale_growth();
		renderer.unlock_command_processing();
		scanout = vi.repeat_scanout(target_layout);
	}
	if (scanout)
		renderer.single_scanout();
	return scanout;
}

Vulkan::ImageHandle CommandProcessor::scanout(const ScanoutOptions &opts)
{
	return scanout(opts, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void CommandProcessor::drain_command_ring()
{
	Vulkan::QueryPoolHandle start_ts, end_ts;
	if (timestamp)
		start_ts = device.write_calibrated_timestamp();
	const uint64_t joey_t0 = joey_waitstats_on() ? joey_now_ns() : 0;
	ring.drain();
	if (joey_t0)
		joey_drain_ns += joey_now_ns() - joey_t0;
	if (timestamp)
	{
		end_ts = device.write_calibrated_timestamp();
		device.register_time_interval("RDP CPU", std::move(start_ts), std::move(end_ts), "drain-command-ring");
	}
}

void CommandProcessor::scanout_async_buffer(VIScanoutBuffer &buffer, const ScanoutOptions &opts)
{
	auto handle = scanout(opts, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	if (!handle)
	{
		buffer.width = 0;
		buffer.height = 0;
		buffer.fence.reset();
		return;
	}

	buffer.width = handle->get_width();
	buffer.height = handle->get_height();

	Vulkan::BufferCreateInfo info = {};
	info.size = buffer.width * buffer.height * sizeof(uint32_t);
	info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.domain = Vulkan::BufferDomain::CachedHost;
	if (!buffer.buffer || buffer.buffer->get_create_info().size < info.size)
		buffer.buffer = device.create_buffer(info);

	auto cmd = device.request_command_buffer();
	cmd->copy_image_to_buffer(*buffer.buffer, *handle, 0, {}, { buffer.width, buffer.height, 1 }, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 });
	cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	             VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);

	buffer.fence.reset();
	device.submit(cmd, &buffer.fence);
}

void CommandProcessor::scanout_sync(std::vector<RGBA> &colors, unsigned &width, unsigned &height,
                                    const ScanoutOptions &opts)
{
	VIScanoutBuffer scanout;
	scanout_async_buffer(scanout, opts);

	if (!scanout.width || !scanout.height)
	{
		width = 0;
		height = 0;
		colors.clear();
		return;
	}

	width = scanout.width;
	height = scanout.height;
	colors.resize(width * height);

	scanout.fence->wait();
	memcpy(colors.data(), device.map_host_buffer(*scanout.buffer, Vulkan::MEMORY_ACCESS_READ_BIT),
	       width * height * sizeof(uint32_t));
	device.unmap_host_buffer(*scanout.buffer, Vulkan::MEMORY_ACCESS_READ_BIT);
}

void CommandProcessor::FenceExecutor::notify_work_locked(const CoherencyOperation &work)
{
	// Release store (upstream parallel-rdp does the same): timeline_reached() reads this with an
	// acquire load from the emulation thread without the worker's lock.
	if (work.timeline_value)
		__atomic_store_n(value, work.timeline_value, __ATOMIC_RELEASE);
	// Operations run in order, so the newest one's draw number covers every draw before it.
	if (work.draw_seq && work.draw_seq > *landed_draws)
		__atomic_store_n(landed_draws, work.draw_seq, __ATOMIC_RELEASE);
}

bool CommandProcessor::FenceExecutor::is_sentinel(const CoherencyOperation &work) const
{
	return !work.fence && !work.timeline_value;
}

static void masked_memcpy(uint8_t * __restrict dst,
                          const uint8_t * __restrict data_src,
                          const uint8_t * __restrict masked_src,
                          size_t size)
{
#if defined(__SSE2__)
	for (size_t i = 0; i < size; i += 16)
	{
		__m128i data = _mm_loadu_si128(reinterpret_cast<const __m128i *>(data_src + i));
		__m128i mask = _mm_loadu_si128(reinterpret_cast<const __m128i *>(masked_src + i));
		_mm_maskmoveu_si128(data, mask, reinterpret_cast<char *>(dst + i));
	}
#elif defined(__aarch64__)
	// Copies are whole pages (multiples of 16 bytes). Fully masked or empty 16-byte blocks are the common case.
	for (size_t i = 0; i < size; i += 16)
	{
		uint8x16_t mask = vld1q_u8(masked_src + i);
		if (vminvq_u8(mask))
			vst1q_u8(dst + i, vld1q_u8(data_src + i));
		else if (vmaxvq_u8(mask))
		{
			for (unsigned j = 0; j < 16; j++)
				if (masked_src[i + j])
					dst[i + j] = data_src[i + j];
		}
	}
#else
	auto * __restrict data32 = reinterpret_cast<const uint32_t *>(data_src);
	auto * __restrict mask32 = reinterpret_cast<const uint32_t *>(masked_src);
	auto * __restrict dst32 = reinterpret_cast<uint32_t *>(dst);
	auto size32 = size >> 2;

	for (size_t i = 0; i < size32; i++)
	{
		auto mask = mask32[i];
		if (mask == ~0u)
		{
			dst32[i] = data32[i];
		}
		else if (mask)
		{
			// Fairly rare path.
			for (unsigned j = 0; j < 4; j++)
				if (masked_src[4 * i + j])
					dst[4 * i + j] = data_src[4 * i + j];
		}
	}
#endif
}

void CommandProcessor::FenceExecutor::perform_work(CoherencyOperation &work)
{
	if (work.fence)
		work.fence->wait();

	if (work.unlock_cookie)
		work.unlock_cookie->fetch_sub(1, std::memory_order_relaxed);

	// Joey64 (N64_PD_ZOLD): a depth snapshot asked for at this signal.
	if (game && work.timeline_value && snap_on.load(std::memory_order_acquire))
		snapshot_take(work.timeline_value);

	if (work.src)
	{
		// Forwarded writes: see forward_register. The lock is taken only while forwarding is on (set before any work).
		std::unique_lock<std::mutex> forward_hold(forward_lock, std::defer_lock);
		const bool forwarding = game && forward_on.load(std::memory_order_acquire);
		if (forwarding)
		{
			forward_hold.lock();
			// This copy-back belongs to the work before the next timeline value this worker reaches.
			const uint64_t reached = *value;
			forward_list.erase(std::remove_if(forward_list.begin(), forward_list.end(),
			                                  [reached](const ForwardRange &r) { return r.value <= reached; }),
			                   forward_list.end());
		}
		uint64_t bytes = 0;
		for (auto &copy : work.copies)
		{
			bytes += copy.size;
			auto *mapped_data = static_cast<uint8_t *>(device->map_host_buffer(*work.src, MEMORY_ACCESS_READ_BIT, copy.src_offset, copy.size));
			auto *mapped_mask = static_cast<uint8_t *>(device->map_host_buffer(*work.src, MEMORY_ACCESS_READ_BIT, copy.mask_offset, copy.size));
			if (forwarding && keep_on)
			{
				for (size_t at = 0; at < copy.size; at += 0x1000)
				{
					const size_t p = (copy.dst_offset + at) >> 12;
					if (p >= keep_pages || !keep_page[p].load(std::memory_order_acquire))
						continue;
					const size_t n = std::min<size_t>(0x1000, copy.size - at);
					masked_memcpy(keep_live + copy.dst_offset + at, mapped_data + at, mapped_mask + at, n);
					masked_memcpy(keep_mask + copy.dst_offset + at, mapped_mask + at, mapped_mask + at, n);
					if (!keep_dirty[p])
					{
						keep_dirty[p] = true;
						keep_dirty_list.push_back(uint32_t(p));
					}
				}
			}
			if (forwarding && !forward_list.empty())
			{
				const size_t lo = copy.dst_offset, hi = copy.dst_offset + copy.size;
				bool copied = false;
				for (auto &r : forward_list)
				{
					size_t a = std::max<size_t>(lo, r.addr), b = std::min<size_t>(hi, size_t(r.addr) + r.len);
					if (a >= b)
						continue;
					if (!copied)
					{
						forward_mask_tmp.assign(mapped_mask, mapped_mask + copy.size);
						copied = true;
					}
					uint64_t n = 0;
					for (size_t i = a - lo; i < b - lo; i++)
					{
						n += forward_mask_tmp[i] != 0;
						forward_mask_tmp[i] = 0;
					}
					forward_masked.fetch_add(n, std::memory_order_relaxed);
				}
				if (copied)
					mapped_mask = forward_mask_tmp.data();
			}
			masked_memcpy(work.dst + copy.dst_offset, mapped_data, mapped_mask, copy.size);
			for (unsigned i = 0; i < copy.counters; i++)
			{
				unsigned val = copy.counter_base[i].fetch_sub(1, std::memory_order_release);
				(void)val;
				assert(val > 0);
			}
		}

		// Payload covered by the copy-back mask, excluding the mask itself.
		draw_window().add(DrawWindow::ReadBytes, bytes);
#ifdef __SSE2__
		_mm_mfence();
#endif
	}

	// Kept pictures: a signal means every draw before it has landed.
	if (game && work.timeline_value && keep_on.load(std::memory_order_acquire))
	{
		std::lock_guard<std::mutex> hold(forward_lock);
		for (uint32_t p : keep_dirty_list)
		{
			memcpy(keep_done + (size_t(p) << 12), keep_live + (size_t(p) << 12), 0x1000);
			memcpy(keep_done_mask + (size_t(p) << 12), keep_mask + (size_t(p) << 12), 0x1000);
			keep_value[p] = work.timeline_value;
			keep_dirty[p] = false;
		}
		keep_dirty_list.clear();
	}
}

void CommandProcessor::enqueue_coherency_operation(CoherencyOperation &&op)
{
	timeline_worker.push(std::move(op));
}
}
