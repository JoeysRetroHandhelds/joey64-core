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

#include <memory>
#include <thread>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <atomic>
#include "device.hpp"
#include "video_interface.hpp"
#include "rdp_renderer.hpp"
#include "rdp_common.hpp"
#include "command_ring.hpp"
#include "worker_thread.hpp"
#include "rdp_dump_write.hpp"

namespace RDP
{
struct RGBA
{
	uint8_t r, g, b, a;
};

enum CommandProcessorFlagBits
{
	COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_HIDDEN_RDRAM_BIT = 1 << 0,
	COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_TMEM_BIT = 1 << 1,
	COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT = 1 << 2,
	COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT = 1 << 3,
	COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT = 1 << 4,
	COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_READ_BACK_BIT = 1 << 5,
	COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_DITHER_BIT = 1 << 6,
	COMMAND_PROCESSOR_FLAG_NO_HOST_IMPORT_BIT = 1 << 7, // RDRAM is copied for the GPU even where it could be imported
	COMMAND_PROCESSOR_FLAG_SECOND_BIT = 1 << 16, // draws beside the game's own processor (interpolation), into other memory
	// Bits 8-15: the upscale itself (Upscale's packed form), for one without a bit of its own (3, 5, 6, 7, or one factor
	// across and another down); 0 for the others.
	COMMAND_PROCESSOR_UPSCALING_FACTOR_SHIFT = 8,
	COMMAND_PROCESSOR_UPSCALING_FACTOR_MASK = 0xff << 8
};
using CommandProcessorFlags = uint32_t;

struct CoherencyCopy
{
	size_t src_offset = 0;
	size_t mask_offset = 0;
	size_t dst_offset = 0;
	size_t size = 0;
	std::atomic_uint32_t *counter_base = nullptr;
	unsigned counters = 0;
};

struct CoherencyOperation
{
	Vulkan::Fence fence;
	uint64_t timeline_value = 0;

	uint8_t *dst = nullptr;
	const Vulkan::Buffer *src = nullptr;
	std::vector<CoherencyCopy> copies;
	std::atomic_uint32_t *unlock_cookie = nullptr;
	// Joey64 (N64_AGUARD_READ=3): the draws (CommandProcessor::draws_enqueued numbering) whose bytes have landed once
	// this operation is done; 0 = none. Only on operations with a fence or a timeline value (else it reads as the stop
	// marker).
	uint64_t draw_seq = 0;
};

// These options control various behavior when upscaling to workaround glitches which arise naturally as part of upscaling.
struct Quirks
{
	inline Quirks()
	{
		u.words[0] = 0;
		u.options.native_resolution_tex_rect = true;
		u.options.native_texture_lod = false;
	}

	inline void set_native_resolution_tex_rect(bool enable)
	{
		u.options.native_resolution_tex_rect = enable;
	}

	inline void set_native_texture_lod(bool enable, bool automatic = false)
	{
		u.options.native_texture_lod = enable;
		u.options.auto_texture_lod = automatic;
	}

	union
	{
		struct Opts
		{
			// If true, force TEX_RECT and TEX_RECT_FLIP to render without upscaling.
			// Works around bilinear filtering bugs in Cycle1/Cycle2 mode where game assumed 1:1 pixel transfer.
			bool native_resolution_tex_rect;

			// Forces LOD to be computed as 1x upscale.
			// Fixes content which relies on LOD computation to select textures in clever ways.
			bool native_texture_lod;
			bool auto_texture_lod;
		} options;
		uint32_t words[1];
	} u;
};

class CommandProcessor
{
public:
	CommandProcessor(Vulkan::Device &device,
	                 void *rdram_ptr,
	                 size_t rdram_offset,
	                 size_t rdram_size,
	                 size_t hidden_rdram_size,
	                 CommandProcessorFlags flags);

