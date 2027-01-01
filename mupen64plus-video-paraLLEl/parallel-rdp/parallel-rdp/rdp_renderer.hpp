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

#pragma once

#include <atomic>
#include <functional>
#include "exact_depth.hpp"
#include "upscale_growth.hpp"
#include "rdp_data_structures.hpp"
#include "../../joey/tile_hide.h"
#include "../../joey/tile_cover.h"
#include "../../joey/pass_size.h"
#include "../../joey/build_parts.h"
#include "../../joey/seen_shaders.h"
#include "device.hpp"
#include "rdp_common.hpp"
#include "worker_thread.hpp"
#include <unordered_set>
#include <thread>
#include <memory>

namespace RDP
{
// Joey64 (rf1-1217): the import warm-up's known pipelines add the super-sampled read-back passes (rdp_renderer.cpp).
extern bool joey_known_extended;
// Joey64 (2026-12-19, S1 checkpoint): the warm-up's snap programs: 1 with the rest (as S1), 0 left out, 2 alone.
extern int joey_snap_phase;
extern std::atomic<unsigned> joey_warm_more;
bool joey_warm_stop_was_asked();
extern std::atomic<bool> joey_warm_ckpt_ready;
// Joey64 (2026-12-19): the import warm-up was stopped early by joey64_rdp_warm_stop (rdp_renderer.cpp).
bool joey_warm_was_stopped();
extern std::function<bool()> joey_warm_checkpoint;
struct CoherencyOperation;

struct SyncObject
{
	Vulkan::Fence fence;
};

enum class FBFormat : uint32_t
{
	I4 = 0,
	I8 = 1,
	RGBA5551 = 2,
	IA88 = 3,
	RGBA8888 = 4
};

enum class UploadMode : uint32_t
{
	Tile = 0,
	TLUT = 1,
	Block = 2
};

struct LoadTileInfo
{
	uint32_t tex_addr;
	uint32_t tex_width;
	uint16_t slo, tlo, shi, thi;
	TextureFormat fmt;
	TextureSize size;
	UploadMode mode;
};

class CommandProcessor;

struct RendererOptions
{
	Upscale upscaling;
	bool super_sampled_readback = false;
	bool super_sampled_readback_dither = false;
	// The device has no storageBuffer8BitAccess: use the NO_STORAGE_8BIT
	// shader variants, whose hidden RDRAM is 16 bits per entry.
	bool no_storage_8bit = false;
	// No storageBuffer16BitAccess either: NO_STORAGE_16BIT variants, hidden
	// RDRAM and coverage 32 bits per entry. Implies no_storage_8bit.
	bool no_storage_16bit = false;
	// Joey64: only what naming this scale's pipelines takes (CommandProcessor's shaders-only constructor): none of the buffers.
	bool shaders_only = false;
};

enum class ValidationError
{
	Fill4bpp,
	LoadTile4bpp,
	InvalidMultilineLoadTlut,
	FillDepthTest,
	FillDepthWrite,
	FillImageReadEnable,
	Copy32bpp
};

class ValidationInterface
{
public:
	virtual ~ValidationInterface() = default;
	// Validation errors may be called from a thread as errors are encountered.
	// Reports situations that would cause fatal error on a real RDP.
	// We only opt to report these situations rather than deliberately crashing the renderer.
	// Handling crashes is only relevant during development of N64 homebrew.
	virtual void report_rdp_crash(ValidationError err, const char *msg) = 0;
};

// Joey64: called every few seconds during the Preparing graphics wait (rdp.cpp saves the pipeline cache there).
extern void (*joey_prepare_tick)();

// Joey64: a render pass's own working state (the depth-blend box, the tile bounds, the flush tags), one per Renderer:
// as file statics the interpolation build's second processor shared them with the main one, so a pass could dispatch
// the other's box (2026-12-18, single-frame framebuffer differences on the Flip and the Odin 3 Portal).
struct JoeyPass
{
	int box_x0 = 0, box_y0 = 0, box_x1 = 0, box_y1 = 0;
	bool box_any = false;
	unsigned tm_last_tiles = 0;
	unsigned tm_state_bound[Limits::MaxStaticRasterizationStates] = {};
	int flush_tag = 0, need_flush_why = 0;
};

class Renderer : public Vulkan::DebugChannelInterface
{
public:
	mutable JoeyPass joey_pass;   // (need_flush, a const member, notes why it flushes)
	explicit Renderer(CommandProcessor &processor);
	~Renderer();
	void set_device(Vulkan::Device *device);

	void set_validation_interface(ValidationInterface *iface);

	// If coherent is false, RDRAM is a buffer split into data in lower half and writemask state in upper half, each part being size large.
	// offset must be 0 in this case.
	void set_rdram(Vulkan::Buffer *buffer, uint8_t *host_rdram, size_t offset, size_t size, bool coherent);
	void set_hidden_rdram(Vulkan::Buffer *buffer);
	void set_tmem(Vulkan::Buffer *buffer);
	void enable_native_strip(bool math) { native_strip = true; native_math = math; }
	void enable_native_blend() { native_blend = true; }
	// N64_RDP_NATIVE_BLEND=4: the bank keeps its programs; these run only for a pass with a primitive the blend shortcuts
	// take, and for raster states marked for the strip shortcuts.
	void init_group(Vulkan::Program *program);
	void init_pack(int module);
	void init_fine_blend(bool small_depth);
	void set_native_programs(Vulkan::Program *raster, Vulkan::Program *depth) { native_raster = raster; native_depth = depth; }
	void set_shader_bank(const ShaderBank *bank);
	void set_single_bank(unsigned bank);
	void configure_depth_maps();
	ExactDepth::Variant depth_map_variant() const { return depth_variant; }
	void start_depth_maps(const uint32_t *bits)
	{
		for (unsigned i = 0; i < ExactDepth::Words; i++)
			depth_bits[i].store(bits[i], std::memory_order_relaxed);
		depth_started.store(true, std::memory_order_release);
	}
	unsigned depth_map_bits(unsigned i) const { return depth_bits[i].load(std::memory_order_relaxed); }
	void single_scanout()
	{
		if (single_enabled && single_frames.load(std::memory_order_relaxed) < 120)
			single_frames.fetch_add(1, std::memory_order_relaxed);
	}