	// Joey64: only the shaders [flags]' scale takes, for the device [running] draws on. Queues nothing, draws nothing and has
	// no picture memory; [running]'s buffers are borrowed until queue_shaders returns. Then shaders_ready, shaders_done and
	// drop_shaders are the only calls. Its end waits for the pipeline in hand, so it goes once shaders_done says so.
	CommandProcessor(CommandProcessor &running, CommandProcessorFlags flags);
	bool match_pack_programs(bool image);
	bool queue_shaders(uint32_t blends, unsigned &needed, unsigned &rest);
	bool shaders_ready() const { return renderer.shaders_ready(); }
	bool shaders_enough() const { return renderer.shaders_enough(); }
	bool shaders_done() const { return renderer.shaders_done(); }
	unsigned shaders_failed() const { return renderer.shaders_failed(); }
	void drop_shaders() { renderer.drop_shaders(); }
	bool pause_shaders(bool hold) { return renderer.pause_shaders(hold); }
	uint32_t used_blends() const { return renderer.used_blends(); }
	bool has_texpack() const { return texpack_bank != nullptr; }
	// Joey64 (2026-12-26): only the pack's programs, for the warm-up.
	bool enable_texpack_programs(bool alongside);
	// Whether a pack turned on now has its replacements in an image (else a buffer), which decides its programs.
	bool texpack_takes_image();

	~CommandProcessor();

	void set_validation_interface(ValidationInterface *iface);

	bool device_is_supported() const;
	bool is_second() const { return (flags & COMMAND_PROCESSOR_FLAG_SECOND_BIT) != 0; }

	// Synchronization.
	void flush();
	uint64_t signal_timeline();
	// Joey64 (N64_RDP_CPUCOPY): the value the last signal_timeline() returned.
	uint64_t current_timeline() const { return timeline_value; }
	void wait_for_timeline(uint64_t index);
	// Non-blocking: has the GPU work up to this timeline value finished (results written back to RDRAM)?
	bool timeline_reached(uint64_t index) const { return __atomic_load_n(&thread_timeline_value, __ATOMIC_ACQUIRE) >= index; }
	// Joey64 draw numbers (N64_AGUARD_READ=3, 2026-12-10), so a read can wait for the submission holding the last draw
	// into its bytes instead of a whole SyncFull's timeline value. draws_enqueued (emulation thread): draw commands
	// (triangles, rectangles) given to enqueue_command so far, the newest one's number. draws_landed(n): every draw up
	// to number n has been drawn and copied back to RDRAM (published per submission after its copy-back, and with
	// each timeline value). wait_for_draws(n, value): until draws_landed(n) or timeline_reached(value), whichever first;
	// [value] must be signalled already and cover draw n, so the wait always ends.
	unsigned take_triangles()
	{
		const unsigned n = window_triangles;
		window_triangles = 0;
		return n;
	}
	uint64_t draws_enqueued() const { return enqueued_draws; }
	bool draws_landed(uint64_t n) const { return __atomic_load_n(&thread_landed_draws, __ATOMIC_ACQUIRE) >= n; }
	void wait_for_draws(uint64_t n, uint64_t value);
	// Renderer (command thread): draws handed to the renderer so far.
	uint64_t draws_processed() const { return worker_draws.load(std::memory_order_relaxed); }
	// Joey64 forwarded writes (N64_AGUARD_FORWARD, 2026-12-09), emulation thread. A write into RDRAM the GPU still has
	// copy-backs for goes ahead without a wait: enable_forwarding once, before any command; forward_register(addr, len,
	// value) before the write: every copy-back queued up to timeline value [value] (already signalled) leaves those
	// bytes alone; forward_upload(addr, len) after the write, before the next command: in command order the bytes go
	// into the GPU's RDRAM with their write mask cleared (Renderer::forward_host_write). Only without host-imported
	// RDRAM (is_host_coherent false). forward_masked_bytes: drawn bytes the copy-backs left alone so far.
	void enable_forwarding();
	void disable_forwarding(); // before this CommandProcessor goes (a new one starts with forwarding off)
	bool forwarding_possible() const { return !is_host_coherent; }
	bool forward_register(uint32_t addr, uint32_t len, uint64_t value); // false: already landed (or off), skip the upload
	void forward_upload(uint32_t addr, uint32_t len);
	uint64_t forward_masked_bytes() const;
	// Joey64 kept pictures (the async guard's small pictures), with forwarding on: the last landed copy of small pictures the game's
	// CPU reads back, so a read that comes before the newest one's copy-back can have the one before instead of a
	// wait. keep_reset(on): before any command, or to forget them. keep_picture(page): keep what the GPU draws into
	// this 4 KB page from now on. keep_serve: all of [spans] at once, so they come from the same pictures. False, and
	// nothing done, when a span's page has no whole picture yet or that picture doesn't have every byte of the span.
	// Else each span (in one page) gets the kept bytes put into rdram_base, and every copy-back up to
	// its timeline value [value] leaves it alone (forward_upload it before the next command, as a forwarded write);
	// [kept]: the kept picture's timeline value, or 0 when [value] has landed and nothing was done for the span.
	struct KeepSpan { uint32_t addr, len; uint64_t value, kept; };
	void keep_reset(bool on);
	void keep_picture(uint32_t page);
	bool keep_serve(uint8_t *rdram_base, KeepSpan *spans, size_t count);
	// Joey64 depth snapshots (N64_PD_ZOLD, 2026-12-11), so a CPU load of depth the GPU is still drawing can read the
	// previous frame's depth instead of waiting. signal_timeline_snapshot (emulation thread): signal_timeline, and when
	// the fence worker reaches that value (every copy-back queued before it has landed, so RDRAM holds the frame as
	// full sync would), it copies [src, src + len) (RDRAM offset addr; src must be a mapping the emulation never
	// shuts, g_rdram_alias) into one of 4 slots tagged with the value, before the value is published.
	// snapshot_read (any thread, signal handler safe: no locks): the aligned 8 bytes holding addr from the slot tagged
	// [value], if it is still there and covers them; false otherwise (overwritten, not taken, or not landed yet).
	uint64_t signal_timeline_snapshot(const uint8_t *src, uint32_t addr, uint32_t len);
	bool snapshot_read(uint32_t addr, uint64_t value, uint8_t out[8]) const;
	void snapshot_reset(); // before a new game or timeline: forget requests and slots
	// Joey64 debug: Renderer::debug_write_mask.
	const uint8_t *debug_write_mask() { return renderer.debug_write_mask(); }
	void idle();
	void begin_frame_context();
	// Joey64: a second processor on a device that another processor drives (interpolation) never calls
	// begin_frame_context(); its VI follows that one's frame contexts with this, so its image pool reuses and trims.
	void follow_frame_context();

	// Builds the compute pipelines an earlier run listed, ahead of their first
	// use, and returns once those a draw cannot do without are built (the rest
	// keep building in the background). Call before the first command is queued.
	void configure_depth_maps() { renderer.configure_depth_maps(); }
	ExactDepth::Variant depth_map_variant() const { return renderer.depth_map_variant(); }
	void start_depth_maps(const uint32_t *bits) { renderer.start_depth_maps(bits); }
	unsigned depth_map_bits(unsigned i) const { return renderer.depth_map_bits(i); }
	void allow_idle_compiles();
	void build_generals_ahead(); // pre-build off: the general rasterizers only, with launch's wait
	void build_pipelines_ahead(const Vulkan::PipelineRecord *records, size_t count,
	                           unsigned &num_urgent, unsigned &num_background);
	// Joey64 (2026-12-17): every queued build finished (the warm-up without a game); returns how many were built.
	unsigned wait_all_pipelines(unsigned helpers);

	// Queues up state and drawing commands.
	void enqueue_command(unsigned num_words, const uint32_t *words);
	void enqueue_command_direct(unsigned num_words, const uint32_t *words);

	void set_quirks(const Quirks &quirks);
	// Joey64 run-ahead: in command order, draw no upscaled pass (true) or draw it again (false).
	void set_skip_upscaled(bool skip);
	void prewarm_native_draws();
	// Joey64 run-ahead: in command order, keep (false) or put back (true) what the RDP holds outside RDRAM, which
	// a save state doesn't have: its registers (other modes, combiner, colours, scissor, tiles, images), TMEM, the
	// hidden RDRAM bits (coverage) and the primitive count that seeds the dither noise. The extra frames change
	// them; a rollback that left them there gave the real frame other pixels than a run without run-ahead (Snap's
	// RDRAM differed, Thor 2026-11-09).
	bool ra_prepare(unsigned slot);
	void ra_state(bool restore, unsigned slot = 0);