	// Joey64 texture packs. set_texpack: the TEXPACK shaders and the replacement texel buffer (RGBA8, host-visible,
	// written by the pack loader); with both set, every draw runs the TEXPACK shaders. set_tile_replace: the replacement
	// the next draws use for this tile (present false = none); it rides in the tile's TileInfo (load_tile_info.h).
	Vulkan::Program *warm_pack_rasterizer = nullptr; // additional program in the library warm-up only
	void set_texpack(const TexpackShaderBank *bank, Vulkan::BufferHandle texels, Vulkan::LinearHostImageHandle image,
	                 bool image_programs_only = false);
	void set_tile_replace(uint32_t tile, bool present, uint32_t offset, uint32_t size, uint32_t orig, bool mips = false);
	bool tile_replaced(uint32_t tile) const { return tile_replace[tile & 7].bits[3] != 0; }
	void set_auto_texture_lod(bool enable) { auto_texture_lod = enable; }
	const TileInfo &get_tile(uint32_t tile) const { return tiles[tile & 7]; }

	bool init_renderer(const RendererOptions &options);

	// A list record whose program this run never binds (the ubershader without caps.ubershader).
	bool program_unused_this_run(const Vulkan::Program *program) const;

	// Hands the compute pipelines an earlier run listed to the pipeline worker:
	// first those a draw cannot do without, then the rasterizer variants a draw
	// can replace with the ubershader meanwhile. Counts both kinds. Call after
	// init_renderer, before any command is processed.
	void build_pipelines_ahead(const Vulkan::PipelineRecord *records, size_t count,
	                           unsigned &num_urgent, unsigned &num_background);
	// Joey64: with pre-build off, only the general rasterizers go to the worker (find_generals). False: none is missing.
	bool build_generals_ahead();
	void build_first_draws(); // at the end of the first frame
	// Returns once the worker has built the first kind.
	void wait_pipelines_ahead();
	// Pre-build off (no launch wait): compile threads may go idle from load (N64_COMPILE_IDLE only).
	void allow_idle_compiles();
	// Joey64, a shaders-only renderer: the known pipelines go to the worker, first those a game that draws with [blends]
	// (used_blends) needs at this scale, and the variants of what the play draws with (seen_shaders). False when there is
	// nothing to build. shaders_ready: the needed ones were tried; shaders_enough: those but for the play's own variants,
	// which the general programs stand in for; shaders_done: all of them, or what was in hand when drop_shaders came.
	bool queue_shaders(uint32_t blends, unsigned &needed, unsigned &rest);
	bool shaders_ready() const { return build_parts.ready(); }
	bool shaders_enough() const { return build_parts.enough(); }
	bool shaders_done() const { return build_parts.all(); }
	// How many of the needed ones the driver gave no pipeline for (drawing with one tries it again).
	unsigned shaders_failed() const { return pipelines_failed.load(std::memory_order_acquire); }
	void drop_shaders() { pipeline_worker_stop.store(true, std::memory_order_release); }
	bool pause_shaders(bool hold)
	{
		if (!pipeline_worker || (!hold && !shaders_paused))
			return true;
		// A pending early rasterizer may be waited for by a draw.
		if (hold && cbef_early_key.load(std::memory_order_acquire))
			return false;
		shaders_paused = hold;
		return pipeline_worker->pause(hold);
	}
	// The depth blends drawn so far: bit (format * 2 + 1 with depth at the colour address).
	uint32_t used_blends() const { return blends_used.load(std::memory_order_relaxed); }
	// Joey64 (2026-12-17, pipeline warm-up without a game): waits for every queued build, with [helpers] more threads.
	unsigned wait_all_pipelines(unsigned helpers);

	// setup may be mutated to apply various fixups to triangle setup.
	void draw_flat_primitive(TriangleSetup &setup);
	// Joey64: a fill rectangle (raw 10.2 coordinates, yl with its low bits set) over whole rows of a 16-bit image in one
	// colour, with nothing waiting to be drawn, is written at once with buffer fills; false: draw it as before.
	bool fill_rectangle_fast(uint32_t xh, uint32_t yh, uint32_t xl, uint32_t yl);
	void draw_shaded_primitive(TriangleSetup &setup, const AttributeSetup &attr);

	void set_color_framebuffer(uint32_t addr, uint32_t width, FBFormat fmt);
	void set_depth_framebuffer(uint32_t addr);

	void set_scissor_state(const ScissorState &state);
	void set_static_rasterization_state(const StaticRasterizationState &state);
	void set_depth_blend_state(const DepthBlendState &state);

	void set_tile(uint32_t tile, const TileMeta &info);
	void set_tile_size(uint32_t tile, uint32_t slo, uint32_t shi, uint32_t tlo, uint32_t thi);
	void load_tile(uint32_t tile, const LoadTileInfo &info);
	void load_tile_iteration(uint32_t tile, const LoadTileInfo &info, uint32_t tmem_offset);

	void set_blend_color(uint32_t color);
	void set_fog_color(uint32_t color);
	void set_env_color(uint32_t color);
	void set_primitive_color(uint8_t min_level, uint8_t prim_lod_frac, uint32_t color);
	void set_fill_color(uint32_t color);
	void set_primitive_depth(uint16_t prim_depth, uint16_t prim_dz);
	void set_enable_primitive_depth(bool enable);
	void set_convert(uint16_t k0, uint16_t k1, uint16_t k2, uint16_t k3, uint16_t k4, uint16_t k5);
	void set_color_key(unsigned component, uint32_t width, uint32_t center, uint32_t scale);

	// Called when the command thread has not seen any activity in a given period of time.
	// This is useful so we don't needlessly queue up work when we might as well kick it to the GPU.
	void notify_idle_command_thread();
	void flush_and_signal(bool sync_full = false);
	// Joey64 (N64_AGUARD_READ=3): the draw number every draw up to which has gone to the GPU with its copy-back.
	uint64_t draws_submitted() const { return submitted_draws; }
	// flush_and_signal before the picture is read (its own tag in the pass log).
	void flush_and_signal_all();
	// Joey64 run-ahead: no upscaled pass while set (the frame's picture is never shown); the native pass still runs.
	void set_skip_upscaled(bool skip);
	// Joey64 run-ahead: keep the RDP's own state (CommandProcessor::ra_state) or put it back.
	bool ra_prepare(unsigned slot);
	void ra_state(bool restore, unsigned slot = 0);

	int resolve_shader_define(const char *name, const char *define) const;