	// Joey64 texture packs. enable_texpack: call once before any command; makes a host-visible replacement texel
	// buffer of up to max_bytes (capped at the device's storage buffer range) and switches every draw to the TEXPACK
	// shaders. Returns the mapped buffer (texels are RGBA8, R in the low byte) and its size, or nullptr.
	// The loader may write any part of it no queued draw uses. set_tile_replace: queues which replacement the next
	// draws use for a tile (offset/size/orig in texels; present false clears it).
	// image: where the driver allows it, the replacements go into a linear-tiled host-visible RGBA8 image instead
	// (sampled with hardware bilinear; N64_RDP_TEXPACK_IMAGE=0 keeps the buffer): then image->width/height/row_pitch
	// describe it, the returned pointer is its first texel, and the loader calls texpack_flush after each write.
	// Growth (2026-12-06): where the driver can copy linear images, the image starts at 128 MB
	// and max_height says how tall texpack_grow may make it (max_bytes, the device's largest image); 0: it can't grow.
	struct TexpackImage
	{
		unsigned width = 0, height = 0;
		size_t row_pitch = 0; // bytes
		unsigned max_height = 0, grow_rows = 0; // grow_rows: one 128 MB step
	};
	// start_bytes (pre-size, 2026-12-08): how big the image grew in this game and pack's last play (the warm-up file):
	// it starts that big, in whole steps, so the play doesn't grow it again mid-game (a grow costs ~40 ms, and froze
	// a Mali for seconds); 0, or a refused allocation: the one-step start.
	void *enable_texpack(size_t max_bytes, size_t &bytes, TexpackImage *image = nullptr, size_t start_bytes = 0);
	// Any thread: make bytes [offset, offset + size) of the image (from the returned pointer) visible to the GPU.
	void texpack_flush(size_t offset, size_t size);
	// Loader thread: a taller image (same width) holding the first copy_rows rows of the current one, swapped in for
	// every draw queued after the emulation thread's next texpack_grow_poll. Blocks until the copy is done; returns
	// the new first texel (the old pointer is dead then) and its row pitch, or nullptr (no memory, or give_up said so
	// while waiting: the current image stays).
	void *texpack_grow(unsigned height, unsigned copy_rows, size_t &row_pitch, const std::function<bool()> &give_up);
	// Emulation thread, before any set_tile_replace that may name the grown rows: queues a grow the loader asked for.
	void texpack_grow_poll();
	// What the replacements are in now, for a second processor (share_texpack). After enable_texpack, or on the loader's
	// thread after texpack_grow.
	void get_texpack(Vulkan::LinearHostImageHandle &image, Vulkan::BufferHandle &texels) const;
	// Draws from here on read another processor's replacements (same device): the TEXPACK shaders over its image or buffer,
	// no memory of its own. Again after each grow. Its owner keeps what these draws name until they are through.
	void share_texpack(Vulkan::LinearHostImageHandle image, Vulkan::BufferHandle texels);
	void set_tile_replace(uint32_t tile, bool present, uint32_t offset, uint32_t size, uint32_t orig, bool mips = false);

	// Interact with memory.
	void *begin_read_rdram();
	void end_write_rdram();
	void *begin_read_hidden_rdram();
	void end_write_hidden_rdram();
	size_t get_rdram_size() const;
	size_t get_hidden_rdram_size() const;
	void *get_tmem();

	// Sets VI register
	void set_vi_register(VIRegister reg, uint32_t value);

	Vulkan::ImageHandle scanout(const ScanoutOptions &opts = {});
	void scanout_sync(std::vector<RGBA> &colors, unsigned &width, unsigned &height, const ScanoutOptions &opts = {});
	void scanout_async_buffer(VIScanoutBuffer &buffer, const ScanoutOptions &opts = {});

	// Support for modifying certain registers per-scanline.
	// The idea is that before we scanout(), we use set_vi_register() to
	// set frame-global VI register state.
	// While scanning out, we can support changing some state, in particular HStart and XStart
	// which allows various raster effects ala HDMA.
	// For sanity's sake, scanout() reads all memory at once. A fully beam-raced implementation
	// would render out images every scanline, but that would cripple performance and it's questionable
	// how this is useful, especially on a 3D console. The only failure case of this style of implementation
	// would be if a demo attempted to modify VRAM *after* it has been scanned out, i.e. a write-after-read
	// hazard.

	// Latch registers are initialized to the values in set_vi_register() for each respective register.
	// After scanout(), the flags state is cleared to 0.
	void begin_vi_register_per_scanline(VideoInterface::PerScanlineRegisterFlags flags);
	void set_vi_register_for_scanline(VideoInterface::PerScanlineRegisterBits reg, uint32_t value);

	// Between begin_vi_register_per_scanline() and scanout(), line must be monotonically increasing,
	// or the call is ignored. Initial value for the line counter is 0
	// (to set parameters for line 0, use global VI register state).
	// Currently set registers in set_vi_register_for_scanline() are considered to be the active VI register
	// values starting with VI line "vi_line", until the bottom of the frame or a new vi_line is set.
	// Register state is assumed to have been fixed from the last latched scanline up until vi_line.
	//
	// The units used for this value matches the hardware YStart registers,
	// i.e. the first active scanline is not 0, but VI_H_OFFSET_{NTSC,PAL}.
	// For every scanned line, vi_line should increment by 2.
	// vi_line must be less than VI_V_END_MAX (really, VI_V_END_{NTSC,PAL}), or it is ignored.
	void latch_vi_register_for_scanline(unsigned vi_line);

	// Assumes that scanline register state does not change until end of frame.
	// Must be called before scanout(), or all per-scanline register state is ignored for the scanout.
	void end_vi_register_per_scanline();

	// Intended flow is something like:
	// set_vi_register(reg, value0) // value0 used for line [0, 99]
	// begin_vi_register_per_scanline(flags);
	// set_vi_register_for_scanline(reg, value1); // value1 used for line [100, 199]
	// latch_vi_register_for_scanline(100);
	// set_vi_register_for_scanline(reg, value2);
	// latch_vi_register_for_scanline(200); // value2 used for line [200, VBlank]
	// end_vi_register_per_scanline();
	// scanout();

private:
	Vulkan::Device &device;
	Vulkan::BufferHandle rdram;
	Vulkan::BufferHandle hidden_rdram;
	Vulkan::BufferHandle tmem;
	size_t rdram_offset;
	size_t rdram_size;
	CommandProcessorFlags flags;
#ifndef PARALLEL_RDP_SHADER_DIR
	std::unique_ptr<ShaderBank> shader_bank;
	std::unique_ptr<TexpackShaderBank> texpack_bank;
	Vulkan::LinearHostImageHandle texpack_image;
	Vulkan::BufferHandle texpack_texels;
	// share_texpack's, on their way to the command thread (under texpack_grow_lock)
	Vulkan::LinearHostImageHandle texpack_shared_image;
	Vulkan::BufferHandle texpack_shared_texels;
#endif
	// Texture-pack growth: the loader's request, run on the command thread (texpack_grow_run).
	struct TexpackGrow
	{
		unsigned height = 0, copy_rows = 0;
		bool pending = false, queued = false, done = false;
		void *ptr = nullptr;
		size_t row_pitch = 0;
		Vulkan::Fence fence;
	};
	std::mutex texpack_grow_lock;
	std::condition_variable texpack_grow_cv;
	TexpackGrow texpack_grow_req;
	std::atomic<bool> texpack_grow_wanted{false};
	void texpack_grow_run();
	void texpack_share_run();

	// Tear-down order is important here.
	Renderer renderer;
	VideoInterface vi;
	CommandRing ring;

	void clear_hidden_rdram();
	void clear_tmem();
	void clear_buffer(Vulkan::Buffer &buffer, uint32_t value);
	void init_renderer();
	void enqueue_command_inner(unsigned num_words, const uint32_t *words);