	void resolve_coherency_external(unsigned offset, unsigned length);
	// Joey64 (N64_AGUARD_FORWARD, 2026-12-09): in stream order, after the work recorded so far, the host's bytes
	// [addr, addr + len) go into the GPU's RDRAM and their write-mask bytes are cleared, so a later pass reads them
	// and no later copy-back writes the GPU's older bytes over them. The async guard forwards an RSP DMA this way
	// instead of waiting for the GPU (CommandProcessor::forward_write).
	void forward_host_write(uint32_t addr, uint32_t len);
	void submit_update_upscaled_domain_external(Vulkan::CommandBuffer &cmd,
	                                            unsigned addr, unsigned pixels, unsigned pixel_size_log2);
	unsigned get_scaling_factor() const; // the larger of across and down
	Upscale get_upscale() const;

	// Joey64 debug (N64_RDP_SMART_MASKCHECK=1): the GPU copy's byte write mask (rdram_size bytes), when RDRAM's GPU
	// copy can be mapped (not host-imported); else nullptr. Read only.
	const uint8_t *debug_write_mask();

	const Vulkan::Buffer *get_upscaled_rdram_buffer() const;
	// Joey64: the upscaled RDRAM copies in the flat layout (every page mapped in order; shaders' JOEY_UP_FLAT).
	bool sample_major() const { return use_planes; }

	// Joey64 DEV N64_RDP_TEXEL_DATA: set 0's triangle, attribute, derived, span offset, span, TMEM and tile bindings
	// as typed texel buffers in the rasterizer.
	static constexpr uint32_t TexelDataMask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 8);
	static bool texel_data_wanted();
	bool init_texel_data();
	bool joey_upscale_flat() const { return joey_up_flat; }
	bool hold_upscale_picture() const { return upscale_growth.hold(); }
	bool reclaim_upscale_memory() const { return upscale_growth.reclaim(); }
	void tick_upscale_growth() { upscale_growth.tick(); }
	void retry_upscale_growth();
	void init_tile_hide();
	const Vulkan::Buffer *get_upscaled_hidden_rdram_buffer() const;

	void lock_command_processing();
	void unlock_command_processing();

private:
	CommandProcessor &processor;
	Vulkan::Device *device = nullptr;
	Vulkan::Buffer *rdram = nullptr;
	ValidationInterface *validation_iface = nullptr;

	Vulkan::BufferHandle upscaling_reference_rdram;
	Vulkan::BufferHandle upscaling_multisampled_rdram;
	Vulkan::BufferHandle joey_write_mask;    // super-sampled write masks, set 0 binding 9 (memory_interfacing.h)
	Vulkan::BufferHandle upscaling_multisampled_hidden_rdram;

	void validate_draw_state() const;

	struct
	{
		uint8_t *host_rdram = nullptr;
		Vulkan::BufferHandle staging_rdram;
		Vulkan::BufferHandle staging_readback;
		std::unique_ptr<std::atomic_uint32_t[]> pending_writes_for_page;
		std::vector<uint32_t> page_to_direct_copy;
		std::vector<uint32_t> page_to_masked_copy;
		std::vector<uint32_t> page_to_pending_readback;
		unsigned num_pages = 0;
		unsigned staging_readback_pages = 0;
		unsigned staging_readback_index = 0; // Ringbuffer the readbacks.
		// RDRAM's GPU copy is mapped in cached, coherent memory: an upload compares
		// each page with the GPU copy first and skips the pages that are the same.
		bool compare_before_upload = false;
	} incoherent;
	void upload_pages_compared(unsigned index, unsigned count);

	size_t rdram_offset = 0;
	size_t rdram_size = 0;
	bool is_host_coherent = false;
	Vulkan::Buffer *hidden_rdram = nullptr;
	Vulkan::Buffer *tmem = nullptr;
	bool native_blend = false;
	bool native_strip = false;
	bool native_math = false;
	Vulkan::Program *native_raster = nullptr;
	// Packed shading (pack.inc): eight covered 4x2 blocks a workgroup at 1x, on the Adreno 610 and 613.
	static constexpr VkDeviceSize PackRecordBytes = 64; // a tile record has at most eight blocks of 8 bytes
	static constexpr VkDeviceSize PackPlainArgs = 16 * Limits::MaxStaticRasterizationStates;
	Vulkan::Program *pack_args = nullptr, *pack_blocks = nullptr, *pack_raster = nullptr;
	Vulkan::BufferHandle pack_groups, pack_list, pack_report;
	// The GPU's choices come back some passes later: a state it left plain isn't listed for its next PackSkip uses.
	static constexpr unsigned PackReports = 32, PackSkip = 32;
	uint64_t pack_asked[PackReports][Limits::MaxStaticRasterizationStates] = {};
	unsigned pack_report_index = 0;
	std::unordered_map<uint64_t, unsigned> pack_skip;
	void read_pack_report();
	unsigned pack_min = 0, pack_limit = 80, pack_every = 3000, pack_seen[4] = {};
	void set_raster_state_constants(Vulkan::CommandBuffer &cmd, const StaticRasterizationState &state);
	uint64_t prepare_pack(Vulkan::CommandBuffer &cmd);
	void dispatch_pack(Vulkan::CommandBuffer &cmd, unsigned i);
	Vulkan::Program *native_depth = nullptr;
	uint32_t native_prims = 0; // in the pass being recorded
	// N64_RDP_SIMPLE_BLEND_AT, above 1x: shaders/simple_blend.h's path for the simple blends.
	bool simple_blend = false;
	uint32_t simple_prims = 0; // in the pass being recorded
	uint64_t simple_count[4] = {}; // passes: with one, all; primitives: taken, all
	uint8_t simple_blend_of(const DepthBlendState &state) const;
	const uint32_t *upscaled_blend_code(unsigned kind, unsigned storage, size_t &size) const;
	uint64_t native_count[6] = {}; // passes: with a match, all; states: marked, all; primitives: matching, all
	bool math_seen = false;
	bool horizontal_seen = false;
	unsigned blend_seen = 0;
	const ShaderBank *shader_bank = nullptr;
	const ShaderBank *stock_bank = nullptr;
	bool ge8300 = false;
	std::unique_ptr<ShaderBank> full_tile_bank;
	std::unique_ptr<ShaderBank> half_tile_bank;
	bool half_tiles() const { return half_tile_bank && shader_bank == half_tile_bank.get(); }
	unsigned group_height() const { return half_tiles() ? 4u : ImplementationConstants::TileHeight; }
	const TexpackShaderBank *texpack_bank = nullptr;
	Vulkan::Program *typed_pack_image = nullptr, *typed_pack_blocks = nullptr;
	void init_pack_image(const TexpackShaderBank &bank);
	Vulkan::Program *image_rasterizer() const;
	uint32_t pack_tile_bits(const TriangleSetup &setup, const StaticRasterizationState &state) const;
	bool pack_image_programs_only = false; // shaders-only processor has no image to bind
	Vulkan::BufferHandle texpack_texels;
	Vulkan::LinearHostImageHandle texpack_image; // set: the _img shaders sample it at binding 13 instead
	struct TileReplace
	{
		uint32_t bits[4]; // upper 20 bits of slo, shi, tlo, thi (0 = no replacement)
	} tile_replace[Limits::MaxNumTiles] = {};