	Vulkan::ImageHandle scanout(const ScanoutOptions &opts, VkImageLayout target_layout);

#define OP(x) void op_##x(const uint32_t *words)
	OP(fill_triangle); OP(fill_z_buffer_triangle); OP(texture_triangle); OP(texture_z_buffer_triangle);
	OP(shade_triangle); OP(shade_z_buffer_triangle); OP(shade_texture_triangle); OP(shade_texture_z_buffer_triangle);
	OP(texture_rectangle); OP(texture_rectangle_flip);
	// Joey64 texture packs: clamp a replaced rectangle's tile on an axis its texels stay inside (GLideN64 does).
	unsigned texpack_rect_clamp(uint32_t tile, int32_t s, int32_t t, int32_t ds, int32_t dt, int ns, int nt, TileMeta saved[2]);
	void texpack_rect_unclamp(uint32_t tile, unsigned changed, const TileMeta saved[2]); OP(sync_load); OP(sync_pipe);
	OP(sync_tile); OP(sync_full); OP(set_key_gb); OP(set_key_r);
	OP(set_convert); OP(set_scissor); OP(set_prim_depth); OP(set_other_modes);
	OP(load_tlut); OP(set_tile_size); OP(load_block);
	OP(load_tile); OP(set_tile); OP(fill_rectangle); OP(set_fill_color);
	OP(set_fog_color); OP(set_blend_color); OP(set_prim_color); OP(set_env_color);
	OP(set_combine); OP(set_texture_image); OP(set_mask_image); OP(set_color_image);
#undef OP

	ScissorState scissor_state = {};
	StaticRasterizationState static_state = {};
	DepthBlendState depth_blend = {};

	struct
	{
		uint32_t addr;
		uint32_t width;
		TextureFormat fmt;
		TextureSize size;
	} texture_image = {};

	// Joey64 run-ahead (ra_state): the registers above as the run-ahead state was taken.
	struct
	{
		bool valid = false;
		ScissorState scissor_state;
		StaticRasterizationState static_state;
		DepthBlendState depth_blend;
		decltype(texture_image) texture_image;
	} ra_saved[RaSlots];
	bool ra_ready[RaSlots] = {};

	uint64_t timeline_value = 0;
	uint64_t thread_timeline_value = 0;
	uint64_t thread_landed_draws = 0;   // draw_seq of the newest operation done (FenceExecutor)
	unsigned window_triangles = 0;
	uint64_t enqueued_draws = 0;        // emulation thread
	std::atomic<uint64_t> worker_draws{0}; // command thread (scanout's flush reads it on the emulation thread after a drain)

	struct FenceExecutor
	{
		static constexpr const char *joey_thread_name = "j64-rdp-fence";
		explicit inline FenceExecutor(Vulkan::Device *device_, uint64_t *ptr, uint64_t *draws_ptr, bool game_)
			: device(device_), value(ptr), landed_draws(draws_ptr), game(game_)
		{
		}

		Vulkan::Device *device;
		uint64_t *value;
		uint64_t *landed_draws;
		bool game; // the forwarded writes, kept pictures and depth snapshots are of this one's RDRAM and timeline only
		bool is_sentinel(const CoherencyOperation &work) const;
		void perform_work(CoherencyOperation &work);
		void notify_work_locked(const CoherencyOperation &work);
	};
	WorkerThread<CoherencyOperation, FenceExecutor> timeline_worker;

	uint8_t *host_rdram = nullptr;
	bool measure_stall_time = false;
	bool single_threaded_processing = false;
	bool is_supported = false;
	bool shaders_only = false;
	// Hidden RDRAM is 16 bits per entry (see RendererOptions::no_storage_8bit).
	bool no_storage_8bit = false;
	// 32 bits per entry (RendererOptions::no_storage_16bit); implies no_storage_8bit.
	bool no_storage_16bit = false;
	void flush_hidden_dram_to_dump();
	bool is_host_coherent = true;
	bool timestamp = false;

	friend class Renderer;

	void enqueue_coherency_operation(CoherencyOperation &&op);
	void drain_command_ring();
	void decode_triangle_setup(TriangleSetup &setup, const uint32_t *words) const;

	Quirks quirks;

	std::unique_ptr<RDPDumpWriter> dump_writer;
	bool dump_in_command_list = false;
};
}