	bool init_caps();
	void init_blender_lut();
	bool init_buffers(const RendererOptions &options);
	bool init_internal_upscaling_factor(const RendererOptions &options);

	struct
	{
		uint32_t addr = 0;
		uint32_t depth_addr = 0;
		uint32_t width = 0;
		uint32_t deduced_height = 0;
		uint32_t depth_write_height = 0; // the lowest row + 1 a depth-writing primitive reached (gopher64 6ee5c1132)
		FBFormat fmt = FBFormat::I8;
		bool depth_write_pending = false;
		bool color_write_pending = false;
	} fb;

	struct StreamCaches
	{
		ScissorState scissor_state = {};
		StaticRasterizationState static_raster_state = {};
		DepthBlendState depth_blend_state = {};

		StateCache<StaticRasterizationState, Limits::MaxStaticRasterizationStates> static_raster_state_cache;
		StateCache<DepthBlendState, Limits::MaxDepthBlendStates> depth_blend_state_cache;
		StateCache<TileInfo, Limits::MaxTileInfoStates> tile_info_state_cache;

		StreamCache<TriangleSetup, Limits::MaxPrimitives> triangle_setup;
		StreamCache<ScissorState, Limits::MaxPrimitives> scissor_setup;
		StreamCache<AttributeSetup, Limits::MaxPrimitives> attribute_setup;
		StreamCache<DerivedSetup, Limits::MaxPrimitives> derived_setup;
		StreamCache<InstanceIndices, Limits::MaxPrimitives> state_indices;
		StreamCache<SpanInfoOffsets, Limits::MaxPrimitives> span_info_offsets;
		StreamCache<SpanInterpolationJob, Limits::MaxSpanSetups> span_info_jobs;

		std::vector<UploadInfo> tmem_upload_infos;
		unsigned max_shaded_tiles = 0;
		// Joey64: the same bound split per static raster state (packed tile work list, 2026-12-12).
		uint32_t state_tiles[Limits::MaxStaticRasterizationStates] = {};
        uint8_t snap_states[Limits::MaxStaticRasterizationStates] = {};
		Vulkan::CommandBufferHandle cmd;
	} stream;

	void ensure_command_buffer();

	// Joey64 DEV N64_RDP_TILE_HIDE=1 (joey/tile_hide.h): shading jobs hidden behind a nearer triangle of the same pass.
	Vulkan::Program *hide_program = nullptr;
	// Lean binning (joey/pass_size.h): the coarse masks are cleared ahead of a pass, so its binning leaves early for groups
	// no primitive touches.
	Vulkan::Program *lean_program = nullptr, *lean_hide_program = nullptr, *coarse_clear_program = nullptr;
	void submit_coarse_clear(Vulkan::CommandBuffer &cmd, bool upscale);
	TileHide hide;
	// Joey64 DEV N64_RDP_TILE_COVER=8|4|2 (joey/tile_cover.h): shading jobs a later triangle of the pass surely paints over.
	TileCover cover;
	unsigned cover_px = 0; // a cell's side in native pixels, 0: off
	unsigned hide_share = 0; // N64_RDP_TILE_HIDE_SHARE=<percent>: beside the cover the list rests below this many jobs per 100 primitives
	bool skip_hide_add = false; // N64_RDP_SKIP_HIDE_ADD=1, a test switch: with the cover on, the tile hide list takes nothing
	uint64_t cover_count[4] = {}; // passes, passes with a list, CPU ns (N64_RDP_TILE_HIDE=2), primitives
	unsigned cover_rest = 0, cover_look = 32, cover_seen = 0;
	uint64_t cover_from[2] = {};
	// N64_RDP_TILE_COVER_SKIP: a frame's passes by their place in it; the ones that had nothing to leave out aren't noted for as
	// many frames as the switch says. The last place stands for all after it and is always looked at.
	unsigned cover_skip = 0, cover_place = 0;
	uint8_t cover_skips[64] = {};
	uint64_t cover_pass_from[2] = {}, cover_skipped = 0;
	void next_tile_cover(bool nonempty);
	bool cover_on() const { return cover_px && !cover_rest && !cover_skips[cover_place]; }
	std::vector<uint32_t> hide_words;
	bool hide_used = false; // the pass's drops reached a binning dispatch
	Vulkan::BufferHandle hide_buffers[Limits::MaxSyncStates];
	uint64_t hide_count[5] = {}; // passes, passes that used it, jobs offered in those, CPU ns, primitives
	bool hide_time = false; // N64_RDP_TILE_HIDE=2: time the CPU side too
	// A game that offers under 1 job per 20 primitives over 32 passes goes without for 256.
	uint32_t hide_seen_passes = 0, hide_seen_prims = 0, hide_seen_drops = 0, hide_rest = 0, hide_pass_prims = 0;
	uint32_t hide_look = 32, hide_next_rest = 256; // passes looked at before deciding, and how long the next rest is
	// Each pass's list, made once: the native pass and the upscaled one both read it.
	bool hide_listed[Limits::MaxSyncStates] = {};
	bool hide_pass_listed = false;
	uint64_t hide_upscaled = 0;
	bool list_tile_hide();
	bool tile_hide_listed();
	bool submit_tile_hide(Vulkan::CommandBuffer &cmd, bool upscale);
	void next_tile_hide(bool nonempty);
	uint32_t tile_hide_memory(bool upscale) const;
	bool auto_texture_lod = false;
	TileInfo tiles[Limits::MaxNumTiles];
	Vulkan::BufferHandle tmem_instances;
	Vulkan::BufferHandle span_setups;
	bool texel_data = false;
	bool single_enabled = false, single_started = false;
	unsigned single_bank = 0;
	std::atomic_uint single_frames{0};
	struct SingleFallback
	{
		Vulkan::Program *source = nullptr, *helper = nullptr;
		uint64_t hash = 0;
		unsigned hits = 0;
	};
	SingleFallback single_fallback[3];
	void queue_single_fallbacks(Vulkan::CommandBuffer &cmd, bool upscaling);
	Vulkan::BufferViewHandle texel_spans, texel_tmem, texel_tmem_instances;
	Vulkan::BufferHandle blender_divider_lut_buffer;
	Vulkan::BufferViewHandle blender_divider_buffer;

	Vulkan::BufferHandle tile_binning_buffer;
	Vulkan::BufferHandle tile_binning_buffer_coarse;

	Vulkan::BufferHandle indirect_dispatch_buffer;
	Vulkan::BufferHandle tile_work_list;
	// Joey64 packed tile work list (2026-12-12): each raster state's slice starts at joey_work_base[i] entries
	// (prefix sums of stream.state_tiles, aligned), so the list holds max_num_tile_instances entries in all, not 64 times that.
	uint32_t joey_work_base[Limits::MaxStaticRasterizationStates + 1] = {};
	uint32_t joey_work_align = 1;
	bool joey_work_packed = true;
	bool joey_indirect_cleared = false;
	void joey_write_work_bases(Vulkan::CommandBuffer &cmd);

	// Joey64 paged upscaled RDRAM (2026-12-13, shaders/joey_upscale_pages.h): the upscaled colour and hidden buffers hold
	// only the 16 KB RDRAM pages a pass has written (slots handed out in order, never freed), not all of RDRAM per sample.
	// joey_upscale_map marks pages (CPU side); joey_upscale_flush grows the buffers and writes the header in a command
	// buffer, and runs before any GPU use of them. Dev N64_UPSCALE_PAGED=0: every page mapped at the start (the old memory).
	std::vector<uint32_t> joey_up_header;   // word 0 capacity, word 1 + page the slot (0: the scratch slot)
	uint32_t joey_up_pages = 0;             // RDRAM pages
	uint32_t joey_up_cap = 0;               // slots the buffers hold (slot 0 is the scratch slot)
	uint32_t joey_up_cap_max = 0;           // slots the storage buffer range allows
	uint32_t joey_up_used = 0;              // slots handed out, slot 0 included
	uint32_t joey_up_hidden_entry = 1;      // hidden RDRAM bytes per 16-bit half-word
	bool joey_up_dirty = false;
	UpscaleGrowth upscale_growth;
	unsigned joey_up_test_failures = 0;
	bool use_planes = false;
	bool joey_up_flat = false;               // flat layout: plain RDRAM planes, no header or scratch, no page lookups
	bool joey_up_create(uint32_t cap);
	void joey_upscale_map(uint32_t addr, uint32_t bytes);
	void joey_upscale_flush(Vulkan::CommandBuffer &cmd, uint32_t retry = 0);
	// Colour-buffer byte offset of sample s's plane at slot; the hidden buffer's is joey_up_hidden_offset.
	VkDeviceSize joey_up_color_offset(unsigned s, uint32_t slot) const;
	VkDeviceSize joey_up_hidden_offset(unsigned s, uint32_t slot) const;
	// The run of consecutive slots from the page holding addr: its first slot and the pages it covers through addr+bytes
	// (fewer when the slots break off).
	uint32_t joey_up_run(uint32_t addr, uint32_t bytes, uint32_t &first_slot) const;
	Vulkan::BufferHandle per_tile_offsets;
	Vulkan::BufferHandle per_tile_shaded_color;
	Vulkan::BufferHandle per_tile_shaded_depth;
	Vulkan::BufferHandle per_tile_shaded_shaded_alpha;
	Vulkan::BufferHandle per_tile_shaded_coverage;

	struct MappedBuffer
	{
		Vulkan::BufferHandle buffer;
		bool is_host = false;
	};

	struct RenderBuffers
	{
		bool init(Vulkan::Device &device, Vulkan::BufferDomain domain, RenderBuffers *borrow);
		static MappedBuffer create_buffer(Vulkan::Device &device, Vulkan::BufferDomain domain, VkDeviceSize size, MappedBuffer *borrow);

		MappedBuffer triangle_setup;
		MappedBuffer attribute_setup;
		MappedBuffer derived_setup;
		MappedBuffer scissor_setup;

		MappedBuffer static_raster_state;
		MappedBuffer depth_blend_state;
		MappedBuffer tile_info_state;

		MappedBuffer state_indices;
		MappedBuffer span_info_offsets;

		MappedBuffer span_info_jobs;
		Vulkan::BufferViewHandle span_info_jobs_view;
		Vulkan::BufferViewHandle texel_triangle, texel_attribute, texel_derived, texel_offsets, texel_tile;
	};

	struct RenderBuffersUpdater
	{
		VkDeviceSize init(Vulkan::Device &device); // the bytes it took, 0 with nothing kept when there was no memory
		void upload(Vulkan::Device &device, const StreamCaches &caches, Vulkan::CommandBuffer &cmd);

		template <typename Cache>
		void upload(Vulkan::CommandBuffer &cmd, Vulkan::Device &device,
		            const MappedBuffer &gpu, const MappedBuffer &cpu, const Cache &cache, bool &did_upload);

		RenderBuffers cpu, gpu;
		VkDeviceSize bytes = 0;
	};

	struct InternalSynchronization
	{
		Vulkan::Fence fence;
	};

	struct Constants
	{
		uint32_t blend_color = 0;
		uint32_t fog_color = 0;
		uint32_t env_color = 0;
		uint32_t primitive_color = 0;
		uint32_t fill_color = 0;
		uint8_t min_level = 0;
		uint8_t prim_lod_frac = 0;
		int32_t prim_depth = 0;
		uint16_t prim_dz = 0;
		uint16_t convert[6] = {};

		uint16_t key_width[3] = {};
		uint8_t key_center[3] = {};
		uint8_t key_scale[3] = {};

		bool use_prim_depth = false;
	} constants;
	// Joey64 run-ahead (ra_state): the CPU-side state as the run-ahead state was taken.
	struct
	{
		Constants constants;
		decltype(fb) fb_state;
		TileInfo tiles[Limits::MaxNumTiles];
		ScissorState scissor_state;
		StaticRasterizationState static_raster_state;
		DepthBlendState depth_blend_state;
	} ra_saved_cpu[RaSlots];

	RenderBuffersUpdater buffer_instances[Limits::MaxSyncStates];
	InternalSynchronization internal_sync[Limits::MaxSyncStates];
	uint64_t sync_indices_needs_flush = 0;
	// Render passes that can be on their way to the GPU at once: the instances in use of the arrays above.
	unsigned num_sync_states = Limits::NumSyncStates;
	unsigned buffer_instance = 0;
	void bind_stream_instance();
	uint32_t base_primitive_index = 0;

	size_t num_span_jobs() const { return stream.span_info_jobs.size(); }
	unsigned pass_max_prims() const;
	void pick_spacing(Vulkan::CommandBuffer &cmd, bool upscaled);
	unsigned pass_spacing = 0;  // the pass being recorded: its tight spacing, 0 = the most a pass may have
	uint64_t spacing_built = 0; // which tight spacings have all their programs, by format, address, spacing and scale
	PassSize pass_size; // joey/pass_size.h, for this renderer's scale
	void init_pass_size(const RendererOptions &options);
	const char *init_pass_slots(const RendererOptions &options);
	unsigned max_span_setups() const;
	size_t num_triangles() const { return stream.triangle_setup.size(); }
	size_t num_raster_states() const { return stream.static_raster_state_cache.size(); }
	const StaticRasterizationState *raster_states() const { return stream.static_raster_state_cache.data(); }
	struct RaSaved
	{
		bool valid = false;
		uint32_t primitive_index = 0;
		Vulkan::BufferHandle hidden_rdram, tmem;
		uint64_t work = 0; // stream_work when the copies and the RDP's own buffers were last the same
	} ra_saved[RaSlots];
	bool ra_any_valid = false;
	uint64_t stream_work = 1; // command buffers begun for the RDP's work: unchanged = nothing drawn, loaded or uploaded since
	void ra_copy(Vulkan::Buffer &dst, Vulkan::Buffer &src);
	unsigned pending_render_passes = 0;
	// Joey64 draw numbers (N64_AGUARD_READ=3): draws in the passes recorded so far (taken at each flush_queues), and
	// in the last submission whose copy-back carries a number.
	uint64_t flushed_draws = 0;
	uint64_t submitted_draws = 0;
	unsigned pending_render_passes_upscaled = 0;
	unsigned pending_primitives = 0;
	unsigned pending_primitives_upscaled = 0;

	bool tmem_upload_needs_flush(uint32_t addr) const;
	bool tmem_upload_range_needs_flush(uint32_t addr, uint32_t length) const;
	void prepare_tmem_upload(const UploadInfo &upload);
	bool tmem_range_check = true;

	bool render_pass_is_upscaled() const;
	// Joey64 (2026-11-21): super-sampled read-back for the passes being recorded now. Off while run-ahead's skip
	// frames draw at native size only (set_skip_upscaled): those passes are the plain 1x pass writing RDRAM, and the
	// next super-sampled pass's Pre stage blows what they drew up into the upscaled copy, as for a CPU write.
	bool ssrb_live() const { return caps.super_sample_readback && !skip_upscaled; }
	bool should_render_upscaled() const;
	bool skip_upscaled = false;

	void flush_queues(bool sync_full = false);
	unsigned fill_fast_count = 0;
	void submit_fill_fast(Vulkan::CommandBuffer &cmd, uint32_t y0, uint32_t y1, uint32_t word);
	// Joey64: part rows (x0..x1 of each row), through joey/fill_rect.comp, once fill_rect_ready() made its program.
	void submit_fill_rect(Vulkan::CommandBuffer &cmd, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1, uint32_t word);
	bool fill_rect_ready();
	Vulkan::Program *fill_rect_program = nullptr;
	bool fill_rect_failed = false;
	unsigned fill_rect_count = 0;

	// Joey64 dev N64_RDP_QUAD (queue 825): the upscaled shading pass through joey/rasterizer_quad.inc (textures and
	// shade once per 2x2 block of upscaled pixels), when quad_ready().
	bool quad_ready();
	int reuse_first = -1; // N64_RDP_REUSE_AT, read at the first draw that asks again
	void reuse_variant(const Vulkan::DeferredPipelineCompile &compile);
	bool program_ready(Vulkan::CommandBuffer &cmd, Vulkan::Program *program, bool draw = false); // its pipeline is built, or else asked for
    Vulkan::Program *rg353_program = nullptr;
    Vulkan::Program *rg353_bin = nullptr;
    uint8_t rg353_cut[64 * 64] = {};
    unsigned rg353_limit = 0, rg353_tiles = 0, rg353_hits = 0;
    void rg353_bin_init();
    void rg353_cover(const TriangleSetup &t, unsigned n);
    struct RG353Blocker {
        TriangleSetup t;
        ScissorState clip;
        unsigned stop;
    };
    RG353Blocker rg353_blockers[128];
    unsigned rg353_count = 0;
    void rg353_union();
    Vulkan::Program *overlay_program = nullptr;
    Vulkan::Program *overmix_program = nullptr;
    bool use_overmix = false;
    unsigned overmix_passes = 0;
    unsigned fused_tiles[256] = {};
    uint8_t memo_tiles[8] = {};
    unsigned memo_dirty = 255;
    unsigned memo_draws = 0;
    uint64_t memo_hits = 0;
    bool memo_on = false;

    unsigned overlay_passes = 0;
    int overlay_index = -1;
    void overlay_init();
    void overlay_bind(Vulkan::CommandBuffer &cmd, unsigned selected, bool force_write_mask);
    int overlay_pick(Vulkan::CommandBuffer &cmd);
    int rg353_index = -1;
    Vulkan::Program *wide_tmem = nullptr;
    unsigned wide_passes = 0;
    unsigned rgba_passes = 0;
    Vulkan::Program *rgba_tmem = nullptr;
    Vulkan::Program *texel_program = nullptr;
    unsigned texel_passes = 0;
    Vulkan::Program *lod_program = nullptr;
    unsigned lod_passes = 0;
    bool lodGate = false;
    unsigned lodReject = 0;
    bool rect_enabled = false;
    unsigned rect_count = 0;
    unsigned rg353_prefix = 0;
    bool rg353_repeated = false;
    unsigned rg353_passes = 0;
    unsigned rg353_rejected = 0;
    void rg353_init();
    void rg353_bind(Vulkan::CommandBuffer &cmd, unsigned selected, bool force_write_mask);
    int rg353_pick(Vulkan::CommandBuffer &cmd);
	Vulkan::Program *quad_program = nullptr;
	Vulkan::Program *group_r = nullptr; // joey/any_scale.py's GroupRasterizer: native-resolution states at any-scale steps
	uint32_t group_tiles = 0;
    // The depth blend for passes at 2x, 4x and 8x (joey/fine_dither.py); the bank's draws the 1x ones.
    Vulkan::Program *fine_blend = nullptr;
    bool fine_dither = false; // off at 1x and on the GPUs of joey_fine_dither_for
    Vulkan::Program *upscaled_blend() const;
    bool resolve_record(const Vulkan::PipelineRecord &record, Vulkan::DeferredPipelineCompile &compile) const;
    Vulkan::Program *snap_r = nullptr, *snap_d = nullptr, *snap_p = nullptr, *snap_count = nullptr;
    Vulkan::BufferHandle snap_args;
    uint32_t snap_slot = 0; // vec4s from one snap_args slot to the next (0: the packed old layout, N64_SNAP_SLOTS=0)
    Vulkan::Program *snap_single = nullptr, *plain_single = nullptr;
    bool adaptive = false, pass_snap = false, pass_single = false;
    bool warm_demand = false;
    bool warm_ready[4][5][2] = {};
    unsigned warm_misses = 0, warm_hits = 0;
    unsigned pass_count = 0, used_snap = 0, used_single = 0;
    Vulkan::BufferHandle census[Limits::MaxSyncStates];
    bool snap_checked = false, snap_audit = false;
    void init_snap();
	Vulkan::Program *quad_count_program = nullptr;
	Vulkan::BufferHandle quad_indirect;
	bool quad_failed = false;
	void submit_render_pass(Vulkan::CommandBuffer &cmd);
	void submit_render_pass_upscaled(Vulkan::CommandBuffer &cmd);
	void submit_render_pass_end(Vulkan::CommandBuffer &cmd);
	void submit_to_queue();
	void begin_new_context();
	void reset_context();
	bool need_flush() const;
	void maintain_queues();
	void maintain_queues_idle();
	void update_tmem_instances(Vulkan::CommandBuffer &cmd);
	void submit_span_setup_jobs(Vulkan::CommandBuffer &cmd, bool upscaled);
	void update_deduced_height(const TriangleSetup &setup);
	void submit_tile_binning_combined(Vulkan::CommandBuffer &cmd, bool upscaled);
	void clear_indirect_buffer(Vulkan::CommandBuffer &cmd);
	void submit_rasterization(Vulkan::CommandBuffer &cmd, Vulkan::Buffer &tmem, bool upscaled);
	void submit_depth_blend(Vulkan::CommandBuffer &cmd, Vulkan::Buffer &tmem, bool upscaled, bool force_write_mask);

	// Joey64 (from parallel-n64 b681e24): the compute pipelines every frame can need, whose settings all follow
	// from the renderer's own options, built at load even on a first run. Each draw sets its specialisation
	// constants through the same setter, so the two cannot differ.
	std::vector<Vulkan::DeferredPipelineCompile> known_pipelines(bool native_only = false);
	std::atomic<uint32_t> blends_used{0};
	// seen_shaders: one frame in eight is noted, pass by pass.
	bool seen_frame = false;
	unsigned seen_frames = 0;
	// The fine dither flags of a pass's depth blend states, for constant 7 (pass_fine_bits).
	struct FineFlags
	{
		uint32_t any = 0, colour_all = ~0u, alpha_all = ~0u;
		bool simple = false;
		void add(uint32_t flags);
		uint32_t bits() const;
	} seen_fine;
	DepthBlendFlags fine_dither_flags() const;
	void note_seen_pass();
	unsigned seen_pipelines(std::vector<Vulkan::DeferredPipelineCompile> &list, size_t known);
public:
	void next_seen_frame();
private:
	// queue_shaders: the blends to put first, and the hashes known_pipelines finds a game can wait for.
	const uint32_t *wanted_blends = nullptr;
	std::unordered_set<Util::Hash> later_pipelines;
	bool listing_first_draws = false; // build_generals_ahead: known_pipelines also lists the fill program
	int first_draw_rank(const Vulkan::DeferredPipelineCompile &c) const;
	std::vector<Vulkan::DeferredPipelineCompile> first_draw_list;
public:
	// Joey64 (shader-prep 1221, idea 2): more known pipelines from outside the renderer (the scan-out's), taken by the
	// next known_pipelines() that is not native_only.
	std::vector<Vulkan::DeferredPipelineCompile> joey_extra_known;
private:
	bool native_draws_prewarmed = false;
public:
	void prewarm_native_draws();
private:
	uint32_t raster_scale_log2_bits(bool upscale) const;
	uint32_t raster_scale_any_bits(bool upscale) const;
	bool raster_at_scale(const uint32_t *constants) const;
	void set_span_setup_constants(Vulkan::CommandBuffer &cmd, bool upscale);
	void set_tile_binning_constants(Vulkan::CommandBuffer &cmd, bool upscale);
	// fine_dither.h: constant 7 for a pass with any of it, and what this pass has.
	static constexpr uint32_t FineBitsAny = ((DEPTH_BLEND_FINE_COLOR_BIT | DEPTH_BLEND_FINE_ALPHA_FIRST_BIT | DEPTH_BLEND_FINE_ALPHA_LAST_BIT) >> 9) << 17;
	bool subgroup_merge = false; // the driver can merge write marks, whether or not the general blender does
	ExactDepth::Variant depth_variant = ExactDepth::Disabled;
	std::vector<uint32_t> depth_code; // the scaled programs of this GPU's column
	ExactDepth::Key depth_key = {};
	std::atomic_bool depth_started{false};
	std::atomic_uint depth_bits[ExactDepth::Words] = {{0}, {0}, {0}};
	unsigned depth_requested[ExactDepth::Words] = {};
	Vulkan::Program *depth_programs[ExactDepth::Count] = {};
	int depth_map_index = -1;
	bool depth_logged = false;
	int match_depth_map() const;
	void prepare_depth_map(Vulkan::CommandBuffer &cmd, unsigned index);
	bool use_depth_map(Vulkan::CommandBuffer &cmd);

	uint32_t depth_blend_scaling = 0;
	uint32_t pass_fine_bits() const;
	bool pass_skips_depth_read() const;
	Vulkan::Program *depth_skip[4] = {}; // native, upscaled, snapped, native shortcut
	uint64_t depth_skip_count[2][4] = {}; // native, upscaled: passes taken, all; groups taken, all
	static constexpr uint32_t DepthSkipBit = 1u << 25; // constant 7, shaders/memory_interfacing.h DEPTH_SKIP
	void init_depth_skip(bool small_depth);
	bool is_depth_skip(const Vulkan::Program *program) const;
	void set_depth_blend_constants(Vulkan::CommandBuffer &cmd, uint32_t fmt, bool same_addr,
	                               bool upscaled, bool force_write_mask);

	enum class ResolveStage { Pre, Post, SSAAResolve };
	void submit_update_upscaled_domain(Vulkan::CommandBuffer &cmd, ResolveStage stage);
	void submit_update_upscaled_domain(Vulkan::CommandBuffer &cmd, ResolveStage stage,
	                                   unsigned addr, unsigned depth_addr,
	                                   unsigned width, unsigned height,
	                                   unsigned pixel_size_log2);
	void submit_clear_super_sample_write_mask(Vulkan::CommandBuffer &cmd, unsigned width, unsigned height);

	SpanInfoOffsets allocate_span_jobs(const TriangleSetup &setup);

	DerivedSetup build_derived_attributes(const AttributeSetup &attr) const;
	void build_combiner_constants(DerivedSetup &setup, unsigned cycle) const;
	int filter_debug_channel_x = -1;
	int filter_debug_channel_y = -1;
	bool debug_channel = false;

	void message(const std::string &tag, uint32_t code,
	             uint32_t x, uint32_t y, uint32_t z,
	             uint32_t num_words, const Vulkan::DebugChannelInterface::Word *words) override;

	bool can_support_minimum_subgroup_size(unsigned size) const;
	bool supports_subgroup_size_control(uint32_t minimum_size, uint32_t maximum_size) const;

	std::unordered_set<Util::Hash> pending_async_pipelines;

	unsigned compute_conservative_max_num_tiles(const TriangleSetup &setup) const;
	unsigned joey_binned_tiles(const TriangleSetup &setup) const;
	// N64_TILE_CAP_DIV (dev): the tiles one primitive can still add under scissor [s] (the flush reserve).
	unsigned joey_tile_reserve(const ScissorState &s) const;

	void deduce_static_texture_state(unsigned tile, unsigned max_lod_level);
	void deduce_noise_state();
	static StaticRasterizationState normalize_static_state(StaticRasterizationState state);
	void fixup_triangle_setup(TriangleSetup &setup) const;

	struct Caps
	{
		int timestamp = 0;
		bool force_sync = false;
		bool ubershader = false;
		bool supports_small_integer_arithmetic = false;
		bool no_storage_8bit = false;
		bool no_storage_16bit = false;
		bool subgroup_tile_binning = false;
		bool subgroup_depth_blend = false;
		bool super_sample_readback = false;
		bool super_sample_readback_dither = false;
		unsigned upscaling = 1; // the larger of scale's two
		Upscale scale;
		unsigned max_num_tile_instances = Limits::MaxTileInstances;
		unsigned max_tiles_x = ImplementationConstants::MaxTilesX;
		unsigned max_tiles_y = ImplementationConstants::MaxTilesY;
		unsigned max_width = Limits::MaxWidth;
		unsigned max_height = Limits::MaxHeight;
	} caps;

	struct PipelineExecutor
	{
		static constexpr const char *joey_thread_name = "j64-rdp-pipe";
		Vulkan::Device *device;
		std::atomic_uint *done; // work items finished, counted after each one
		const std::atomic_bool *stop; // set at teardown: queued work is dropped
		const std::atomic_bool *may_idle; // launch's own list is built: what's left is background (N64_COMPILE_IDLE)
		std::atomic<uint64_t> *early_key;
		// queue_shaders' only, else null: which of the list are done, and how many of the known ones couldn't be built.
		BuildParts *parts;
		std::atomic_uint *failed;
        bool is_sentinel(const Vulkan::DeferredPipelineCompile &compile) const;
		void perform_work(const Vulkan::DeferredPipelineCompile &compile) const;
		void notify_work_locked(const Vulkan::DeferredPipelineCompile &compile) const;
	};

	std::unique_ptr<WorkerThread<Vulkan::DeferredPipelineCompile, PipelineExecutor>> pipeline_worker;
	std::atomic_uint pipelines_pushed{0};
	std::atomic_uint pipelines_done{0};
	std::atomic_uint pipelines_failed{0};
    std::atomic<uint64_t> cbef_early_key{0};
    bool cbef_general_only = false;
    unsigned cbef_probe_left = 16;
	bool shaders_paused = false;
	std::atomic_bool pipeline_worker_stop{false};
	std::atomic_bool pipeline_worker_may_idle{false};
	unsigned pipelines_ahead_target = 0;
	BuildParts build_parts; // queue_shaders' list
	unsigned pipelines_known_target = 0; // the known pipelines are the first this many on the worker
	// The general rasterizers a start still has to build (find_generals), and launch's wait for them.
	std::vector<std::pair<Vulkan::Program *, Util::Hash>> generals;
	unsigned find_generals(const std::vector<Vulkan::DeferredPipelineCompile> &known);
	bool early_snap_blend(const Vulkan::DeferredPipelineCompile &c) const; // the depth blends the first upscaled draws need
	bool early_fine_blend(const Vulkan::DeferredPipelineCompile &c) const; // and the one simple blends fall back to
	unsigned generals_built() const;
	bool urgent_done() const;
	void wait_generals();
	std::atomic_uint generals_helpers{0}; // threads beside the worker still at an urgent one

	// EXPERIMENT (N64_RDP_PREBUILD_THREADS=<n>, n >= 2): last session's pipeline list is built on n threads of
	// its own at launch instead of on the single pipeline worker (Dolphin uses more compile threads at start).
	// Each thread takes the next list entry; the urgent ones are first in the list, and launch waits for them.
	struct PrebuildJob
	{
		std::vector<Vulkan::DeferredPipelineCompile> list;
		std::atomic_uint next{0};
		unsigned num_urgent = 0;
		unsigned urgent_done = 0; // under lock
		unsigned num_known = 0;   // the known pipelines are the list's first num_known
		unsigned known_done = 0;  // under lock
		std::mutex lock;
		std::condition_variable cond;
	};
	std::shared_ptr<PrebuildJob> prebuild_job;
	std::vector<std::thread> prebuild_threads;

	void resolve_coherency_host_to_gpu(Vulkan::CommandBuffer &cmd);
	void resolve_coherency_gpu_to_host(CoherencyOperation &op, Vulkan::CommandBuffer &cmd);
	uint32_t get_byte_size_for_bound_color_framebuffer() const;
	uint32_t get_byte_size_for_bound_depth_framebuffer() const;
	void mark_pages_for_gpu_read(uint32_t base_addr, uint32_t byte_count);
	void lock_pages_for_gpu_write(uint32_t base_addr, uint32_t byte_count);

	std::atomic_uint32_t active_submissions;
	void enqueue_fence_wait(Vulkan::Fence fence, uint64_t draw_seq = 0);
	uint64_t last_submit_ns = 0;

	std::mutex idle_lock;
};
}
