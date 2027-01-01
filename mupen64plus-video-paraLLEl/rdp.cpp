#include "joey/rg353p_native.hpp"
#include "rdp.hpp"
#include "joey/same_picture.h"
#include "joey/switch_wait.h"
#include "joey/smart_words.h"
#include "joey/thread_name.h"
#include <chrono>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include "joey/texpack_ghq.h"
#include "joey/fd_link.h"
#include "wait_retry.hpp"
#include "joey_gpu_note.hpp"
#include "rdp_window.hpp"
#include "timeline_trace_file.hpp"
#include "thread_id.hpp"
#include "Gfx #1.3.h"
#include "parallel.h"
#include "z64.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string>
#include <unordered_map>
#include <map>
#include <memory>
#include <algorithm>
#include <string.h>
#include <signal.h>
#include <dlfcn.h>
#include <ucontext.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <unistd.h>
#include <sched.h>
#include <semaphore.h>
#include <pthread.h>
#include <atomic>
#include <unordered_set>

using namespace Vulkan;
using namespace std;

#include "api/m64p_types.h"
extern "C" m64p_rom_header ROM_HEADER;
extern "C" int ROM_LIBDRAGON;
extern retro_log_printf_t log_cb;

#if defined(ANDROID)
// Granite's own lines (chroma key, fill fast path, async guard waits, device set-up) through the libretro log, so the
// host's session log has them on every device (they went straight to logcat, which the Odin 3 Portal keeps errors of
// only). Set when the core is loaded; until the frontend gives a log callback they still go to logcat.
static bool granite_to_core_log(int prio, const char *line)
{
	retro_log_printf_t cb = log_cb;
	if (!cb)
		return false;
	enum retro_log_level level = prio >= ANDROID_LOG_ERROR ? RETRO_LOG_ERROR : prio == ANDROID_LOG_WARN ? RETRO_LOG_WARN : RETRO_LOG_INFO;
	size_t n = strlen(line);
	cb(level, n && line[n - 1] == '\n' ? "Granite: %s" : "Granite: %s\n", line);
	return true;
}
static const bool granite_log_hooked = (Util::set_android_log_hook(granite_to_core_log), true);
#endif
extern retro_environment_t environ_cb;
extern "C" void *g_rdram_alias;
extern "C" __attribute__((weak)) int armlet_wide_repeat(void);
extern "C" __attribute__((weak)) void armlet_wide_scanout(uint32_t origin, uint32_t width, uint32_t h_start, uint32_t v_start, uint32_t y_scale, uint32_t v_sync, const uint8_t *rdram, const uint8_t *dmem);
// N64_RDP_CPUCOPY: foir's CPU copy of the RDP (foir/cpucopy.h). Stage 1 compares only (N64_RDP_CPUCOPY_VERIFY=1).
#if defined(__aarch64__) && defined(__ANDROID__)
#include "foir/cpucopy.h"
#else
static inline bool cpucopy_init(const uint8_t *, uint32_t, int) { return false; }
static inline void cpucopy_deinit() {}
static inline void cpucopy_command(const uint32_t *, uint64_t) {}
static inline void cpucopy_release(uint32_t, uint32_t) {}
static inline void cpucopy_store(uint32_t, uint32_t, uint64_t) {}
static inline bool cpucopy_active() { return false; }
static inline void cpucopy_reset() {}
static inline void cpucopy_verify(uint32_t, uint32_t, uint64_t) {}
static inline void cpucopy_report(char *buf, int n) { if (n) buf[0] = 0; }
static inline const uint8_t *cpucopy_answer(uint32_t) { return nullptr; }
#endif
static bool cpucopy_verify_on;
static bool cpucopy_answer_on; // N64_RDP_CPUCOPY_ANSWER=1 (stage 2): a dynarec load of a page still being drawn gets foir's page
static uint64_t cpucopy_stamp; // N64_RDP_CPUCOPY: the timeline value the GPU has reached for the pages being unlocked
// new_dynarec's code cache (weak: absent without the dynarec); its size is NEW_DYNAREC_CACHE_SIZE
extern "C" __attribute__((weak)) void *base_addr_rx;

namespace RDP
{
const struct retro_hw_render_interface_vulkan *vulkan;
// Joey64 N64_RDP_WAITSTATS (defined in parallel-rdp/rdp_device.cpp)
extern std::atomic<uint64_t> joey_drain_ns, joey_timeline_ns;
extern std::atomic<uint32_t> joey_timeline_waits;
extern std::atomic<uint64_t> joey_wait_total_ns;
extern std::atomic<uint64_t> joey_slot_wait_total_ns;
extern thread_local bool joey_emulation_thread;
extern std::atomic<uint64_t> joey_gpu_total_ns;
extern std::atomic<uint32_t> joey_flush_why[5], joey_submit_why[5];
bool joey_waitstats_on();

static int cmd_cur;
static int cmd_ptr;
static uint32_t cmd_data[0x00040000 >> 2];
static uint64_t pending_timeline_value, timeline_value;

static unique_ptr<Util::TimelineTraceFile> timeline_trace_file;
static unique_ptr<CommandProcessor> frontend;
static uintptr_t frontend_rdram;
static size_t frontend_offset;
static unsigned frontend_rdram_size, active_upscaling;
static bool rg353p_native_active;
static bool create_frontend();
static unique_ptr<Device> device;
static unique_ptr<Context> context;
static QueryPoolHandle begin_ts, end_ts;

// Pipelines compiled by the driver, kept between runs so shaders are not recompiled (and the game
// does not stall on them) every launch. Saved when it grows and at shutdown.
static string pipeline_cache_path;
// Compare successive driver queries. Some drivers reserve more than they actually serialize.
static std::atomic<size_t> pipeline_cache_saved_capacity;
static unsigned frames_since_cache_check;
// Per-frame GPU memory (command buffers, staging, sync objects) is only recycled when a frame context begins, once
// per finished frame. A game that floods the RDP without finishing frames (OoT's 2003 GameCube debug dumps going into
// ZELDA MAP SELECT: ~10,000 driver allocations a second until Android's 65,530 mapping limit kills the app) never gets
// there, so after this many full syncs or command words since the last frame context, start one early.
static unsigned syncs_since_frame_context;
static uint64_t words_since_frame_context;
static unsigned early_frame_contexts;
static const unsigned EARLY_CONTEXT_SYNCS = 256;
static const uint64_t EARLY_CONTEXT_WORDS = 1u << 20;
// Save only when the game created pipelines since the last save, and space saves out (10 s, doubling to 80 s at
// 60 fps) as a game keeps adding a few (Goemon adds ~10 per 10 s standing still); shutdown always saves. Each save
// reads the whole driver cache (~230 ms of a core on the Flip at 19-22 MB). N64_RDP_CACHE_EVERY=1 checks every
// 600 frames as before.
static unsigned cache_check_interval = 600;
static size_t pipelines_at_last_save;
static size_t pipelines_at_list_save; // the lists' own saves (N64_RDP_LIST_EVERY)
// The periodic save runs on its own thread (Joey64, 2026-11-08): on the Flip's Mali the cache is 18-20 MB in Goemon
// and grows ~160 KB every 10 s, and reading it out of the driver and writing it stalled the emulation thread
// ~120 ms each time (one dropped burst every 600 frames). Vulkan pipeline caches are internally synchronized
// (no EXTERNALLY_SYNCHRONIZED flag here), so the driver can be read while the game creates pipelines.
// N64_RDP_CACHE_SYNC=1 saves on the emulation thread as before.
static std::thread pipeline_cache_saver;
static std::atomic<bool> pipeline_cache_saving{false};

// Joey64 EXPERIMENT N64_RDP_GPU_SPIN=<thousands of loop iterations>: after each scanout, one small compute dispatch
// that just loops (joey/gpu_spin.comp), so the GPU's load, and with it the governor's clock, stays up between frames
// (PCSX2 "Spin GPU"; the Flip's Mali drops to 384 MHz at 60 fps). Off when unset.
static void joey_gpu_spin()
{
	static const unsigned thousands = getenv("N64_RDP_GPU_SPIN") ? unsigned(strtoul(getenv("N64_RDP_GPU_SPIN"), nullptr, 10)) : 0u;
	if (!thousands || !device)
		return;
	static Vulkan::Program *program = nullptr;
	static Vulkan::BufferHandle sink;
	if (!program)
	{
		static const uint32_t code[] = {
#include "joey/gpu_spin.inc"
		};
		Vulkan::ResourceLayout layout;
		layout.sets[0].storage_buffer_mask = 1;
		layout.sets[0].array_size[0] = 1;
		layout.push_constant_size = 4;
		program = device->request_program(code, sizeof(code), &layout);
		Vulkan::BufferCreateInfo info = {};
		info.size = 64;
		info.domain = Vulkan::BufferDomain::Device;
		info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		sink = device->create_buffer(info);
		log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: GPU spin on, %u000 iterations per scanout (%s).\n", thousands,
		       program && sink ? "ok" : "FAILED");
	}
	if (!program || !sink)
		return;
	auto cmd = device->request_command_buffer();
	cmd->set_program(program);
	cmd->set_storage_buffer(0, 0, *sink);
	uint32_t iterations = thousands * 1000u;
	cmd->push_constants(&iterations, 0, sizeof(iterations));
	cmd->dispatch(1, 1, 1);
	device->submit(cmd);
}

// The compute pipelines built in earlier runs (Granite's PipelineRecord), kept next to the pipeline cache in
// parallel-rdp-pipelines.bin. At start they are built ahead on parallel-RDP's pipeline thread (from the driver
// cache, so quickly), so a game does not stall on one, or run on the slower ubershader, the first time it needs
// it. From parallel-n64 (d8fd0cb). N64_RDP_PREBUILD=0 turns the building off; the list is still kept.
struct PipelineListHeader
{
	char magic[8];
	uint32_t version;
	uint32_t record_size;
	uint32_t count;
	uint32_t reserved;
	uint64_t checksum;
};
static const char pipeline_list_magic[8] = { 'P', 'R', 'D', 'P', 'P', 'I', 'P', 'E' };
static const uint32_t pipeline_list_version = 1;
static const size_t pipeline_list_max = 8192;
static string pipeline_list_path;
static vector<PipelineRecord> pipeline_list; // as loaded, or as last saved
static size_t pipeline_records_seen;
// Joey64 (2026-12-07, low-end plan 1): this game's own list, parallel-rdp-pipelines-<CRC1><CRC2>.bin. The pre-build
// takes this one only: the shared list holds every game ever played (551 entries on the RG353P, 1,931 on the Pocket
// Block), and each entry not in the driver cache (after every app, core or driver update) is a full compile, ~1.2 s of
// an A55 each, so the RG353P spent minutes of one of its four cores building other games' pipelines (Conker uncapped
// 1x 49 fps with it, 54 without, lecs2-353; 25-50% in the first starts, pb353). A game's first run pre-builds nothing
// but the known pipelines; its draws ask for what they use, and the next run builds those ahead.
// N64_RDP_PREBUILD_LIST=all builds the shared list as before.
static string pipeline_game_path;
static unsigned depth_frames;
static RDP::ExactDepth::List depth_saved;

static void depth_list_tick(bool closing)
{
	if (!frontend || pipeline_game_path.empty())
		return;
	const auto variant = frontend->depth_map_variant();
	if (variant == RDP::ExactDepth::Disabled)
		return;
	if (!closing)
		++depth_frames;
	if (depth_frames < 8 || (!closing && depth_frames != 8 && depth_frames % 120))
		return;
	const string file = pipeline_game_path + ".depth-" + std::to_string(int(variant));
	if (depth_frames == 8 && !closing)
	{
		if (FILE *f = fopen(file.c_str(), "rb"))
		{
			depth_saved.read(f, variant);
			fclose(f);
		}
		frontend->start_depth_maps(depth_saved.bits);
		return;
	}
	RDP::ExactDepth::List data = {};
	for (unsigned i = 0; i < RDP::ExactDepth::Words; i++)
		data.bits[i] = frontend->depth_map_bits(i);
	if (!memcmp(data.bits, depth_saved.bits, sizeof(data.bits)))
		return;
	data.seal(variant);
	const string tmp = file + ".part";
	if (FILE *f = fopen(tmp.c_str(), "wb"))
	{
		bool ok = fwrite(&data, sizeof(data), 1, f) == 1;
		if (fclose(f) == 0 && ok && rename(tmp.c_str(), file.c_str()) == 0)
			depth_saved = data;
		else
			remove(tmp.c_str());
	}
}
static vector<PipelineRecord> pipeline_game_list;
static size_t pipeline_game_records_seen;
// Set when refresh_pipeline_lists rewrote a list (new hashes after a shader update, tags): the next save writes it.
static bool pipeline_list_dirty;
static bool pipeline_game_list_dirty;

static uint64_t pipeline_list_checksum(const vector<PipelineRecord> &list)
{
	Util::Hasher h;
	h.data(reinterpret_cast<const uint32_t *>(list.data()), list.size() * sizeof(PipelineRecord));
	return h.get();
}

static void read_pipeline_list(const string &path, vector<PipelineRecord> &list)
{
	list.clear();
	if (path.empty())
		return;
	FILE *f = fopen(path.c_str(), "rb");
	if (!f)
		return;
	PipelineListHeader header = {};
	bool ok = fread(&header, sizeof(header), 1, f) == 1 &&
	          memcmp(header.magic, pipeline_list_magic, sizeof(header.magic)) == 0 &&
	          header.version == pipeline_list_version &&
	          header.record_size == sizeof(PipelineRecord) &&
	          header.count <= pipeline_list_max;
	if (ok)
	{
		list.resize(header.count);
		ok = header.count == 0 ||
		     fread(list.data(), sizeof(PipelineRecord), header.count, f) == header.count;
	}
	fclose(f);
	if (ok)
		ok = pipeline_list_checksum(list) == header.checksum;
	if (!ok)
	{
		// A damaged or old list is ignored, and written again at the next save.
		list.clear();
		log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: ignoring a damaged pipeline list at %s.\n", path.c_str());
	}
}

static void load_pipeline_list()
{
	pipeline_records_seen = 0;
	pipeline_game_records_seen = 0;
	pipeline_list_dirty = false;
	pipeline_game_list_dirty = false;
	read_pipeline_list(pipeline_list_path, pipeline_list);
	read_pipeline_list(pipeline_game_path, pipeline_game_list);
}

// Joey64 (2026-12-27): the lists are put together on the emulation thread and written on one of their own: on a slow
// storage the rename alone held a frame up for 30 to 50 ms (f2fs_wait_on_all_pages, RG353P, twice in the first five
// seconds of a first play).
struct PipelineListWrite
{
	string path;
	PipelineListHeader header;
	vector<PipelineRecord> records;
	const char *what;
	unsigned added;
};
static std::thread pipeline_list_saver;
static std::atomic<bool> pipeline_list_saving{false};
static std::atomic<bool> pipeline_list_failed{false}; // a write failed: both lists are written again at the next save

// Adds the run's new pipelines to one list; when there are any, the list as it goes to the file is added to writes.
static void merge_pipeline_list(const string &path, vector<PipelineRecord> &list, size_t &seen, bool &dirty,
                                const vector<PipelineRecord> &built, const char *what, vector<PipelineListWrite> &writes)
{
	if (path.empty() || (built.size() == seen && !dirty))
		return;
	seen = built.size();

	// The earlier ones first, then this run's that are new; past the cap the oldest go.
	unordered_set<uint64_t> known;
	for (auto &r : list)
		known.insert(r.pipeline_hash);
	vector<PipelineRecord> merged = list;
	for (auto &r : built)
		if (known.insert(r.pipeline_hash).second)
			merged.push_back(r);
	if (merged.size() == list.size() && !dirty)
		return;
	const unsigned added = unsigned(merged.size() - list.size());
	if (merged.size() > pipeline_list_max)
		merged.erase(merged.begin(), merged.begin() + (merged.size() - pipeline_list_max));

	PipelineListHeader header = {};
	memcpy(header.magic, pipeline_list_magic, sizeof(header.magic));
	header.version = pipeline_list_version;
	header.record_size = sizeof(PipelineRecord);
	header.count = uint32_t(merged.size());
	header.checksum = pipeline_list_checksum(merged);
	list = std::move(merged);
	dirty = false;
	writes.push_back({ path, header, list, what, added });
}

static bool close_synced(FILE *f);

static void write_pipeline_lists(const vector<PipelineListWrite> &writes)
{
	for (auto &w : writes)
	{
		// Write a temporary file and rename it, so a kill mid-write can't leave a torn list.
		string tmp = w.path + ".tmp";
		FILE *f = fopen(tmp.c_str(), "wb");
		bool ok = f && fwrite(&w.header, sizeof(w.header), 1, f) == 1 &&
		          fwrite(w.records.data(), sizeof(PipelineRecord), w.records.size(), f) == w.records.size();
		if (f)
			ok = close_synced(f) && ok;
		if (ok && rename(tmp.c_str(), w.path.c_str()) == 0)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: saved %s pipeline list, %u pipelines (%u new).\n",
			       w.what, unsigned(w.records.size()), w.added);
		else
		{
			if (f)
				remove(tmp.c_str());
			pipeline_list_failed = true;
		}
	}
}

static void wait_pipeline_list_saver()
{
	if (pipeline_list_saver.joinable())
		pipeline_list_saver.join();
}

// background: skipped (false) while the last one is still written; else at shutdown, on this thread.
static bool save_pipeline_list(bool background)
{
	if (!device)
		return true;
	if (background && pipeline_list_saving)
		return false;
	wait_pipeline_list_saver();
	if (pipeline_list_failed.exchange(false))
		pipeline_list_dirty = pipeline_game_list_dirty = true;
	vector<PipelineRecord> built = device->get_pipeline_records();
	vector<PipelineListWrite> writes;
	merge_pipeline_list(pipeline_list_path, pipeline_list, pipeline_records_seen, pipeline_list_dirty, built, "shared", writes);
	merge_pipeline_list(pipeline_game_path, pipeline_game_list, pipeline_game_records_seen, pipeline_game_list_dirty,
	                    built, "this game's", writes);
	if (writes.empty())
		return true;
	if (!background)
	{
		write_pipeline_lists(writes);
		return true;
	}
	pipeline_list_saving = true;
	pipeline_list_saver = std::thread([writes]() {
		joey_name_thread("j64-plist");
		write_pipeline_lists(writes);
		pipeline_list_saving = false;
	});
	return true;
}

// Joey64 (2026-12-07): brings a loaded list up to this run's shaders. Records by tag get this run's pipeline hashes
// (after a shader-changing update), records of earlier builds by SPIR-V hash get their program's tag, so the list
// outlives the next update; doubles go. Records this run can't resolve (a texture pack's programs before a pack
// loads, another renderer setting) stay as they are.
static unsigned refresh_pipeline_list(vector<PipelineRecord> &list, bool &dirty)
{
	unordered_set<uint64_t> kept;
	vector<PipelineRecord> out;
	out.reserve(list.size());
	unsigned changed = 0;
	for (PipelineRecord r : list)
	{
		const PipelineRecord before = r;
		device->refresh_pipeline_record(r);
		if (memcmp(&before, &r, sizeof(r)) != 0)
			changed++;
		if (kept.insert(r.pipeline_hash).second)
			out.push_back(r);
		else
			changed++;
	}
	if (changed)
	{
		list.swap(out);
		dirty = true;
	}
	return changed;
}

static void refresh_pipeline_lists()
{
	unsigned a = refresh_pipeline_list(pipeline_list, pipeline_list_dirty);
	unsigned b = refresh_pipeline_list(pipeline_game_list, pipeline_game_list_dirty);
	if (a || b)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: pipeline lists brought up to these shaders: %u shared, %u this game's.\n", a, b);
}

static bool save_pipeline_cache(bool background);

// Right after the CommandProcessor is made, before any command.
static void build_pipelines_ahead()
{
	// The Preparing graphics wait (N64_RDP_PREPARE=1) saves the driver cache and the lists as it goes: no frame ends
	// during it, so a quit or a kill mid-wait lost every compile (RG353P pg1-353: each start began cold again).
	joey_prepare_tick = [] { save_pipeline_cache(true); };
	const char *env = getenv("N64_RDP_PREBUILD");
	// An empty list still builds the known pipelines (Renderer::known_pipelines, N64_RDP_KNOWN=0 turns those off).
	// Joey64 (2026-12-17): pre-build off (Adreno) still starts the exact general rasterizer and the first learned
	// variants on the worker, with no wait (Renderer::build_pipelines_ahead), with N64_RDP_EARLY=1 or 2 (rf1-1217: off by default for A/B).
	const char *early = getenv("N64_RDP_EARLY");
	if ((env && env[0] == '0' && !(early && (early[0] == '1' || early[0] == '2'))) || !frontend)
	{
		// No launch wait to end, so wait_pipelines_ahead never marks the worker free to idle: N64_COMPILE_IDLE did
		// nothing on Adreno alone (O2P rf1 arm I, 12-18: no idle line in 8 launches).
		if (frontend)
		{
			frontend->build_generals_ahead();
			frontend->allow_idle_compiles();
		}
		return;
	}
	static const bool all = [] { const char *e = getenv("N64_RDP_PREBUILD_LIST"); return e && strcmp(e, "all") == 0; }();
	// No game id (CRCs both zero): the shared list, as before.
	const vector<PipelineRecord> &prebuild_list = all || pipeline_game_path.empty() ? pipeline_list : pipeline_game_list;
	unsigned urgent = 0, background = 0;
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	frontend->build_pipelines_ahead(prebuild_list.data(), prebuild_list.size(), urgent, background);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	const char *thr = getenv("N64_RDP_PREBUILD_THREADS");
	double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: pipeline list of %u (%s): built %u ahead in %.1f ms, %u more in the background (threads %s).\n",
	       unsigned(prebuild_list.size()), &prebuild_list == &pipeline_list ? "shared" : "this game's", urgent, ms, background, thr ? thr : "1");
}

static vector<uint8_t> read_whole_file(const string &path)
{
	vector<uint8_t> data;
	if (FILE *f = fopen(path.c_str(), "rb"))
	{
		if (fseek(f, 0, SEEK_END) == 0)
		{
			long size = ftell(f);
			if (size > 0)
			{
				data.resize(size);
				rewind(f);
				if (fread(data.data(), 1, data.size(), f) != data.size())
					data.clear();
			}
		}
		fclose(f);
	}
	return data;
}

// One cache file per GPU driver (named by its pipelineCacheUUID), so switching drivers (a custom Turnip, a driver
// update) and back doesn't throw the other driver's compiled pipelines away. Keeps the current one and the newest
// kPipelineCachesKept - 1 others (azahar-rf's per-driver shader cache, 2026-12-05).
static const unsigned kPipelineCachesKept = 3;
static const char kPipelineCachePrefix[] = "parallel-rdp-pipeline-cache-";

static void prune_pipeline_caches(const string &folder, const string &keep)
{
	DIR *d = opendir(folder.c_str());
	if (!d)
		return;
	vector<std::pair<time_t, string>> others;
	const size_t prefix_len = sizeof(kPipelineCachePrefix) - 1;
	while (struct dirent *e = readdir(d))
	{
		const size_t len = strlen(e->d_name);
		if (len <= prefix_len + 4 || strncmp(e->d_name, kPipelineCachePrefix, prefix_len) != 0 ||
		    strcmp(e->d_name + len - 4, ".bin") != 0)
			continue;
		string path = folder + "/" + e->d_name;
		if (path == keep)
			continue;
		struct stat st;
		if (stat(path.c_str(), &st) == 0)
			others.emplace_back(st.st_mtime, std::move(path));
	}
	closedir(d);
	if (others.size() < kPipelineCachesKept)
		return;
	std::sort(others.begin(), others.end(), [](const std::pair<time_t, string> &a, const std::pair<time_t, string> &b) { return a.first > b.first; });
	for (size_t i = kPipelineCachesKept - 1; i < others.size(); ++i)
	{
		if (remove(others[i].second.c_str()) == 0)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: removed an old driver's pipeline cache %s.\n", others[i].second.c_str());
	}
}

static void load_pipeline_cache()
{
	const char *dir = nullptr;
	pipeline_cache_path.clear();
	pipeline_list_path.clear();
	pipeline_game_path.clear();
	vector<uint8_t> data;
	string folder;
	if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) && dir)
	{
		folder = string(dir) + "/Mupen64plus";
		pipeline_list_path = folder + "/parallel-rdp-pipelines.bin";
		if (ROM_HEADER.CRC1 || ROM_HEADER.CRC2)
		{
			char game[64]; // "/parallel-rdp-pipelines-" + 16 hex + ".bin" is 44 (40 cut the name short, 6de509e)
			// ROM_HEADER keeps the header's big-endian words; swap them as rom.c's tohl() does so the name shows the CRCs
			// the logs and ini use (little-endian hosts only, as every Joey64 target is).
			snprintf(game, sizeof(game), "/parallel-rdp-pipelines-%08x%08x.bin", unsigned(__builtin_bswap32(ROM_HEADER.CRC1)),
			         unsigned(__builtin_bswap32(ROM_HEADER.CRC2)));
			pipeline_game_path = folder + game;
		}
	}
	if (!device->can_persist_pipeline_cache())
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: pipeline cache files disabled on the Imagination proprietary driver.\n");
	else if (!folder.empty())
	{
		const auto &uuid = device->get_gpu_properties().pipelineCacheUUID;
		char hex[2 * VK_UUID_SIZE + 1];
		for (unsigned i = 0; i < VK_UUID_SIZE; ++i)
			snprintf(hex + 2 * i, 3, "%02x", uuid[i]);
		pipeline_cache_path = folder + "/" + kPipelineCachePrefix + hex + ".bin";
		data = read_whole_file(pipeline_cache_path);
		if (data.empty())
		{
			// The one file of builds before 2026-12-05: it becomes this driver's file when it is this driver's.
			const string legacy = folder + "/parallel-rdp-pipeline-cache.bin";
			vector<uint8_t> old = read_whole_file(legacy);
			if (old.size() > VK_UUID_SIZE && memcmp(old.data(), uuid, VK_UUID_SIZE) == 0)
			{
				data = std::move(old);
				if (rename(legacy.c_str(), pipeline_cache_path.c_str()) == 0)
					log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: pipeline cache moved to this driver's file.\n");
			}
			else if (old.size() > VK_UUID_SIZE)
			{
				// Another driver's: it gets that driver's name, so it is there when that driver comes back and the pruning
				// below can age it out (code review 2026-12-05 of 305353a: it stayed for good under the old name).
				char other[2 * VK_UUID_SIZE + 1];
				for (unsigned i = 0; i < VK_UUID_SIZE; ++i)
					snprintf(other + 2 * i, 3, "%02x", old[i]);
				const string to = folder + "/" + kPipelineCachePrefix + other + ".bin";
				struct stat st;
				if (stat(to.c_str(), &st) == 0 ? remove(legacy.c_str()) == 0 : rename(legacy.c_str(), to.c_str()) == 0)
					log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: the old pipeline cache is another driver's, now %s.\n", to.c_str());
			}
		}
		prune_pipeline_caches(folder, pipeline_cache_path);
	}
	// Granite checks the GPU's cache UUID and a hash, and starts fresh when they don't match.
	device->init_pipeline_cache(data.empty() ? nullptr : data.data(), data.size());
	// Only a file Granite took counts as saved (scaling 02): a refused one (another driver's, a bad hash) is written over
	// at the next save even when the rebuilt cache has its exact length.
	pipeline_cache_saved_capacity = device->pipeline_cache_took_data() ? device->get_pipeline_cache_size() : 0;
	if (!data.empty() && !device->pipeline_cache_took_data())
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: pipeline cache file refused (%u bytes), it is written over at the next save.\n", unsigned(data.size()));
	frames_since_cache_check = 0;
	syncs_since_frame_context = 0;
	words_since_frame_context = 0;
	early_frame_contexts = 0;
	cache_check_interval = 600;
	pipelines_at_last_save = 0;
	pipelines_at_list_save = 0;
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: pipeline cache %u bytes from %s.\n",
	       unsigned(data.size()), pipeline_cache_path.c_str());
	load_pipeline_list();
}

// Reads the driver's cache and writes it when it changed; on the saver thread or, at shutdown, the caller's.
// Joey64 (rf1-1217, Azahar RF idea 1 (d)): the driver cache's bytes reach the storage before the rename, so a power
// loss (a handheld's battery running out mid-play) can't leave a renamed file whose data never landed: the whole-file
// hash then fails and the next start is cold. Called off the emulation thread only (the saver thread, the warm-up,
// shutdown). N64_RDP_CACHE_FSYNC=0: close without it, as before.
static bool close_synced(FILE *f)
{
	static const bool on = !(getenv("N64_RDP_CACHE_FSYNC") && getenv("N64_RDP_CACHE_FSYNC")[0] == '0');
	bool ok = fflush(f) == 0;
	if (on && ok)
		ok = fsync(fileno(f)) == 0;
	return fclose(f) == 0 && ok;
}

static void write_pipeline_cache(Device *dev, const string &path, size_t built)
{
	auto start = std::chrono::steady_clock::now();
	const size_t capacity = dev->get_pipeline_cache_size();
	if (!capacity || capacity == pipeline_cache_saved_capacity)
		return;
	vector<uint8_t> data(capacity);
	size_t size = capacity;
	if (!dev->get_pipeline_cache_data(data.data(), size))
		return;
	// Write a temporary file and rename it, so a kill mid-write can't leave a torn cache.
	string tmp = path + ".tmp";
	FILE *f = fopen(tmp.c_str(), "wb");
	if (!f)
		return;
	bool ok = fwrite(data.data(), 1, size, f) == size;
	ok = close_synced(f) && ok;
	if (ok && rename(tmp.c_str(), path.c_str()) == 0)
	{
		pipeline_cache_saved_capacity = capacity;
		double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: saved pipeline cache, %u bytes, %.0f ms (%u pipelines compiled this run).\n",
		       unsigned(size), ms, unsigned(built));
	}
	else
		remove(tmp.c_str());
}

static void wait_pipeline_cache_saver()
{
	if (pipeline_cache_saver.joinable())
		pipeline_cache_saver.join();
}

// background: the periodic save (skipped while the last one still runs); else at shutdown, on this thread.
// Returns false when a background save was skipped.
static bool save_pipeline_cache(bool background = false)
{
	static const bool sync = getenv("N64_RDP_CACHE_SYNC") && *getenv("N64_RDP_CACHE_SYNC") == '1';
	save_pipeline_list(background && !sync);
	if (pipeline_cache_path.empty() || !device)
		return true;
	if (!background || sync)
	{
		wait_pipeline_cache_saver();
		write_pipeline_cache(device.get(), pipeline_cache_path, device->get_pipeline_records().size());
		return true;
	}
	if (pipeline_cache_saving)
		return false;
	wait_pipeline_cache_saver();
	pipeline_cache_saving = true;
	Device *dev = device.get();
	string path = pipeline_cache_path;
	size_t built = device->get_pipeline_records().size();
	pipeline_cache_saver = std::thread([dev, path, built]() {
		joey_name_thread("j64-pcache");
		write_pipeline_cache(dev, path, built);
		pipeline_cache_saving = false;
	});
	return true;
}

static vector<retro_vulkan_image> retro_images;
static vector<ImageHandle> retro_image_handles;
unsigned width, height;
unsigned overscan;
unsigned upscaling = 1;

static unsigned upscale_samples(unsigned packed) { return Upscale(packed).samples(); }

static std::string upscale_name(unsigned packed)
{
	const Upscale s(packed);
	return std::to_string(s.x) + (s.x == s.y ? "x" : "x" + std::to_string(s.y));
}

static CommandProcessorFlags upscale_flags(unsigned packed)
{
	switch (packed)
	{
		case 0:
		case 1: return 0;
		case 2: return COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT;
		case 4: return COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT;
		case 8: return COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT;
		default: return (packed << COMMAND_PROCESSOR_UPSCALING_FACTOR_SHIFT) & COMMAND_PROCESSOR_UPSCALING_FACTOR_MASK;
	}
}

unsigned downscaling_steps = 0;
bool native_texture_lod = false;
bool auto_texture_lod = false;
bool native_tex_rect = true;
bool synchronous = true, divot_filter = true, gamma_dither = true;
bool synchronous_wanted = true;

// Homebrew built with libdragon always runs synchronous: asynchronous, its CPU and RSP can read RDRAM before the RDP's
// bytes have landed, and it checks what it reads. Half-Life 64 stopped with "Out of memory" while it loaded a picture and
// BattleTryst stayed black in most starts (Mali; Adreno runs every game synchronous already). On a Mali-G52 at 1x it is
// as fast as the async read guard, which cures both too. N64_LIBDRAGON_SYNC=0 keeps the option's value.
void apply_synchronous()
{
	const char *e = getenv("N64_LIBDRAGON_SYNC");
	const bool forced = !synchronous_wanted && ROM_LIBDRAGON && !(e && e[0] == '0');
	if (forced && !synchronous && log_cb)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: libdragon homebrew: synchronous.\n");
	synchronous = synchronous_wanted || forced;
}
bool vi_aa = true, vi_scale = true, dither_filter = true;
bool interlacing = true, super_sampled_read_back = false, super_sampled_dither = true;
// Whether a new picture was scanned out since the frontend last asked (take_frame_valid). Sticky: with repeat
// skipping, one retro_run can end two refreshes, a new one and then a repeat, and the repeat must not hide the new
// image (Banjo-Kazooie/Tooie on the Duo kept showing stale and black frames with the app skipping repeats).
bool frame_valid = true;
// Joey64: the trim of the border around the game's picture (joey_note_vi_area).
static std::atomic<int> joey_vi_trim[4];
static int joey_vi_seen[4], joey_vi_held;
// The last picture's raw area (H_START, V_START), for interlaced games, whose two fields start a line apart.
static uint32_t joey_vi_last_h, joey_vi_last_v;
static bool joey_vi_published; // a game's area has been given to the app (the first one goes at once)
// Steady size (N64_VI_TRIM_STEADY=1, set by the app per game): a new area about the size of the one shown only moves
// the cut, so the picture keeps its size and shape. Resident Evil 2 moves its area a few pixels at every camera cut
// (about 20 areas, 2% apart either way; players' logs 2026-11-30/12-02), and each one re-trimmed made the picture grow
// or shrink and change shape (0.93-1.04) a few times a minute (player report, 2026-12-02).
static bool joey_vi_steady;
// The kept sizes held: each area published that wasn't a move, the 4 newest, so the game's picture comes back at
// its size after a menu or film in another area.
static int joey_vi_anchor[4][4], joey_vi_anchors;
static const int kJoeyViSteadyTol = 300; // ten thousandths of the picture: 3%, about 10 px of 320 and 7 lines of 240

// Smart sync (replaces synchronous mode when the synchronous option is on; env N64_RDP_SMART=0 gives plain
// synchronous mode again; with the option off parallel-RDP is plain async): run asynchronously, but remember
// which RDRAM pages the RDP drew into
// (color image and depth buffer rows inside the scissor). At SyncFull those pages are made inaccessible; the
// first CPU access to one (CPU load/store, dynarec, or a DMA copy, which are all CPU memcpys here) faults,
// waits for the GPU to reach that SyncFull, and unprotects them. Async speed, synchronous results for games
// that read back what the RDP drew (gopher64 does the same with interpreter hooks). Needs the RDRAM imported
// into Vulkan (VK_EXT_external_memory_host, the GPU writes the same pages) or the core's second RDRAM mapping
// (g_rdram_alias, for paraLLEl-RDP's copy-back thread). Measured: Duo (Turnip) renders RE2 and Cruis'n USA like
// sync, which async shows black, at or below sync cost; Flip (Mali) Snap 14.4 -> 5.0 ms/frame vs sync. Most games
// touch drawn pages every frame (Flip: SM64 587, OoT 599 waits per 600 SyncFulls), so it is no faster than sync
// for them and much slower than async: it replaces sync only.
extern "C" void ra_cow_drawn(uint32_t start, uint32_t end);
// N64_AGUARD_READ=1: the async guard's CPU read traps share smart sync's SIGSEGV handler (defined with AGuard below).
namespace AGuard { static bool cpu_fault(uint8_t *addr, void *uc); }
namespace Smart
{
static bool enabled;
static uint8_t *rdram;
static size_t rdram_size, page_shift;
static vector<uint8_t> dirty, locked;
static bool any_locked;
static bool copy_alias; // N64_RDP_SMART_COPY_ALIAS=1 (Joey64 sets it on the Adreno 610-640): rdp_smart_alias_base
static unsigned copies_aliased;
static volatile uint64_t sync_signal;
static struct sigaction old_action;
static bool handler_installed;
static unsigned faults, sync_count;
// Every CPU wait on the GPU since the game started (faults is reset for its log), for the app (joey64_rdp_waits).
static std::atomic<unsigned> faults_total{0};
// N64_RDP_SMART_DEBUG=1: what the waits hit (page kind 1 = color, 2 = depth, 3 = both) and who touched it
static bool debug;
static unsigned faults_kind[4];
static uint32_t last_fault_offset;
static uintptr_t last_fault_pc;
// Byte ranges drawn since the last SyncFull (drawn) and still locked (locked_ranges): a fault outside them only
// shares a page with what the RDP drew. Precise mode (default; N64_RDP_SMART_PRECISE=0 turns it off): such a fault unlocks that page without waiting,
// if it came from dynarec code (one load or store, at most 8 bytes). Anything else (a DMA or RSP memcpy, C code)
// may run on into the drawn bytes of the same page after its first fault, so it always waits: letting those
// through left Cruis'n USA's RSP looping forever on its boot screen.
static bool precise;
static vector<pair<uint32_t, uint32_t>> drawn;
// Locked byte ranges with the timeline value of the SyncFull that locked them.
struct StampedRange { uint32_t start, end; uint64_t stamp; };
static vector<StampedRange> locked_ranges;
static size_t marked_first[3], marked_end[3];

static uint64_t stamp_high;
static unsigned stamp_batches;
static uint64_t stamp_skipped;

// Per-page stamps (gopher64's idea, its RdramTracker): the timeline value of the newest SyncFull that locked each
// page. A wait is only for that SyncFull, not the newest one, and unlocks only the pages it covers. Paper Mario at
// 4x in Boo's Mansion reads an off-screen picture drawn before the frame's second SyncFull: waiting for the newest
// one waited for the whole 4x scene too (Portal: 10.7 ms a wait against 1.6 at 1x). N64_RDP_SMART_STAMP=0: the
// old way (wait for the newest SyncFull, unlock everything).
static vector<uint64_t> page_stamp;
static bool stamped = true;
static unsigned waits_earlier;
// Split waits (N64_RDP_SMART_SPLIT=0 turns it off): pages the CPU has waited on (readback) mark the images drawn
// there; when the RDP moves on from such an image to another, the timeline is signalled right away, and what was
// drawn so far gets that value (drawn_split, split_stamp) instead of the next SyncFull's. A read of it then waits
// only for the work up to that point. Paper Mario in Boo's Mansion draws two 32x65 pictures in the middle of the
// 4x main scene and reads one after the SyncFull: the wait covered the main scene's later 4x passes too.
static bool split_on = true, pending_split;
static vector<uint8_t> readback, since_split;
static vector<uint64_t> split_stamp;
static vector<StampedRange> drawn_split;
// Split stamps only for dynarec loads (N64_RDP_SPLIT_WRITES_FULL=0 turns it off, 2026-11-15): a page whose stamp is
// a split's (stamp_split) holds the image the CPU reads mid-frame, but the RDP may draw there after the split too.
// A write (a DMA, a copy, a dynarec store) that waits only for the split and unlocks the page is then overwritten by
// the later work's copy-back. Cruis'n USA at 4x: the game DMAs code to 0x480, inside the depth buffer's first page,
// after each frame; the copy-back put depth values over it about 1 run in 2 (N64_RDP_SMART_SPLIT=0: 0 of 6).
static bool split_writes_full = true;
static vector<uint8_t> stamp_split;
// The whole SyncFull's signal for a page with a split stamp. A wait for a split stamp opens such a page read-only
// (locked bit 8) while its SyncFull's work isn't done: RDP work after the split can still land on it (Cruis'n USA:
// a dynarec read on another page waited for the split, unlocked page 0, and the next code DMA there went through
// without a fault, under the depth copy-back still to come). A write then faults and waits for page_full.
static vector<uint64_t> page_full;
static unsigned split_readonly_waits, split_ro_stores;
static unsigned split_promoted;
static unsigned splits;
static unsigned faults_inside, faults_outside, faults_copy;
// A page opened that way is locked again ~0.5 ms later by a helper thread (relock_main), so a later read of its
// drawn part faults and waits again instead of seeing stale RDRAM until the next SyncFull (on Turnip/Adreno
// without host-imported RDRAM the CPU only sees RDP results after a wait). A read inside those 0.5 ms can still
// see old pixels. guard serialises page state between the emulation thread, the handler and the helper.
static vector<uint8_t> opened;
static bool any_opened;
static std::atomic_flag guard = ATOMIC_FLAG_INIT;
static sem_t relock_sem;
static bool relock_started;
struct Guard
{
	Guard() { while (guard.test_and_set(std::memory_order_acquire)) {} }
	~Guard() { guard.clear(std::memory_order_release); }
};
static uint32_t outside_page[8];
static unsigned outside_count[8];
// N64_RDP_SMART_EARLY=1 (experiment): pages drawn since the last SyncFull are protected at once (locked bit 4), and a
// CPU access to one flushes the RDP work so far and waits for it. Without it those pages are open until the SyncFull,
// so a DMA that writes them meanwhile is overwritten when the GPU's (late) results are copied back. Cruis'n USA at 4x
// (2026-11-14): the depth buffer at 0x480 shares memory with code loaded on Start; it crashed into 0x800004b8.
static bool early;
static unsigned faults_early;
static uint32_t early_last;
// N64_RDP_SMART_EMULATE=1 (experiment, 2026-11-15): a dynarec load or store whose bytes miss what the RDP drew is done
// here through g_rdram_alias and skipped, so the page stays locked and nothing waits. Precise mode opens the page for
// 0.5 ms instead (a hole Cruis'n USA's RSP falls into); page level waits for the whole frame (Thor: a CPU variable at
// 0x1657a0 shares its page with the framebuffer at 0x165900, 555 waits per 600 SyncFulls at 4x).
static bool emulate;
static unsigned faults_emulated;
// Precise mode without the open window (2026-11-16; N64_RDP_SMART_OPEN=1 gives the old way): a dynarec
// access that misses the drawn bytes unlocks the page for real when the GPU work it was locked for is already done (no
// wait, nothing stale), else is done through the alias (emulate_access) with the page left locked, else (an
// instruction emulate_access can't do) waits. The open window let anything read the page's drawn bytes for 0.5 ms
// before the GPU's results were in: Cruis'n USA's RSP looped forever in that race (2026-11-13). Cost against the open
// window (Odin 3 / Odin 2 Portal, 7 games): OoT 10-13% more CPU time a frame (its faults themselves; capping alias
// accesses a page or waiting instead made no difference), Paper Mario 12-15% less, the rest the same, geomean 0.996.
static bool open_window;
static unsigned precise_done, precise_emulated, precise_waited;
// N64_RDP_SMART_MASKCHECK=1 (debug, 2026-11-22, from gopher64's Android flicker fix #1401/#1413/#1414): without
// host-imported RDRAM the read-back copies every byte whose GPU write mask is set, and the mask keeps earlier GPU
// writes until a direct upload clears it. A store precise mode does through the alias onto such bytes can be put back
// to the old GPU value. Counts those stores (and loads, for scale) in the precise log line.
static bool maskcheck;
static const uint8_t *mask_view;
static unsigned mask_stores, mask_store_hits, mask_load_hits;

// RDP state that decides where draws land
static uint32_t color_addr, color_width, color_size, depth_addr;
static uint32_t scissor_yh, scissor_yl;
static bool depth_write;
// Lock only down to parallel-RDP's deduced height: the rows a draw writes back (2026-11-18, always on;
// DK64 +22% and Banjo-Kazooie ~2x uncapped on the Odin 2 Portal, compat 21/21 on five devices).
// N64_RDP_SMART_PRIM_ROWS=0 goes back to locking down to the scissor's bottom edge.
static bool prim_rows;
static uint32_t scissor_yl_sub;   // scissor yl in quarter lines
static bool fill_copy;

static void add_range(vector<pair<uint32_t, uint32_t>> &ranges, uint32_t start, uint32_t end)
{
	for (auto &r : ranges)
		if (start <= r.second && end >= r.first)
		{
			r.first = min(r.first, start);
			r.second = max(r.second, end);
			return;
		}
	ranges.push_back({ start, end });
}

static bool touches_locked_range(uint32_t start, uint32_t end)
{
	for (auto &r : locked_ranges)
		if (start < r.end && end > r.start)
			return true;
	return false;
}
// The same for a CPU access, in whole words (smart_words.h).
static bool touches_locked_words(uint32_t offset, uint32_t bytes)
{
	return touches_locked_range(::RDP::smart_word_start(offset), ::RDP::smart_word_end(offset + bytes));
}

static void add_locked_range(uint32_t start, uint32_t end, uint64_t stamp)
{
	for (auto &r : locked_ranges)
		if (r.stamp == stamp && start <= r.end && end >= r.start)
		{
			r.start = min(r.start, start);
			r.end = max(r.end, end);
			return;
		}
	locked_ranges.push_back({ start, end, stamp });
}
static void append_stamp(size_t first, uint32_t start, uint32_t end, uint64_t stamp)
{
	for (size_t i = first; i < locked_ranges.size(); ++i)
	{
		auto &r = locked_ranges[i];
		if (r.stamp == stamp && start <= r.end && end >= r.start)
		{
			r.start = min(r.start, start);
			r.end = max(r.end, end);
			return;
		}
	}
	locked_ranges.push_back({ start, end, stamp });
}
// The newest drawing that covers any of these bytes, in whole 32-bit words (RDRAM is kept word-swapped); 0: none, as for a
// read that is only beside a drawing: that takes the page's wait.
static uint64_t word_stamp(uint32_t offset, uint32_t bytes)
{
	uint64_t v = 0;
	const uint32_t start = ::RDP::smart_word_start(offset), end = ::RDP::smart_word_end(offset + bytes);
	for (auto &r : locked_ranges)
		if (start < r.end && end > r.start)
			v = max(v, r.stamp);
	return v;
}
// A page can hold several small pictures drawn one after another (Pokemon Snap's 32x8 tests): a load waits for the split
// that finished its own bytes, not for the page's last picture, and the page stays locked. N64_RDP_SMART_RANGE=0: the page's.
static bool range_wait;
static const uint8_t range_loads = 16; // a page and SyncFull: then the page's wait, a game that reads it all would fault on every load
static vector<uint8_t> range_left;
static unsigned range_waited;
// Conker reads a word right in front of its depth buffer every frame (0x0e9d7c, the buffer starts at 0x0e9d80): taken as 8 bytes
// it waited for the whole frame's drawing. N64_RDP_SMART_SIZE=0: 8 bytes for every access, as before 2026-12-26.
static bool exact_size;
static unsigned sized_through;
// The size of a plain LDR/STR; anything else counts as 8 bytes.
static uint32_t access_bytes(void *uc)
{
#if defined(__aarch64__)
	const uint32_t insn = *reinterpret_cast<const uint32_t *>(static_cast<ucontext_t *>(uc)->uc_mcontext.pc);
	if (((insn >> 27) & 7) == 7 && !((insn >> 26) & 1))
		return 1u << (insn >> 30);
#else
	(void)uc;
#endif
	return 8;
}
#if defined(__aarch64__)
// The address a general-register LDR/STR (unsigned immediate, register offset or unscaled immediate) starts at.
static uintptr_t access_address(const ucontext_t *uc, uint32_t insn)
{
	auto &mc = uc->uc_mcontext;
	const uint32_t rn = (insn >> 5) & 31, rm = (insn >> 16) & 31, size = insn >> 30;
	const uint64_t base = rn == 31 ? mc.sp : mc.regs[rn];
	if (((insn >> 24) & 3) == 1)
		return uintptr_t(base + (uint64_t((insn >> 10) & 0xfff) << size));
	if (!((insn >> 21) & 1))
		return uintptr_t(base + int64_t(int32_t(insn << 11) >> 23));
	uint64_t index = rm == 31 ? 0 : mc.regs[rm];
	const uint32_t option = (insn >> 13) & 7;
	if (option == 2)
		index = uint32_t(index);
	else if (option == 6)
		index = uint64_t(int64_t(int32_t(uint32_t(index))));
	return uintptr_t(base + (index << (((insn >> 12) & 1) ? size : 0)));
}
#endif
// Does the faulting AArch64 load or store at the PC for [offset, offset + size) through the alias and steps past it.
// Only LDR/STR (and LDRS*) with an unsigned immediate, a register offset or an unscaled immediate, general registers,
// no writeback, and an access aligned to its size (so it can't run into the next page). Anything else: false.
static bool emulate_access(void *uc, uint32_t offset, const uint8_t *blk = nullptr)
{
#if defined(__aarch64__)
	auto &mc = static_cast<ucontext_t *>(uc)->uc_mcontext;
	if (!g_rdram_alias)
		return false;
	uint32_t insn = *reinterpret_cast<const uint32_t *>(mc.pc);
	if (((insn >> 27) & 7) != 7 || ((insn >> 26) & 1))
		return false;
	uint32_t kind = (insn >> 24) & 3;
	if (kind == 0)
	{
		uint32_t mode = (insn >> 10) & 3;
		bool regoff = ((insn >> 21) & 1) && mode == 2;
		bool unscaled = !((insn >> 21) & 1) && mode == 0;
		if (!regoff && !unscaled)
			return false;
	}
	else if (kind != 1)
		return false;
	uint32_t size = insn >> 30, opc = (insn >> 22) & 3, rt = insn & 31;
	uint32_t bytes = 1u << size;
	if ((offset & (bytes - 1)) || offset + bytes > rdram_size)
		return false;
	// An unaligned access over a page edge can fault on its second page, with that page's first byte as the address: it
	// started before it, so its bytes aren't the ones at offset. Wait and retry it instead.
	if (bytes > 1 && !(offset & 0xfff) && access_address(static_cast<const ucontext_t *>(uc), insn) != reinterpret_cast<uintptr_t>(rdram) + offset)
		return false;
	if (size == 3 && opc >= 2)
		return false; // PRFM and the like
	if (size == 2 && opc == 3)
		return false;
	if (!blk && touches_locked_words(offset, bytes))
		return false;
	// blk (N64_PD_ZOLD, a load that waited for its own picture): a load takes its bytes from this copy of the aligned 8 bytes holding offset; no stores.
	if (blk && opc == 0)
		return false;
	uint8_t *mem = blk ? const_cast<uint8_t *>(blk) + (offset & 7) : static_cast<uint8_t *>(g_rdram_alias) + offset;
	if (opc == 0)
	{
		uint64_t v = rt == 31 ? 0 : mc.regs[rt];
		switch (bytes)
		{
		case 1: *reinterpret_cast<volatile uint8_t *>(mem) = uint8_t(v); break;
		case 2: *reinterpret_cast<volatile uint16_t *>(mem) = uint16_t(v); break;
		case 4: *reinterpret_cast<volatile uint32_t *>(mem) = uint32_t(v); break;
		default: *reinterpret_cast<volatile uint64_t *>(mem) = v; break;
		}
		cpucopy_store(offset, bytes, v); // N64_RDP_CPUCOPY: the page stays locked, so foir's copy takes the store too
	}
	else
	{
		uint64_t v;
		switch (bytes)
		{
		case 1: v = *reinterpret_cast<volatile uint8_t *>(mem); break;
		case 2: v = *reinterpret_cast<volatile uint16_t *>(mem); break;
		case 4: v = *reinterpret_cast<volatile uint32_t *>(mem); break;
		default: v = *reinterpret_cast<volatile uint64_t *>(mem); break;
		}
		if (opc >= 2)
		{
			unsigned sh = 64 - 8 * bytes;
			v = uint64_t(int64_t(v << sh) >> sh);
			if (opc == 3)
				v &= 0xffffffffu;
		}
		if (rt != 31)
			mc.regs[rt] = v;
	}
	mc.pc += 4;
	return true;
#else
	(void)uc; (void)offset;
	return false;
#endif
}

static bool from_dynarec(void *uc);
static bool dynarec_load(void *uc)
{
#if defined(__aarch64__)
	if (!from_dynarec(uc))
		return false;
	uint32_t insn = *reinterpret_cast<const uint32_t *>(static_cast<ucontext_t *>(uc)->uc_mcontext.pc);
	if (((insn >> 27) & 7) != 7 || ((insn >> 26) & 1) || ((insn >> 24) & 3) == 2 || ((insn >> 24) & 3) == 3)
		return false;
	return ((insn >> 22) & 3) != 0;
#else
	(void)uc;
	return false;
#endif
}

static bool from_dynarec(void *uc)
{
#if defined(__aarch64__)
	uintptr_t pc = static_cast<ucontext_t *>(uc)->uc_mcontext.pc;
	uintptr_t base = &base_addr_rx ? reinterpret_cast<uintptr_t>(base_addr_rx) : 0;
	return base && pc >= base && pc - base < (uintptr_t(1) << 25);
#else
	(void)uc;
	return false;
#endif
}

// parallel-RDP's ranges (N64_RDP_SMART_PRDP_RANGES=0 turns it off, 2026-11-15): each render pass copies back the bound
// colour image from row 0 and the depth image (width x rows x 2 at the mask image) whether the pass writes z or not,
// masked to bytes the GPU has written there since that page's last plain upload. A page whose upload was masked (a
// copy-back for it was still on its way) keeps its old mask, so the copy-back writes the GPU's old bytes again. RE2
// at 4x: non-z draws elsewhere with the mask image at 0x189a00 (a 512 x 150 colour image drawn earlier) copied a whole
// stale picture back over data the CPU had put there since, and the overlay unpacked from it was junk (blank end, 2-4
// of 8 runs; N64_RDP_SMART_STAMP=0, which waits for everything, 0 of 16). These rows and depth ranges are tracked
// too, but only on pages the GPU has drawn on before (gpu_wrote), so pages it never wrote (page 0's OS globals under
// a mask image left at 0) stay open.
static bool prdp_ranges = true;
static vector<uint8_t> gpu_wrote;
static unsigned prdp_pages;
static void set_pages_written(uint32_t start, uint32_t end, uint8_t kind);
static void set_pages(uint32_t start, uint32_t end, uint8_t kind)
{
	if (start >= rdram_size)
		return;
	if (end > rdram_size)
		end = rdram_size;
	ra_cow_drawn(start, end); // before the GPU gets the draw: run-ahead keeps these pages' bytes first
	if (precise || debug || emulate)
		add_range(drawn, start, end);
    // Keep exact byte coverage and the run-ahead copy above. Early
    // protection can change on faults, so always run its original loop.
    if (rg353p_native_active && !early && end > start && (kind == 1 || kind == 2))
    {
        size_t lo = start >> page_shift, hi = ((end - 1) >> page_shift) + 1;
        if (lo >= marked_first[kind] && hi <= marked_end[kind])
        {
            if (!pending_split && memchr(readback.data() + lo, 1, hi - lo))
                pending_split = true;
            return;
        }
        marked_first[kind] = lo;
        marked_end[kind] = hi;
    }
	for (size_t p = start >> page_shift; p <= ((end - 1) >> page_shift); p++)
	{
		dirty[p] |= kind;
		since_split[p] = 1;
		if (early && !(locked[p] & 4))
		{
			Guard g;
			if (!locked[p])
				mprotect(rdram + (p << page_shift), size_t(1) << page_shift, PROT_NONE);
			locked[p] |= 4;
			any_locked = true;
		}
		if (readback[p])
			pending_split = true;
		gpu_wrote[p] = 1;
	}
}

static void set_pages_written(uint32_t start, uint32_t end, uint8_t kind)
{
	if (start >= rdram_size || end <= start)
		return;
	if (end > rdram_size)
		end = rdram_size;
	size_t p0 = start >> page_shift, p1 = ((end - 1) >> page_shift) + 1;
	for (size_t p = p0; p < p1;)
	{
		if (!gpu_wrote[p] || (dirty[p] & kind)) { p++; continue; }
		size_t q = p;
		while (q < p1 && gpu_wrote[q] && !(dirty[q] & kind))
			q++;
		prdp_pages += unsigned(q - p);
		set_pages(uint32_t(max<size_t>(start, p << page_shift)), uint32_t(min<size_t>(end, q << page_shift)), kind);
		p = q;
	}
}

// N64_RDP_SMART_DEBUG: the color images drawn since the last report (address, width, size, draws, rows, and in
// which half of the SyncFull pair the last draw was), to see what the CPU reads back.
struct FbSeen { uint32_t addr, width, size, draws, rows, last_sync; };
static FbSeen fb_seen[8];
static unsigned fault_parity[2];
// N64_RDP_SMART_DEBUG: the order of color images, draws, SyncFulls and waits over a few SyncFulls once (syncs 1200-1204).
static char trace_buf[1200];
static int trace_len;
static uint32_t trace_last_addr;
static void trace(const char *fmt, uint32_t v)
{
	if (!debug || sync_count < 1200 || sync_count > 1204 || trace_len > int(sizeof(trace_buf)) - 24)
		return;
	trace_len += snprintf(trace_buf + trace_len, sizeof(trace_buf) - trace_len, fmt, v);
}
static void note_fb()
{
	if (color_addr != trace_last_addr)
	{
		trace(" D%06x", color_addr);
		trace_last_addr = color_addr;
	}
	for (auto &f : fb_seen)
		if (!f.draws || (f.addr == color_addr && f.width == color_width))
		{
			f.addr = color_addr; f.width = color_width; f.size = color_size; f.draws++;
			f.rows = max(f.rows, scissor_yl + 1);
			f.last_sync = sync_count;
			return;
		}
}

static void mark_draw(int32_t yl_sub)
{
	if (debug)
		note_fb();
	uint32_t stride = color_size ? (color_width << (color_size - 1)) : (color_width >> 1);
	uint32_t y0 = scissor_yh, y1 = scissor_yl + 1;
	if (prim_rows && yl_sub != 0x7fffffff)
	{
		// rdp_renderer.cpp update_deduced_height: the rows this pass writes back reach this far
		int32_t last = std::min<int32_t>(yl_sub - 1, int32_t(scissor_yl_sub) - 1) >> 2;
		uint32_t h = uint32_t(std::max<int32_t>(last + 1, 0));
		if (h < y1)
			y1 = h;
		if (y1 <= y0)
		{
			// nothing inside the scissor, but the write-back still covers rows 0..h
			if (prdp_ranges && stride && y1)
			{
				set_pages_written(color_addr, color_addr + y1 * stride, 1);
				set_pages_written(depth_addr, depth_addr + y1 * color_width * 2, 2);
			}
			return;
		}
	}
	if (!stride || y1 <= y0)
		return;
	set_pages(color_addr + y0 * stride, color_addr + y1 * stride, 1);
	// Match Renderer::update_deduced_height. Even a rectangle or a triangle without
	// Z coefficients can write depth, including a second mask on an already dirty page.
	if (depth_write)
		set_pages(depth_addr + y0 * color_width * 2, depth_addr + y1 * color_width * 2, 2);
	if (prdp_ranges)
	{
		if (y0)
			set_pages_written(color_addr, color_addr + y0 * stride, 1);
		if (depth_write)
		{
			if (y0)
				set_pages_written(depth_addr, depth_addr + y0 * color_width * 2, 2);
		}
		else
			set_pages_written(depth_addr, depth_addr + y1 * color_width * 2, 2);
	}
}

// Coalesced mprotect over runs of pages where pick(p) is set.
template <typename F>
static void protect_runs(F pick, int prot)
{
	size_t n = dirty.size();
	for (size_t p = 0; p < n;)
	{
		if (!pick(p)) { p++; continue; }
		size_t q = p;
		while (q < n && pick(q))
			q++;
		if ((prot & PROT_WRITE) && cpucopy_active())
		{
			// N64_RDP_CPUCOPY: the CPU may write these pages from now on. The GPU is done with them, so compare foir's
			// copy with what it wrote (_VERIFY), then let foir copy them in again when it next needs them.
			if (cpucopy_verify_on)
				cpucopy_verify(uint32_t(p << page_shift), uint32_t(q << page_shift), cpucopy_stamp);
			cpucopy_release(uint32_t(p << page_shift), uint32_t(q << page_shift));
		}
		mprotect(rdram + (p << page_shift), (q - p) << page_shift, prot);
		p = q;
	}
}

// N64_RDP_CPUCOPY_VERIFY=2 (diagnosis, slow): before pages are given back, the GPU finishes everything queued, so the
// compare sees both copies at the same point. Returns that timeline value, else 0. Same signal + wait as the early path.
static bool cpucopy_strict;
static uint64_t cpucopy_catch_up()
{
	if (!cpucopy_strict || !frontend || !cpucopy_active())
		return 0;
	uint64_t v = frontend->signal_timeline();
	frontend->wait_for_timeline(v);
	return v;
}

// reached: the timeline value the GPU is known to have reached (0 = sync_signal, what every plain wait waits for).
static void unlock_all(uint64_t reached = 0, bool catch_up = true)
{
	uint64_t all = catch_up ? cpucopy_catch_up() : 0;
	Guard g;
	cpucopy_stamp = all ? all : reached ? reached : sync_signal;
	if (any_opened)
	{
		fill(opened.begin(), opened.end(), 0);
		any_opened = false;
	}
	if (!any_locked)
		return;
	protect_runs([](size_t p) { return locked[p] != 0; }, PROT_READ | PROT_WRITE);
	fill(locked.begin(), locked.end(), 0);
	any_locked = false;
	locked_ranges.clear();
}

// Unlocks the pages (and ranges) locked by SyncFulls up to stamp, which the GPU has reached.
static void unlock_upto(uint64_t stamp)
{
	uint64_t all = cpucopy_catch_up();
	Guard g;
	cpucopy_stamp = all ? all : stamp;
	if (any_opened)
	{
		bool still = false;
		for (size_t p = 0; p < opened.size(); p++)
			if (opened[p])
			{
				if (page_stamp[p] <= stamp)
					opened[p] = 0;
				else
					still = true;
			}
		any_opened = still;
	}
	if (!any_locked)
		return;
	auto ro = [stamp](size_t p) { return split_writes_full && stamp_split[p] && page_full[p] > stamp; };
	protect_runs([stamp, &ro](size_t p) {
		if (!locked[p] || (locked[p] & 4))
			return false;
		if (locked[p] & 8)
			return page_full[p] <= stamp;
		return page_stamp[p] <= stamp && !ro(p);
	}, PROT_READ | PROT_WRITE);
	protect_runs([stamp, &ro](size_t p) {
		return locked[p] && !(locked[p] & (4 | 8)) && page_stamp[p] <= stamp && ro(p);
	}, PROT_READ);
	bool still = false;
	for (size_t p = 0; p < locked.size(); p++)
		if (locked[p])
		{
			if (locked[p] & 4)
			{
				if (page_stamp[p] <= stamp)
					locked[p] = 4;
				still = true;
			}
			else if (locked[p] & 8)
			{
				if (page_full[p] <= stamp)
					locked[p] = 0;
				else
					still = true;
			}
			else if (page_stamp[p] <= stamp)
			{
				if (ro(p))
				{
					locked[p] = 8;
					still = true;
				}
				else
					locked[p] = 0;
			}
			else
				still = true;
		}
	any_locked = still;
	size_t n = 0;
	for (auto &r : locked_ranges)
		if (r.stamp > stamp)
			locked_ranges[n++] = r;
	locked_ranges.resize(n);
}

static void *relock_main(void *)
{
	joey_name_thread("j64-relock");
	for (;;)
	{
		while (sem_wait(&relock_sem) != 0) {}
		usleep(500);
		Guard g;
		if (!any_opened)
			continue;
		// Mark first, then protect: the emulation thread may fault on the page the moment it is protected, and the
		// handler passes faults on unmarked pages on as crashes (OoT and Banjo-Tooie died that way on the Duo).
		any_locked = true;
		for (size_t p = 0; p < opened.size(); p++)
			if (opened[p])
			{
				locked[p] = 1;
				opened[p] = 0;
				std::atomic_thread_fence(std::memory_order_seq_cst);
				mprotect(rdram + (p << page_shift), size_t(1) << page_shift, PROT_NONE);
			}
		any_opened = false;
	}
	return nullptr;
}

static void split_now()
{
	pending_split = false;
    marked_end[1] = marked_end[2] = 0;
	uint64_t v = frontend->signal_timeline();
	splits++;
	for (auto &r : drawn)
		drawn_split.push_back({ r.first, r.second, v });
	drawn.clear();
	for (size_t p = 0; p < dirty.size(); p++)
		if (dirty[p] && since_split[p])
		{
			split_stamp[p] = v;
			since_split[p] = 0;
		}
}

static void on_sync_full()
{
	sync_signal = frontend->signal_timeline();
	if (maskcheck && !mask_view)
		mask_view = frontend->debug_write_mask();
	trace(" |S%u|", sync_count + 1);
	trace_last_addr = 0;
	if (debug && sync_count == 1205 && trace_len)
	{
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart trace:%s\n", trace_buf);
		trace_len = 0;
	}
	if (++sync_count % 600 == 0)
	{
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart sync: %u CPU waits in the last 600 SyncFulls.\n", faults);
		if (cpucopy_active())
		{
			char ccb[1400];
			cpucopy_report(ccb, sizeof(ccb));
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: %s (600 SyncFulls).\n", ccb);
		}
		if (early)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart early: %u waits on pages drawn before their SyncFull, last at 0x%06x\n",
			       faults_early, early_last);
			faults_early = 0;
		}
		faults = 0;
		if (copy_alias)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart copy alias: %u copies with a known range went through the alias\n", copies_aliased);
			copies_aliased = 0;
		}
		if (prdp_ranges)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart ranges: %u pages beside the drawn rows (rows above the scissor, depth of non-z draws)\n", prdp_pages);
			prdp_pages = 0;
		}
		if (split_on && split_writes_full)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart split: %u writes waited for the whole SyncFull, %u on read-only pages, %u stores through the alias\n",
			       split_promoted, split_readonly_waits, split_ro_stores);
			split_ro_stores = 0;
			split_promoted = 0;
			split_readonly_waits = 0;
		}
		if (emulate)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart emulate: %u accesses done through the alias\n", faults_emulated);
			faults_emulated = 0;
		}
		if (precise && !open_window)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart precise: beside the drawn bytes %u found the GPU done, %u went through the alias, %u waited\n",
			       precise_done, precise_emulated, precise_waited);
			precise_done = precise_emulated = precise_waited = 0;
			if (range_waited)
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart sync: %u loads waited for their own picture, not the page's last (last 600 SyncFulls)\n", range_waited);
			range_waited = 0;
			if (sized_through)
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart sync: %u accesses next to a picture, not in it, didn't count as reads of it (last 600 SyncFulls)\n", sized_through);
			sized_through = 0;
			if (maskcheck)
			{
				// Control: how much of RDRAM the mask marks GPU-written right now (a view that always reads 0 shows here).
				size_t set = 0;
				if (mask_view)
					for (size_t b = 0; b < rdram_size; b += 64)
						set += mask_view[b] != 0;
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart maskcheck: mask %s (%zu of %zu sampled bytes set), %u stores through the alias, %u on GPU-written bytes, %u loads on them\n",
				       mask_view ? "mapped" : "not mapped", set, rdram_size / 64, mask_stores, mask_store_hits, mask_load_hits);
			}
			mask_stores = mask_store_hits = mask_load_hits = 0;
		}
		if (debug)
		{
			Dl_info info = {};
			const char *who = (last_fault_pc && dladdr(reinterpret_cast<void *>(last_fault_pc), &info) && info.dli_sname)
			                      ? info.dli_sname : "JIT or unknown";
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart debug: color %u, depth %u, both %u; last at 0x%06x (color 0x%06x w %u, depth 0x%06x) by %s\n",
			       faults_kind[1], faults_kind[2], faults_kind[3], last_fault_offset, color_addr, color_width, depth_addr, who);
			faults_kind[1] = faults_kind[2] = faults_kind[3] = 0;
			char pages[160];
			int n = 0;
			for (int i = 0; i < 8 && outside_count[i] && n < int(sizeof(pages)) - 24; i++)
				n += snprintf(pages + n, sizeof(pages) - n, " 0x%06x:%u", outside_page[i], outside_count[i]);
			pages[n] = 0;
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart debug: %u faults inside drawn bytes, %u copies starting outside them, %u dynarec accesses only on a shared page;%s\n",
			       faults_inside, faults_copy, faults_outside, pages);
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart debug: %u waits for an earlier SyncFull than the newest (stamps %s), %u splits\n",
			       waits_earlier, stamped ? "on" : "off", splits);
			splits = 0;
			char fbs[400];
			int m = 0;
			for (auto &f : fb_seen)
				if (f.draws && m < int(sizeof(fbs)) - 60)
					m += snprintf(fbs + m, sizeof(fbs) - m, " 0x%06x w%u s%u rows %u draws %u%s;", f.addr, f.width, f.size,
					              f.rows, f.draws, (f.last_sync & 1) ? " odd" : " even");
			fbs[m] = 0;
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart debug: waits after an even SyncFull %u, odd %u; images:%s\n", fault_parity[0], fault_parity[1], fbs);
			fault_parity[0] = fault_parity[1] = 0;
			memset(fb_seen, 0, sizeof(fb_seen));
			faults_inside = faults_outside = faults_copy = 0;
			waits_earlier = 0;
			memset(outside_count, 0, sizeof(outside_count));
		}
	}
	Guard g;
    if (!rg353p_native_active)
    {
        for (auto &r : drawn)
            add_locked_range(r.first, r.second, sync_signal);
        drawn.clear();
        for (auto &r : drawn_split)
            add_locked_range(r.start, r.end, r.stamp);
        drawn_split.clear();
    }
    else
    {
        // Only equal stamps can merge. Never assume ordering within a
        // batch (split draws arrive last) or across timeline resets.
        const size_t base = locked_ranges.size();
        const uint64_t old_high = stamp_high;
        auto add = [&](uint32_t lo, uint32_t hi, uint64_t v) {
            size_t first = v > old_high ? base : 0;
            stamp_skipped += first;
            append_stamp(first, lo, hi, v);
            stamp_high = max(stamp_high, v);
        };
        for (auto &r : drawn)
            add(r.first, r.second, sync_signal);
        for (auto &r : drawn_split)
            add(r.start, r.end, r.stamp);
        if (++stamp_batches == 1)
            log_cb(RETRO_LOG_INFO, "RG353 stamp batches %u retained %zu skipped %llu\n",
                   stamp_batches, base, (unsigned long long)stamp_skipped);
        drawn.clear();
        drawn_split.clear();
    }
	pending_split = false;
    marked_end[1] = marked_end[2] = 0;
	protect_runs([](size_t p) { return dirty[p] && (!locked[p] || (locked[p] & 8)); }, PROT_NONE);
	for (size_t p = 0; p < dirty.size(); p++)
		if (dirty[p])
		{
			locked[p] = (locked[p] & 3) | dirty[p];
			page_stamp[p] = (since_split[p] || !split_stamp[p]) ? sync_signal : split_stamp[p];
			stamp_split[p] = page_stamp[p] != sync_signal;
			page_full[p] = sync_signal;
			split_stamp[p] = 0;
			since_split[p] = 0;
			range_left[p] = range_loads;
			dirty[p] = 0;
			any_locked = true;
		}
	// N64_RDP_CPUCOPY: a page foir owns that stays unlocked can be written by the CPU, the RSP or a DMA without a fault,
	// so foir's copy of it can't be trusted: foir copies it in again when it next draws there. (Snap: compare mode found
	// pages foir owned by the scissor rows that parallel-RDP drew nothing into.)
	if (cpucopy_active())
		for (size_t p = 0; p < locked.size(); p++)
			if (!locked[p])
				cpucopy_release(uint32_t(p << page_shift), uint32_t((p + 1) << page_shift));
}

// A rule for new code (audit 3 L6): this handler waits for the GPU (a mutex and condition variable) and posts a
// semaphore, which is safe only because the thread that faults never holds a lock those need. So nothing inside
// parallel-RDP or the dynarec's compile worker may touch the primary RDRAM mapping: they go through g_rdram_alias.
static void handler(int sig, siginfo_t *info, void *uc)
{
	uint8_t *addr = static_cast<uint8_t *>(info->si_addr);
	if (any_locked && addr >= rdram && addr < rdram + rdram_size && locked[size_t(addr - rdram) >> page_shift])
	{
		if (debug)
		{
			faults_kind[locked[size_t(addr - rdram) >> page_shift] & 3]++;
			last_fault_offset = uint32_t(addr - rdram);
			fault_parity[sync_count & 1]++;
			trace(" W%06x", uint32_t(addr - rdram));
#if defined(__aarch64__)
			last_fault_pc = static_cast<ucontext_t *>(uc)->uc_mcontext.pc;
#endif
		}
		uint32_t offset = uint32_t(addr - rdram);
		if (locked[offset >> page_shift] & 8)
		{
			// A dynarec store goes through the alias and the page stays read-only (Paper Mario in Boo's Mansion
			// writes next to the picture it just read, every frame: waiting took 3.4 -> 8.9 ms at 4x). Copies and
			// DMAs (Cruis'n USA's code load) wait for the whole SyncFull.
			if (from_dynarec(uc) && emulate_access(uc, offset))
			{
				split_ro_stores++;
				return;
			}
			uint64_t full = page_full[offset >> page_shift];
			frontend->wait_for_timeline(full);
			unlock_upto(full);
			split_readonly_waits++;
			faults++;
			faults_total.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		bool inside = !(precise || debug || emulate) || touches_locked_words(offset, 8);
		bool single = (precise || debug || emulate) && from_dynarec(uc);
		if (exact_size && single)
		{
			const bool sized = touches_locked_words(offset, access_bytes(uc));
			if (inside && !sized)
				sized_through++;
			inside = sized;
		}
		if (cpucopy_answer_on && single && !(locked[offset >> page_shift] & 4) && dynarec_load(uc))
		{
			// Stage 2 (N64_RDP_CPUCOPY_ANSWER): foir's bytes for the page instead of the GPU's. The page turns read-only
			// as a split page (& 8): loads run free, a store waits for the page's SyncFull, and the GPU then writes the
			// same bytes. A later draw there locks it again (dirty pages with & 8 go back to PROT_NONE at SyncFull).
			size_t p = offset >> page_shift;
			uint32_t lo = uint32_t(p << page_shift);
			const uint8_t *src = cpucopy_answer(lo);
			if (src)
			{
				uint8_t *alias = static_cast<uint8_t *>(g_rdram_alias);
				uint32_t hi = lo + (1u << page_shift);
				for (auto &r : locked_ranges)
				{
					uint32_t s = max(r.start, lo), e = min(r.end, hi);
					if (s < e)
						memcpy(alias + s, src + s, e - s);
				}

				{
					Guard g;
					mprotect(rdram + lo, size_t(1) << page_shift, PROT_READ);
					locked[p] = (locked[p] & 3) | 8;
				}
				return; // the load is retried on the read-only page
			}
		}
		if (emulate && !inside && single && emulate_access(uc, offset))
		{
			faults_emulated++;
			return;
		}
		if (debug)
		{
			if (inside)
				faults_inside++;
			else if (!single)
				faults_copy++;
			else
			{
				faults_outside++;
				uint32_t page = offset >> page_shift << page_shift;
				for (int i = 0; i < 8; i++)
					if (!outside_count[i] || outside_page[i] == page)
					{
						outside_page[i] = page;
						outside_count[i]++;
						break;
					}
			}
		}
		if (early && (locked[offset >> page_shift] & 4))
		{
			// Drawn since the last SyncFull: flush what the RDP has so far and wait for all of it.
			uint64_t v = frontend->signal_timeline();
			frontend->wait_for_timeline(v);
			faults_early++;
			early_last = offset;
			unlock_all(v);
			faults++;
			faults_total.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (precise && !inside && single && !open_window)
		{
			// Only shares a page with the drawing. GPU work for the page done: unlock it as a wait would, without the
			// wait. Not done: do this one access through the alias and keep the page locked.
			uint64_t stamp = sync_signal;
			if (stamped)
			{
				stamp = page_stamp[offset >> page_shift];
				if (!stamp || stamp > sync_signal)
					stamp = sync_signal;
				if (split_writes_full && stamp < sync_signal && stamp_split[offset >> page_shift] && !dynarec_load(uc))
					stamp = sync_signal;
			}
			if (frontend->timeline_reached(stamp))
			{
				if (stamped)
					unlock_upto(stamp);
				else
					unlock_all();
				precise_done++;
				return; // retried on the unlocked page
			}
			if (maskcheck && mask_view)
			{
				uint32_t insn = *reinterpret_cast<const uint32_t *>(static_cast<ucontext_t *>(uc)->uc_mcontext.pc);
				uint32_t bytes = 1u << (insn >> 30);
				bool store = ((insn >> 22) & 3) == 0;
				bool hit = false;
				for (uint32_t i = 0; i < bytes && offset + i < rdram_size; i++)
					hit |= mask_view[offset + i] != 0;
				if (emulate_access(uc, offset))
				{
					if (store)
						mask_stores++;
					if (hit)
						(store ? mask_store_hits : mask_load_hits)++;
					precise_emulated++;
					return;
				}
			}
			else if (emulate_access(uc, offset))
			{
				precise_emulated++;
				return;
			}
			precise_waited++; // and on to the wait below
		}
		if (precise && !inside && single && open_window)
		{
			// Only shares a page with the drawing: let this access through without waiting for the GPU.
			size_t p = offset >> page_shift;
			{
				Guard g;
				cpucopy_release(uint32_t(p << page_shift), uint32_t((p + 1) << page_shift));
				mprotect(rdram + (p << page_shift), size_t(1) << page_shift, PROT_READ | PROT_WRITE);
				locked[p] = 0;
				opened[p] = 1;
				any_opened = true;
			}
			sem_post(&relock_sem); // async-signal-safe
			return;
		}
		if (stamped)
		{
			uint64_t stamp = page_stamp[offset >> page_shift];
			if (!stamp || stamp > sync_signal)
				stamp = sync_signal;
			if (split_writes_full && stamp < sync_signal && stamp_split[offset >> page_shift] && !dynarec_load(uc))
			{
				stamp = sync_signal;
				split_promoted++;
			}
			if (split_on)
				readback[offset >> page_shift] = 1;
			if (range_wait && single && inside && range_left[offset >> page_shift] && !(locked[offset >> page_shift] & 4) && dynarec_load(uc))
			{
				const uint64_t own = word_stamp(offset, access_bytes(uc));
				if (own && own < stamp && !frontend->timeline_reached(stamp))
				{
					frontend->wait_for_timeline(own);
					if (emulate_access(uc, offset, static_cast<const uint8_t *>(g_rdram_alias) + (offset & ~7u)))
					{
						range_left[offset >> page_shift]--;
						range_waited++;
						faults++;
						faults_total.fetch_add(1, std::memory_order_relaxed);
						return;
					}
				}
			}
			if (debug && stamp < sync_signal)
				waits_earlier++;
			frontend->wait_for_timeline(stamp);
			unlock_upto(stamp);
		}
		else
		{
			frontend->wait_for_timeline(sync_signal);
			unlock_all();
		}
		faults++;
		faults_total.fetch_add(1, std::memory_order_relaxed);
		return; // the access is retried, now with the RDP's results in RDRAM
	}
	// N64_AGUARD_READ=1 (async): a page the async guard shut for its drawn bytes.
	if (AGuard::cpu_fault(addr, uc))
		return;
	// Not ours: hand it on.
	if (old_action.sa_flags & SA_SIGINFO)
	{
		if (old_action.sa_sigaction)
			old_action.sa_sigaction(sig, info, uc);
	}
	else if (old_action.sa_handler == SIG_DFL)
	{
		sigaction(sig, &old_action, nullptr);
		raise(sig);
	}
	else if (old_action.sa_handler != SIG_IGN)
		old_action.sa_handler(sig);
}

// After a full GPU drain, discard completed draws and their timeline values.
// Used at CommandProcessor rebuild and when a state splits a display list.
static void reset_after_drain()
{
	if (!enabled)
		return;
	cpucopy_reset();
	unlock_all(0, false);
	fill(dirty.begin(), dirty.end(), 0);
	drawn.clear();
	drawn_split.clear();
	fill(since_split.begin(), since_split.end(), 0);
	fill(split_stamp.begin(), split_stamp.end(), 0);
	pending_split = false;
    marked_end[1] = marked_end[2] = 0;
	sync_signal = 0;
}

static bool requested()
{
	const char *env = getenv("N64_RDP_SMART");
	return !env || env[0] != '0';
}

// host_imported: the GPU writes these pages itself. Otherwise paraLLEl-RDP copies results back on a worker
// thread, which must use g_rdram_alias so it never touches a protected page.
// Copies that know their range (memory.h rdp_smart_alias_base; ported from wip/w2-1129 02bab06 for Run 3 row 31; on with
// N64_RDP_SMART_COPY_ALIAS=1, which Joey64 sets on the Adreno 610-640 since 2026-12-08; RG 55G1
// uncapped OoT +9%, Cruis'n USA +19%, Duo Lite capped OoT +20%, Cruis'n USA +18%, Pokemon Snap level on both, no gain on
// Mali): SI DMA, SP DMA and the dynarec's code check go through g_rdram_alias when the
// range's pages are locked but it misses every byte the RDP drew, so the copy needn't wait. Writes as precise mode's
// dynarec stores do, only when every page of the range is locked (an unlocked one must take the normal write so
// run-ahead's copy-on-write sees it), never on a split-read-only page (bit 8), and
// never while foir's CPU copy is on (its shadow takes only the dynarec's stores). Runs on the emulation thread, which locks and unlocks.
extern "C" void *rdp_smart_alias_base(uint32_t offset, uint32_t len, int write)
{
	if (!copy_alias || !any_locked || !precise || early || open_window || !g_rdram_alias || !rdram || !len)
		return nullptr;
	if (size_t(offset) + len > rdram_size)
		return nullptr;
	size_t p0 = offset >> page_shift, p1 = (size_t(offset) + len - 1) >> page_shift;
	bool hit = false;
	for (size_t p = p0; p <= p1; p++)
		if (locked[p])
		{
			hit = true;
			if (write && (locked[p] & 8))
				return nullptr;
		}
		else if (write)
			return nullptr; // an unlocked page still faults for run-ahead/rollback's copy-on-write, which the alias skips
	if (write && cpucopy_active())
		return nullptr; // N64_RDP_CPUCOPY: a DMA through the alias would leave foir's shadow of an owned page stale
	if (!hit || touches_locked_range(offset, offset + len))
		return nullptr;
	copies_aliased++;
	return g_rdram_alias;
}

static void init(void *rdram_ptr, size_t size, bool host_imported)
{
	enabled = false;
	if (!requested())
		return;
	if (!host_imported && !g_rdram_alias)
	{
		log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: smart sync needs shared RDRAM or VK_EXT_external_memory_host, staying as configured.\n");
		return;
	}
	const char *dbg = getenv("N64_RDP_SMART_DEBUG");
	debug = dbg && dbg[0] == '1';
	const char *pre = getenv("N64_RDP_SMART_PRECISE");
	precise = !(pre && pre[0] == '0');
	const char *rgs = getenv("N64_RDP_SMART_RANGE");
	range_wait = g_rdram_alias && !(rgs && rgs[0] == '0');
	range_waited = 0;
	const char *szs = getenv("N64_RDP_SMART_SIZE");
	exact_size = !(szs && szs[0] == '0');
	sized_through = 0;
    stamp_high = 0;
    stamp_batches = 0;
    stamp_skipped = 0;
	const char *ear = getenv("N64_RDP_SMART_EARLY");
	early = ear && ear[0] == '1';
	faults_early = 0;
	const char *emu = getenv("N64_RDP_SMART_EMULATE");
	emulate = emu && emu[0] == '1' && g_rdram_alias;
	faults_emulated = 0;
	const char *opw = getenv("N64_RDP_SMART_OPEN");
	open_window = opw && opw[0] == '1';
	precise_done = precise_emulated = precise_waited = 0;
	const char *mck = getenv("N64_RDP_SMART_MASKCHECK");
	maskcheck = mck && mck[0] == '1';
	mask_view = nullptr;
	mask_stores = mask_store_hits = mask_load_hits = 0;
	const char *stp = getenv("N64_RDP_SMART_STAMP");
	stamped = !(stp && stp[0] == '0');
	const char *spl = getenv("N64_RDP_SMART_SPLIT");
	split_on = stamped && !(spl && spl[0] == '0');
	waits_earlier = 0;
	splits = 0;
	pending_split = false;
    marked_end[1] = marked_end[2] = 0;
	drawn_split.clear();
	drawn.clear();
	locked_ranges.clear();
	long ps = sysconf(_SC_PAGESIZE);
	page_shift = 0;
	while ((size_t(1) << page_shift) < size_t(ps))
		page_shift++;
	rdram = static_cast<uint8_t *>(rdram_ptr);
	rdram_size = size;
	dirty.assign(size >> page_shift, 0);
	range_left.assign(size >> page_shift, 0);
	locked.assign(size >> page_shift, 0);
	page_stamp.assign(size >> page_shift, 0);
	readback.assign(size >> page_shift, 0);
	since_split.assign(size >> page_shift, 0);
	gpu_wrote.assign(size >> page_shift, 0);
	stamp_split.assign(size >> page_shift, 0);
	page_full.assign(size >> page_shift, 0);
	split_readonly_waits = 0;
	{
		const char *ca = getenv("N64_RDP_SMART_COPY_ALIAS");
		copy_alias = ca && ca[0] == '1';
		copies_aliased = 0;
		if (copy_alias)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart copy alias on\n");
	}
	{
		const char *ppr = getenv("N64_RDP_SMART_PRDP_RANGES");
		prdp_ranges = !(ppr && ppr[0] == '0');
		const char *prw = getenv("N64_RDP_SMART_PRIM_ROWS");
		prim_rows = !(prw && prw[0] == '0');
		if (!prim_rows)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart sync locks rows down to the scissor's bottom (N64_RDP_SMART_PRIM_ROWS=0).\n");
		prdp_pages = 0;
		const char *swf = getenv("N64_RDP_SPLIT_WRITES_FULL");
		split_writes_full = !(swf && swf[0] == '0');
		split_promoted = 0;
	}
	split_stamp.assign(size >> page_shift, 0);
	opened.assign(size >> page_shift, 0);
	any_opened = false;
	if (precise && open_window && !relock_started)
	{
		pthread_t t;
		sem_init(&relock_sem, 0, 0);
		relock_started = pthread_create(&t, nullptr, relock_main, nullptr) == 0;
		if (relock_started)
			pthread_detach(t);
		else
			precise = false;
	}
	any_locked = false;
	faults = 0;
	if (!handler_installed)
	{
		struct sigaction sa = {};
		sa.sa_sigaction = handler;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigemptyset(&sa.sa_mask);
		if (sigaction(SIGSEGV, &sa, &old_action) != 0)
			return;
		handler_installed = true;
	}
	enabled = true;
	{
		// N64_RDP_CPUCOPY=1 (dev, off by default): foir draws every command into its own copy of RDRAM.
		// Stage 1: N64_RDP_CPUCOPY_VERIFY=1 compares it with the GPU's bytes whenever a page goes back to the CPU.
		// 1x only (upscaled, RDRAM may hold a downsample); needs the alias (not host-imported RDRAM).
		const char *cc = getenv("N64_RDP_CPUCOPY");
		const char *ccv = getenv("N64_RDP_CPUCOPY_VERIFY");
		const char *cct = getenv("N64_RDP_CPUCOPY_THREADS");
		cpucopy_verify_on = ccv && (ccv[0] == '1' || ccv[0] == '2');
		cpucopy_strict = ccv && ccv[0] == '2';
		cpucopy_deinit();
		if (cc && cc[0] == '1')
		{
			if (host_imported || !g_rdram_alias)
				log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: cpu copy: needs the RDRAM alias (not host-imported RDRAM), off.\n");
			else if (active_upscaling > 1 && !(getenv("N64_RDP_CPUCOPY_UPSCALED") && getenv("N64_RDP_CPUCOPY_UPSCALED")[0] == '1' && !cpucopy_verify_on))
				// N64_RDP_CPUCOPY_UPSCALED=1 (measurement): answer reads upscaled too. foir draws 1x, so reads get native
				// bytes where the GPU would give its downsample; the compare is meaningless there, so not with VERIFY.
				log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: cpu copy: 1x only, off at %ux.\n", active_upscaling);
			else if (cpucopy_init(static_cast<const uint8_t *>(g_rdram_alias), uint32_t(size), cct ? atoi(cct) : 2))
			{
				const char *cca = getenv("N64_RDP_CPUCOPY_ANSWER");
				cpucopy_answer_on = cca && cca[0] == '1' && !cpucopy_verify_on && precise;
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: cpu copy on (foir, %d workers%s%s).\n", cct ? atoi(cct) : 2,
				       cpucopy_verify_on ? ", compare" : "", cpucopy_answer_on ? ", answers reads" : "");
			}
		}
		else
			cpucopy_answer_on = false;
	}
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: smart sync on (%ld-byte pages%s%s).\n", ps, precise ? (open_window ? ", precise, open window" : ", precise") : "",
	       stamped ? (split_on ? ", per-SyncFull waits, split waits" : ", per-SyncFull waits") : "");
}

static void deinit()
{
	if (enabled)
		unlock_all(0, false);
	enabled = false;
}

static void track(RDP::Op op, uint32_t w1, uint32_t w2)
{
	switch (op)
	{
	case RDP::Op::SetColorImage:
		if (pending_split && (w2 & 0x00FFFFFF) != color_addr)
			split_now();
		color_addr = w2 & 0x00FFFFFF;
		color_size = (w1 >> 19) & 3;
		color_width = (w1 & 0x3FF) + 1;
		break;
	case RDP::Op::SetMaskImage:
		depth_addr = w2 & 0x00FFFFFF;
		break;
	case RDP::Op::SetScissor:
		scissor_yh = (w1 & 0xFFF) >> 2;
		scissor_yl = (w2 & 0xFFF) >> 2;
		scissor_yl_sub = w2 & 0xFFF;
		break;
	case RDP::Op::SetOtherModes:
		// 1/2-cycle mode with Z update writes the depth buffer
		depth_write = ((w1 >> 20) & 2) == 0 && ((w2 >> 5) & 1);
		fill_copy = ((w1 >> 20) & 2) != 0;
		break;
	case RDP::Op::FillTriangle:
	case RDP::Op::TextureTriangle:
	case RDP::Op::ShadeTriangle:
	case RDP::Op::ShadeTextureTriangle:
	case RDP::Op::FillZBufferTriangle:
	case RDP::Op::TextureZBufferTriangle:
	case RDP::Op::ShadeZBufferTriangle:
	case RDP::Op::ShadeTextureZBufferTriangle:
		mark_draw(int32_t(w1 << 18) >> 18);
		break;
	case RDP::Op::TextureRectangle:
	case RDP::Op::TextureRectangleFlip:
	case RDP::Op::FillRectangle:
		mark_draw(int32_t((w1 & 0xFFF) | (fill_copy ? 3u : 0u)));
		break;
	default:
		break;
	}
}
}

// Async DMA guard (on by default, N64_RDP_ASYNC_GUARD=0 = off; 2026-12-07; Hey You, Pikachu! on Mali): plain async parallel-RDP copies what
// it drew back to RDRAM on a worker whenever the GPU gets there, so a DMA the game makes after a frame into memory that
// frame drew into (Pikachu frees its Z buffer at a scene change and loads a compressed file there) can be overwritten
// by the late copy-back. The guard marks the 4 KB pages each draw can write (colour and depth rows 0 to the scissor's
// bottom, as the copy-back covers), stamps them with a timeline value at SyncFull, and a cart, RSP or SI DMA into such
// a page waits for that stamp (or for everything, for a page drawn since the last SyncFull). CPU stores aren't covered.
extern "C" int rdram_dma_guard_src; // rdram.c: 1 while parallel-RSP's own DMA calls the guard
namespace AGuard
{
static bool enabled;
static uint32_t prefix_base[2], prefix_limit[2];
static uint64_t prefix_walk, prefix_skip;
static vector<uint64_t> stamp;   // per page: 0 clean, else the timeline value covering its last draw
static vector<uint8_t> open_;    // per page: drawn since the last SyncFull
static vector<uint32_t> open_list;
static uint32_t color_addr, color_size, color_width, depth_addr, scissor_yl, scissor_yl_sub;
static bool depth_write, fill_copy;
static unsigned waits, waits_total, checks;
// Dev (2026-12-08): which of the waits came from parallel-RSP's own DMA (release audit 0.2.14 finding 2): those
// are the races option A (no RSP hook) would leave open. Logged with an [RSP] tag.
static unsigned rsp_checks, rsp_waits;
static const size_t pages = 0x800000 >> 12;
// Narrow mode (the default since 2026-12-08, picked option B; N64_RDP_ASYNC_GUARD=1 = 0.2.14's whole-page guard):
// per page, the 64-byte blocks the marked draws cover since the page was last clean, so a DMA that shares a page with a
// framebuffer but touches none of its bytes doesn't wait (the page guard made Banjo / OoT on weak Mali 0.2.14 26-57%
// slower than 0.2.13; narrow runs at guard-off speed and passed the Banjo freeze gate on the RG477M).
static bool narrow;
static vector<uint64_t> mask_;   // narrow: 64-byte blocks of the page the marked draws cover
static unsigned skipped_total;
// N64_AGUARD_BOX=1 (dev, 2026-12-09, read-back review idea 1; narrow mode only): a draw's mask bits cover only the
// rows its primitive spans (top yh, bottom as Renderer::update_deduced_height), as smart sync's per-primitive rows,
// not rows 0 to the scissor's bottom. The pages of rows 0 to its bottom are still opened and stamped with no mask
// bits: parallel-RDP copies back every page of rows 0..deduced height, masked by the GPU's write mask, and that mask
// is sticky (cleared only when a pass reads the page while no copy-back of it is pending). A page whose earlier
// copy-back is still pending at the next pass keeps the earlier draws' bytes in the mask, so the next pass's
// copy-back writes them again; mask_ keeps those draws' rows too (it starts afresh only once they have landed) and
// the stamp moves to the newer pass, so a DMA into them still waits for the right copy-back.
static bool box;
static uint32_t scissor_yh;
// N64_AGUARD_FORWARD=1 (dev, 2026-12-09, read-back review idea 2): an RSP DMA write (one whole run of bytes) that
// would wait goes ahead instead: copy-backs queued up to the timeline value covering the drawing before it leave its
// bytes alone (CommandProcessor::forward_register), and before the next command its bytes go to the GPU's RDRAM in
// command order with their write mask cleared (forward_upload). 1x without host-imported RDRAM only; otherwise the
// guard waits as before. A wait it can't forward (PI, SI, a DMA with skip gaps) still waits.
static bool forward;
static vector<pair<uint32_t, uint32_t>> fwd_pending; // written by forwarded DMAs, still to go to the GPU
// Counters (N64_AGUARD_STATS=1, or with BOX or FORWARD): a log line every 600 frames with drains, forwarded writes
// and bytes the copy-backs left alone per frame.
static bool stats;
static unsigned st_frames, st_drains, st_fwd, st_fwd_bytes;
static uint64_t st_masked_base;
// N64_AGUARD_READ=1 (dev, 2026-12-10; needs N64_AGUARD_BOX=1): a read guard on BOX's marks
// (reviews/aguard-diff-diagnosis-2026-12-10.md, fix 2). Async parallel-RDP has no read coherence: a read of drawn bytes
// sees whatever copy-backs have landed, where full sync lands everything at each SyncFull. The default guard's drains
// gave the reads after them that coherence by accident; BOX drops the drains, so reads saw older bytes.
// - RSP DMA reads (RDRAM -> DMEM/IMEM; parallel-RSP's cp0.cpp and the core's SP DMA) and SI reads: a read of a marked
//   block waits for that page's stamp, the SyncFull that covers it, if not reached. Never for draws since the last
//   SyncFull: full sync hasn't landed those either.
// - CPU reads (N64_AGUARD_READ=1 only; =2 is RSP/DMA reads alone): at SyncFull the host pages holding marked blocks are
//   shut (PROT_NONE). A fault on a marked block waits for its page's stamp; then the host page opens if nothing on it
//   is still to land, else the access is done through g_rdram_alias (one dynarec load or store) and the page stays
//   shut, else (C code, a copy) it waits for the whole host page. A fault off the marked blocks needs no wait. DMAs
//   open the host pages of their range around the copy (after the guard's own check) and shut them again after
//   (rdram_dma_guard_end). Needs smart sync's handler and the RDRAM alias (Smart::enabled, the default on Android:
//   parallel-RDP's copy-backs then go through the alias, never the shut pages).
static int read_mode;            // 0 off, 1 RSP/DMA reads + CPU traps, 2 RSP/DMA reads only, 3 as 1 waiting by draw number
static bool read_cpu;
// N64_AGUARD_READ=3 (dev, 2026-12-10, round 3): as 1, but a read waits only for the GPU submission holding the last
// draw into its page, not for the whole SyncFull's timeline value (on the RG353P READ=1's 0.49 waits a frame cost as
// much as the default's drains: a stamp covers the whole frame's passes). Each draw command has a number
// (CommandProcessor::draws_enqueued); per page, last_draw is the newest draw that set mask bits there and stamp_draw
// the newest one before its stamp. parallel-RDP publishes the number of the last draw each submission's copy-back
// lands (draws_landed), so a read of a marked block whose stamp isn't reached waits for draws_landed(stamp_draw) or the
// stamp, whichever comes first, and none at all when its draws have landed. Only dynarec loads and RSP/DMA reads take
// the shorter wait: a store or C code (which may store) still waits for the stamp, because a later copy-back before the
// stamp can write the page's drawn bytes again (the GPU write mask is sticky), and shut pages stay shut until their
// stamp (the loads in between go through the alias). 1x only (upscaled passes can copy back later); else as 1.
static bool seq_mode;
// N64_PD_ZOLD=1 (dev, 2026-12-11; Perfect Dark only, by ROM id NPD*, every region and revision; the
// one-frame-old depth): PD's CPU reads its Z buffer for the glare check about 0.5 times a frame, after the frame's
// SyncFull and before the GPU has drawn it (its last depth draw sits at ~90% of the frame), so READ=1/3's exact wait
// costs ~19 ms each (queue line "Perfect Dark Z read"). With this switch such a read takes the previous SyncFull's
// depth instead. At each SyncFull the depth rows this frame's draws marked are copied by the fence worker when it
// reaches that SyncFull's timeline value (CommandProcessor::signal_timeline_snapshot): in order, after every earlier
// copy-back, before the value is published, so the copy is the frame's depth as full sync lands it. A dynarec load
// that faults on a marked block of a shut page inside the copied range then reads the newest copy from before the
// page's stamp (waiting for that copy if it hasn't landed: at most the previous frame), and the page stays shut. The
// bytes are one frame old, never a mix of frames. Stores, C code and DMA reads keep the exact wait. Turns on BOX and
// READ=3 for PD itself; async 1x only (as READ=3's draw numbers), with the RDRAM alias.
static bool zold;
static uint32_t zold_lo = ~0u, zold_hi;   // depth rows marked since the last SyncFull
static uint64_t zold_vals[4];             // timeline values of the last snapshots asked for
static unsigned zold_n;
static std::atomic<unsigned> rd_zold_served{0}, rd_zold_waits{0}, rd_zold_missed{0};
static std::atomic<uint64_t> rd_ns_zold{0};
static bool rom_is_pd()
{
	const uint8_t *h = reinterpret_cast<const uint8_t *>(&ROM_HEADER);
	return h[0x3C] == 'P' && h[0x3D] == 'D'; // header bytes kept in ROM order (see the pipeline file name above)
}
// Perfect Dark default (2026-12-11): BOX + READ=3 (the exact read guard), except on CPUs with only little cores. Uncapped
// 1x default -> read guard: RG 476H (G57) 121 -> 177.5 fps, Flip (G52) 49-57 -> 76-78, Pocket Block (G52) 45.5 -> 59.6
// (capped 37.6 -> 51.4); pictures the same. On an RK3566 (four A55s, the RG353P) the GPU is the wall, the exact waits
// gain nothing (uncapped 33 -> 30.5, capped 27.4 -> 27.1), so it keeps the default. N64_PD_ZOLD stays a dev switch: on the
// RG353P it was +19% capped but moves the lens flares in moving scenes (glare tested against last frame's depth).
// N64_AGUARD_BOX / N64_AGUARD_READ set in the environment win (=0 turns each off).
// Not with arMLEt's native RSP graphics (2026-12-11): native RSP takes away most of the DMA waits the guard exists for, and
// then the guard's CPU read traps cost more than they save. Flip (G52) uncapped 1x: native on, guard 90 vs off 103 fps
// (-12%); native off, guard 69.8/77.8 vs off 58.2/67.8 (+16%); RG 476H (G57) native on +2%. The same test as
// joey64_armlet.c: N64_RSP_NATIVE=1 runs only with N64_RSP_BJIT=1.
static bool rsp_native_on()
{
	const char *n = getenv("N64_RSP_NATIVE");
	const char *j = getenv("N64_RSP_BJIT");
	return n && n[0] == '1' && j && j[0] == '1';
}
static bool little_cores_only()
{
	FILE *f = fopen("/proc/cpuinfo", "r");
	if (!f)
		return false;
	char line[256];
	unsigned n = 0, impl = 0;
	bool all = true;
	while (fgets(line, sizeof(line), f))
	{
		const char *c = strchr(line, ':');
		unsigned v;
		if (!c || sscanf(c + 1, " %x", &v) != 1)
			continue;
		// Each CPU's "CPU implementer" line comes before its "CPU part"; part numbers mean these cores only from Arm (0x41)
		if (strncmp(line, "CPU implementer", 15) == 0)
		{
			impl = v;
			continue;
		}
		if (strncmp(line, "CPU part", 8) != 0)
			continue;
		n++;
		all = all && impl == 0x41 &&
		      (v == 0xd01 || v == 0xd03 || v == 0xd04 || v == 0xd05 || v == 0xd46 || v == 0xd80); // A32, A53, A35, A55, A510, A520
		impl = 0;
	}
	fclose(f);
	return n && all;
}
static inline void zold_note(uint32_t start, uint32_t end)
{
	if (!zold || end <= start)
		return;
	zold_lo = std::min(zold_lo, start);
	zold_hi = std::max(zold_hi, end);
}
static vector<uint64_t> last_draw, stamp_draw;
static uint64_t cur_draw;
// Draw numbers at the last 16 stamps, for the stats: where in its SyncFull's draws a read's last writer sits.
struct StampDraws { uint64_t v, draws; };
static StampDraws stamp_ring[16];
static unsigned stamp_ring_n;
static vector<uint8_t> shut;     // per host page: shut by the read guard
static bool any_shut;
static std::atomic<uint32_t> page_opens{0}; // guard pages opened (cpu_fault's retry rule)
static uint32_t host_shift;
static vector<uint32_t> dma_opened; // host pages a DMA opened, shut again by dma_end
static std::atomic_flag shut_lock = ATOMIC_FLAG_INIT;
struct ShutHold
{
	ShutHold() { while (shut_lock.test_and_set(std::memory_order_acquire)) {} }
	~ShutHold() { shut_lock.clear(std::memory_order_release); }
};
// Read counters (stats line, by reader): checked = DMA reads the guard looked at; waits = those that hit a marked
// block still to land and waited for its stamp. CPU: faults on shut pages, waits for a hit, accesses done through the
// alias, whole-page waits (copies), host-page shuts and DMA opens.
static unsigned rd_rsp_checks, rd_rsp_waits, rd_dma_checks, rd_dma_waits;
static std::atomic<unsigned> rd_cpu_faults{0}, rd_cpu_waits{0}, rd_cpu_emulated{0}, rd_cpu_page_waits{0};
static unsigned rd_shuts, rd_dma_opens;
// Wait time (2026-12-10, round 3): ns spent in read waits by reader (RSP DMA, other DMA, CPU hit, CPU whole-page), the
// longest one, and for READ=3 the reads whose stamp wasn't reached but whose draws had landed (no wait) and the
// sum of the last writer's place in its SyncFull's draws (per mille, over the waits that had one).
static std::atomic<uint64_t> rd_ns_rsp{0}, rd_ns_dma{0}, rd_ns_cpu{0}, rd_ns_page{0}, rd_ns_max{0};
static std::atomic<unsigned> rd_seq_skips{0}, rd_pos_n{0};
static std::atomic<uint64_t> rd_pos_sum{0};
static inline uint64_t rd_now_ns()
{
	return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
// The first 8 read waits (reader 'R' RSP, 'D' other DMA, 'C' CPU; RDRAM address; CPU PC), logged with the stats line.
struct ReadNote { char who; uint32_t addr; uintptr_t pc; uint32_t insn; };
static ReadNote rd_notes[8];
static std::atomic<unsigned> rd_note_count{0};
static unsigned rd_notes_logged;
static void read_note(char who, uint32_t addr, uintptr_t pc)
{
	unsigned i = rd_note_count.fetch_add(1, std::memory_order_relaxed);
	if (i < 8)
	{
		uint32_t insn = 0;
		if (pc)
			memcpy(&insn, reinterpret_cast<const void *>(pc), 4);
		rd_notes[i] = { who, addr, pc, insn };
	}
}

// Small pictures drawn off-screen for the CPU (2026-12-25; on by default, N64_AGUARD_AUX=0 turns it off): Jet Force
// Gemini draws each character's outline into a small 8-bit colour image and softens it on the CPU. Async parallel-RDP
// on a Mali-G52 hadn't copied the outline back yet, so the CPU softened old bytes and the outline landed on top:
// hard-edged shadows. The read guard above, for the bytes drawn into such an image only: an 8-bit colour image at most
// AUX_WIDTH wide. Its marks (aux_) are apart from mask_, so DMA writes are guarded as before, and only the pages that
// hold them are shut, so a game that draws none pays for one test a draw.
// - At 1x an access waits for the picture's own draws (draws_landed, as READ=3), not for the whole frame up to the
//   SyncFull: aux_last is the newest draw whose copy-back covers the page, aux_stamp the newest one before its stamp.
//   Once it has landed nothing up to the stamp writes the page again, so stores are safe too and the page opens. A page
//   that any other image's copy-back covers as well (AUX_SHARED) waits for its stamp.
// - An access beside the drawn blocks (the page's other data: JFG's vertices, read by the native RSP code) is done
//   through the alias, C code's too, up to AUX_BESIDE times before the page is waited for.
// N64_AGUARD_AUX=2 (dev, a survey) takes every colour image at most AUX_WIDTH wide.
static int aux_mode;             // 0 off, 1 8-bit images, 2 every narrow image
static bool aux_seen;            // one has been drawn into since init
static bool aux_target;          // the colour image in use is one
static vector<uint64_t> aux_;    // per page: 64-byte blocks drawn through such an image
static const uint32_t AUX_WIDTH = 256;
static vector<uint64_t> aux_last, aux_stamp;
static const uint64_t AUX_SHARED = ~0ull;
static vector<uint8_t> aux_beside; // per host page: accesses done beside the drawn blocks since it was shut
static const uint8_t AUX_BESIDE = 64;
// A page whose drawn blocks the CPU never touches while its other data is in use (Conker's shadow picture: 213 accesses
// a frame beside it) isn't worth shutting: after AUX_IDLE accesses beside the drawn blocks with none to them it opens and
// stays open for its next AUX_REST stamps, then gets another look. Not in the survey (mode 2).
static vector<uint16_t> aux_idle, aux_rest; // per host page
static const uint16_t AUX_IDLE = 128, AUX_REST = 600;
static std::atomic<unsigned> aux_given_up{0};
// Without a wait (the default; N64_AGUARD_AUX=1 = always wait). A game that reads a picture back before it has landed is handed the last one that did
// (CommandProcessor::keep_serve), as whole pictures, and the late one is only kept for the next time. The CPU then works
// on the picture of a frame or two before, and its result can't be drawn over by the late copy-back. 1x without
// host-imported RDRAM only (as forwarding), and only for the recompiled code's accesses on the emulation thread;
// anything else waits as in mode 1.
static bool aux_keep;
static vector<uint32_t> aux_pages; // pages the last stamps cover that hold a small picture
static std::atomic<unsigned> aux_served{0}, aux_served_age{0}, aux_not_ready{0};
static inline bool aux_by_draw(uint32_t p) { return active_upscaling == 1 && aux_stamp[p] && aux_stamp[p] != AUX_SHARED; }
// Stats (N64_AGUARD_STATS=1): the first images drawn into, and the CPU's loads and other accesses that found their page
// shut and hit a drawn block, still to land or not.
struct AuxImage { uint32_t addr, width, size; unsigned loads, others; };
static AuxImage aux_images[16];
static unsigned aux_image_count;
static std::atomic<unsigned> aux_loads{0}, aux_others{0};
static unsigned aux_draws;
// The blocks the read guard looks at.
static inline uint64_t read_mask(uint32_t p) { return aux_mode ? aux_[p] : mask_[p]; }

// Bits for the 64-byte blocks bytes [a, b) of a page touch (0 <= a < b <= 0x1000).
static inline uint64_t block_mask(uint32_t a, uint32_t b)
{
	uint32_t f = a >> 6, l = (b - 1) >> 6;
	uint64_t hi = l >= 63 ? ~0ull : ((2ull << l) - 1);
	return hi & ~((1ull << f) - 1);
}

static inline void set_prot(uint32_t hp, int prot)
{
	mprotect(Smart::rdram + (size_t(hp) << host_shift), size_t(1) << host_shift, prot);
}

// Page p's stamp when its marked blocks are still to land, else 0.
static inline uint64_t page_need(uint32_t p)
{
	uint64_t s = stamp[p];
	if (s && aux_mode && aux_by_draw(p) && frontend && frontend->draws_landed(aux_stamp[p]))
		return 0;
	return s && read_mask(p) && frontend && !frontend->timeline_reached(s) ? s : 0;
}

// What a read of page p's marked blocks waits for: the stamp, and with READ=3 the draw number (0: none). Nothing when
// the stamp is reached, or (READ=3, [by_draw]) when the page's draws up to the stamp have landed.
struct Need
{
	uint64_t stamp = 0, draw = 0;
	bool by_stamp = false; // a page in it waits for its stamp only (no draw number): so does the whole read
	explicit operator bool() const { return stamp != 0; }
	void add(const Need &o)
	{
		if (o.stamp > stamp) stamp = o.stamp;
		if (o.draw > draw) draw = o.draw;
		if (o.stamp && !o.draw) by_stamp = true;
	}
};
static inline Need page_read_need(uint32_t p, bool by_draw)
{
	Need n;
	n.stamp = page_need(p);
	if (n.stamp && aux_mode)
	{
		n.draw = aux_by_draw(p) ? aux_stamp[p] : 0;
		return n;
	}
	if (!n.stamp || !seq_mode || !by_draw)
		return n;
	const uint64_t d = stamp_draw[p];
	if (d && frontend->draws_landed(d))
	{
		rd_seq_skips.fetch_add(1, std::memory_order_relaxed);
		return {};
	}
	n.draw = d;
	return n;
}

// Stats: where draw [d] sits among the draws of the SyncFull stamped [v] (per mille; 1000 = its last draw).
static void note_position(uint64_t v, uint64_t d)
{
	const unsigned n = std::min(stamp_ring_n, 16u);
	for (unsigned i = 0; i < n; i++)
	{
		const unsigned k = (stamp_ring_n - 1 - i) & 15;
		if (stamp_ring[k].v != v)
			continue;
		const uint64_t hi = stamp_ring[k].draws;
		const uint64_t lo = i + 1 < n ? stamp_ring[(k + 15) & 15].draws : 0;
		if (hi > lo && d > lo && d <= hi)
		{
			rd_pos_sum.fetch_add((d - lo) * 1000 / (hi - lo), std::memory_order_relaxed);
			rd_pos_n.fetch_add(1, std::memory_order_relaxed);
		}
		return;
	}
}

// Waits for [n] (by draw number when it has one, else its stamp); returns the ns waited.
static uint64_t read_wait(const Need &n)
{
	const uint64_t t0 = rd_now_ns();
	if ((seq_mode || aux_mode) && n.draw && !n.by_stamp)
	{
		note_position(n.stamp, n.draw);
		frontend->wait_for_draws(n.draw, n.stamp);
	}
	else
		frontend->wait_for_timeline(n.stamp);
	const uint64_t dt = rd_now_ns() - t0;
	uint64_t m = rd_ns_max.load(std::memory_order_relaxed);
	while (dt > m && !rd_ns_max.compare_exchange_weak(m, dt, std::memory_order_relaxed)) {}
	return dt;
}

// cpu_fault's waits run in a SIGSEGV handler. The emulation thread takes the normal wait (its own locks are never
// held across RDRAM accesses). Any other thread (smart sync's copy, a recompiler worker, the texture-pack loader,
// native RSP code) may hold a lock that wait needs, so it only polls the timeline (one atomic load), yielding, and
// after 100 ms goes on without the GPU's bytes rather than deadlock (audit S3). Counted in rd_cpu_gaveup.
static std::atomic<unsigned> rd_cpu_gaveup{0};
static std::atomic<uint32_t> emu_tid{0}; // the thread that shuts pages (the emulation thread); cpu_fault's waits
static uint64_t fault_wait(const Need &n, uint32_t tid)
{
	const uint32_t emu = emu_tid.load(std::memory_order_relaxed);
	if (!emu || tid == emu)
		return read_wait(n);
	const uint64_t t0 = rd_now_ns();
	while (!frontend->timeline_reached(n.stamp) && !(aux_mode && n.draw && !n.by_stamp && frontend->draws_landed(n.draw)))
	{
		if (rd_now_ns() - t0 > 100000000ull)
		{
			rd_cpu_gaveup.fetch_add(1, std::memory_order_relaxed);
			break;
		}
		sched_yield();
	}
	return rd_now_ns() - t0;
}

// Host page hp: the newest stamp of its marked blocks still to land (0: nothing left to wait for).
static uint64_t host_need(uint32_t hp)
{
	uint32_t p0 = uint32_t((size_t(hp) << host_shift) >> 12), p1 = uint32_t((size_t(hp + 1) << host_shift) >> 12);
	uint64_t need = 0;
	for (uint32_t p = p0; p < p1 && p < pages; p++)
		need = std::max(need, page_need(p));
	return need;
}
// As a wait: for the small pictures' draws where it can be (aux_mode).
static Need host_wait(uint32_t hp, uint64_t rest)
{
	Need n;
	if (aux_mode)
		for (uint32_t p = uint32_t((size_t(hp) << host_shift) >> 12); p < uint32_t((size_t(hp + 1) << host_shift) >> 12) && p < pages; p++)
			n.add(page_read_need(p, true));
	if (!n)
		n.stamp = rest;
	return n;
}

// Shuts the host pages of [list]'s pages that hold marked blocks (emulation thread, as they get a stamp).
static void shut_pages(const vector<uint32_t> &list)
{
	if (!read_cpu || (aux_mode && !aux_seen))
		return;
	emu_tid.store(uint32_t(gettid()), std::memory_order_relaxed);
	ShutHold hold;
	for (uint32_t p : list)
	{
		if (!read_mask(p))
			continue;
		uint32_t hp = (p << 12) >> host_shift;
		if (shut[hp])
			continue;
		if (aux_mode && aux_rest[hp])
		{
			aux_rest[hp]--;
			continue;
		}
		set_prot(hp, PROT_NONE);
		shut[hp] = 1;
		if (aux_mode)
			aux_beside[hp] = 0;
		any_shut = true;
		rd_shuts++;
	}
}

static void release_all()
{
	ShutHold hold;
	if (any_shut && Smart::rdram)
		for (size_t hp = 0; hp < shut.size(); hp++)
			if (shut[hp])
			{
				set_prot(uint32_t(hp), PROT_READ | PROT_WRITE);
				shut[hp] = 0;
				page_opens.fetch_add(1, std::memory_order_release);
			}
	any_shut = false;
	dma_opened.clear();
}

// A DMA's copy is about to run over [addr, end) (after the guard's own check): open the shut host pages there.
static void dma_open(uint32_t addr, uint32_t end)
{
	if (!any_shut || end <= addr)
		return;
	ShutHold hold;
	for (uint32_t hp = addr >> host_shift; hp <= ((end - 1) >> host_shift) && hp < shut.size(); hp++)
		if (shut[hp])
		{
			set_prot(hp, PROT_READ | PROT_WRITE);
			shut[hp] = 0;
			page_opens.fetch_add(1, std::memory_order_release);
			dma_opened.push_back(hp);
			rd_dma_opens++;
		}
}

// The DMA is done: shut again the pages it opened that still hold marked blocks to land.
static void dma_end()
{
	if (dma_opened.empty())
		return;
	ShutHold hold;
	for (uint32_t hp : dma_opened)
		if (!shut[hp] && host_need(hp))
		{
			set_prot(hp, PROT_NONE);
			shut[hp] = 1;
			any_shut = true;
		}
	dma_opened.clear();
}

// An RSP DMA read (rdram_dma_guard_src set) or another DMA's read of RDRAM: a marked block whose stamp hasn't been
// reached waits for that stamp only.
static void read_guard(uint32_t addr, uint32_t len)
{
	if (!read_mode || !frontend || !len || (aux_mode && !aux_seen))
		return;
	addr &= 0x7fffff;
	uint32_t end = addr + len > 0x800000 ? 0x800000 : addr + len;
	const bool rsp = rdram_dma_guard_src != 0;
	(rsp ? rd_rsp_checks : rd_dma_checks)++;
	Need need;
	uint32_t hit_addr = addr;
	for (uint32_t p = addr >> 12; p <= ((end - 1) >> 12); p++)
	{
		if (!read_mask(p))
			continue;
		uint32_t base = p << 12;
		uint32_t a = addr > base ? addr - base : 0;
		uint32_t b = end < base + 0x1000 ? end - base : 0x1000;
		if (!(read_mask(p) & block_mask(a, b)))
			continue;
		Need n = page_read_need(p, true); // a DMA read only reads
		if (n.stamp > need.stamp)
			hit_addr = base + a;
		need.add(n);
	}
	if (need)
	{
		(rsp ? rd_ns_rsp : rd_ns_dma).fetch_add(read_wait(need), std::memory_order_relaxed);
		(rsp ? rd_rsp_waits : rd_dma_waits)++;
		read_note(rsp ? 'R' : 'D', hit_addr, 0);
	}
	dma_open(addr, end);
}

// SIGSEGV on the main RDRAM mapping (smart sync's handler hands it here). Any thread: the emulation thread's dynarec
// or C code, or another thread reading RDRAM (a hash, a save). True: handled, the access runs again (or was done).
// The page a thread last ran an access again for, a slot per thread id (tid & 63; packed as in cpu_fault,
// 0 = none), so two threads that fault on the same page at once each get their own retry. No thread_local: at
// android-21 that is emutls, which can malloc on a thread's first access, and this runs in a signal handler.
// page_opens counts every guard page opened: a retry is refused only when nothing opened since the thread's last
// retry on that page (a real fault), so a marker left by a retry that worked never refuses a later race (rc3 audit).
static std::atomic<uint64_t> fault_retry[64];
// aux_keep: every small picture still to land gets its last landed copy, and its pages open. False: not possible (no
// copy yet, or it lacks blocks the one still to land draws into), nothing changed. Emulation thread, inside recompiled code.
static bool serve_kept()
{
	uint8_t *const base = static_cast<uint8_t *>(g_rdram_alias);
	static vector<RDP::CommandProcessor::KeepSpan> spans;
	spans.clear();
	for (uint32_t p : aux_pages)
	{
		if (!page_need(p))
			continue;
		const uint64_t bits = aux_[p], v = stamp[p];
		for (uint32_t b = 0; b < 64;)
		{
			if (!(bits >> b & 1)) { b++; continue; }
			uint32_t e = b;
			while (e < 64 && (bits >> e & 1)) e++;
			spans.push_back({ (p << 12) + b * 64, (e - b) * 64, v, 0 });
			b = e;
		}
	}
	if (spans.empty())
		return false;
	ShutHold hold;
	if (!frontend->keep_serve(base, spans.data(), spans.size()))
	{
		aux_not_ready.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	uint64_t age = 0;
	for (const auto &s : spans)
		if (s.kept)
		{
			fwd_pending.push_back({ s.addr, s.len });
			age = std::max(age, s.value - s.kept);
		}
	for (uint32_t p : aux_pages)
		if (page_need(p))
			aux_[p] = 0;
	for (uint32_t p : aux_pages)
	{
		const uint32_t hp = (p << 12) >> host_shift;
		if (hp < shut.size() && shut[hp] && !host_need(hp))
		{
			set_prot(hp, PROT_READ | PROT_WRITE);
			shut[hp] = 0;
			page_opens.fetch_add(1, std::memory_order_release);
		}
	}
	aux_served.fetch_add(1, std::memory_order_relaxed);
	aux_served_age.fetch_add(unsigned(age), std::memory_order_relaxed);
	return true;
}
static bool cpu_fault(uint8_t *addr, void *uc)
{
	if (!read_cpu || !Smart::rdram || addr < Smart::rdram || addr >= Smart::rdram + 0x800000)
		return false;
	const uint32_t offset = uint32_t(addr - Smart::rdram);
	const uint32_t hp = offset >> host_shift;
	if (hp >= shut.size())
		return false;
	const uint64_t tid = uint32_t(gettid());
	std::atomic<uint64_t> &retry = fault_retry[tid & 63];
	if (!shut[hp])
	{
		// Opened by another thread between the fault and here: run the access again, once per page opened since this
		// thread's last retry on the page, and at most 32 times in a row on one page (a real fault on an open page while
		// other threads keep opening pages would otherwise retry for as long as they do; rc4 audit).
		// Marker: tid (16 bits) << 48 | retries in a row (8) << 40 | opens (16) << 24 | page (24).
		const uint64_t opens = page_opens.load(std::memory_order_acquire) & 0xffff;
		const uint64_t was = retry.load(std::memory_order_relaxed);
		const bool same = was >> 48 == (tid & 0xffff) && (was & 0xffffff) == hp;
		const uint64_t row = same ? (was >> 40 & 0xff) : 0;
		if (same && ((was >> 24 & 0xffff) == opens || row >= 32))
			return false;
		retry.store((tid & 0xffff) << 48 | (row + 1) << 40 | opens << 24 | hp, std::memory_order_relaxed);
		return true;
	}
	uint64_t was = retry.load(std::memory_order_relaxed);
	if (was >> 48 == (tid & 0xffff))
		retry.compare_exchange_strong(was, 0, std::memory_order_relaxed);
	uintptr_t pc = 0;
#if defined(__aarch64__)
	pc = static_cast<ucontext_t *>(uc)->uc_mcontext.pc;
#endif
	rd_cpu_faults.fetch_add(1, std::memory_order_relaxed);
	const uint32_t p = offset >> 12;
	const uint32_t a = offset & 0xfff, b = std::min<uint32_t>(a + 8, 0x1000);
	// READ=3: a dynarec load waits by draw number; a store or C code (which may store) waits for the stamp.
	Need need;
	const bool dyn_load = Smart::dynarec_load(uc);
	if (read_mask(p) & block_mask(a, b))
	{
		need = page_read_need(p, seq_mode && dyn_load);
		if (aux_mode)
		{
			aux_idle[hp] = 0;
			(dyn_load ? aux_loads : aux_others).fetch_add(1, std::memory_order_relaxed);
			// The nearest image at or below the address (a dev count: another thread may add one meanwhile).
			AuxImage *best = nullptr;
			for (unsigned i = 0; i < std::min(aux_image_count, 16u); i++)
				if (aux_images[i].addr <= offset && (!best || aux_images[i].addr > best->addr))
					best = &aux_images[i];
			if (best)
				(dyn_load ? best->loads : best->others)++;
		}
	}
	if (need && aux_keep && uint32_t(tid) == emu_tid.load(std::memory_order_relaxed) && Smart::from_dynarec(uc) && serve_kept())
		return true; // the access runs again, on the kept picture
	// N64_PD_ZOLD: a dynarec load of depth still to land reads the newest snapshot from before the page's stamp.
	if (need && zold && dyn_load)
	{
		uint64_t want = 0;
		for (uint64_t v : zold_vals)
			if (v && v < need.stamp && v > want)
				want = v;
		if (want)
		{
			if (!frontend->timeline_reached(want))
			{
				Need prev;
				prev.stamp = want;
				rd_ns_zold.fetch_add(fault_wait(prev, uint32_t(tid)), std::memory_order_relaxed);
				rd_zold_waits.fetch_add(1, std::memory_order_relaxed);
			}
			uint8_t blk[8];
			if (frontend->snapshot_read(offset, want, blk) && Smart::emulate_access(uc, offset, blk))
			{
				rd_zold_served.fetch_add(1, std::memory_order_relaxed);
				return true; // the page stays shut
			}
		}
		rd_zold_missed.fetch_add(1, std::memory_order_relaxed);
	}
	if (need)
	{
		rd_ns_cpu.fetch_add(fault_wait(need, uint32_t(tid)), std::memory_order_relaxed);
		rd_cpu_waits.fetch_add(1, std::memory_order_relaxed);
		read_note('C', offset, pc);
	}
	uint64_t rest;
	{
		ShutHold hold;
		if (!shut[hp])
			return true;
		rest = host_need(hp);
		if (!rest)
		{
			set_prot(hp, PROT_READ | PROT_WRITE);
			shut[hp] = 0;
			page_opens.fetch_add(1, std::memory_order_release);
			return true;
		}
	}
	// Other marked blocks on this host page are still to land: one dynarec access through the alias, page kept shut.
	const bool off_drawn = aux_mode && !(read_mask(p) & block_mask(a, b));
	if (off_drawn && aux_mode == 1 && ++aux_idle[hp] >= AUX_IDLE)
	{
		ShutHold hold;
		aux_idle[hp] = 0;
		if (shut[hp])
		{
			aux_rest[hp] = AUX_REST;
			aux_given_up.fetch_add(1, std::memory_order_relaxed);
			set_prot(hp, PROT_READ | PROT_WRITE);
			shut[hp] = 0;
			page_opens.fetch_add(1, std::memory_order_release);
		}
		return true;
	}
	const bool beside = off_drawn && aux_beside[hp] < AUX_BESIDE;
	if ((Smart::from_dynarec(uc) || beside) && Smart::emulate_access(uc, offset))
	{
		if (beside)
			aux_beside[hp]++;
		rd_cpu_emulated.fetch_add(1, std::memory_order_relaxed);
		return true;
	}
	// C code or a copy may run on over the page: wait for all of it, then open it.
	{
		const Need all = host_wait(hp, rest);
		rd_ns_page.fetch_add(fault_wait(all, uint32_t(tid)), std::memory_order_relaxed);
	}
	rd_cpu_page_waits.fetch_add(1, std::memory_order_relaxed);
	read_note(Smart::from_dynarec(uc) ? 'Q' : 'P', offset, pc);
	ShutHold hold;
	if (shut[hp])
	{
		set_prot(hp, PROT_READ | PROT_WRITE);
		shut[hp] = 0;
		page_opens.fetch_add(1, std::memory_order_release);
	}
	return true;
}

static void init()
{
	const char *e = getenv("N64_RDP_ASYNC_GUARD");
	enabled = !(e && e[0] == '0');
	narrow = enabled && !(e && e[0] == '1'); // default since 2026-12-08 (option B); N64_RDP_ASYNC_GUARD=1 = the 0.2.14 page guard
	stamp.assign(enabled ? pages : 0, 0);
	open_.assign(enabled ? pages : 0, 0);
    prefix_walk = prefix_skip = 0;

	mask_.assign(narrow ? pages : 0, 0);
	open_list.clear();
    prefix_limit[0] = prefix_limit[1] = 0;
	waits = waits_total = checks = skipped_total = 0;
	if (enabled && log_cb)
		log_cb(RETRO_LOG_INFO, narrow ? "paraLLEl-RDP: async DMA guard on (narrow).\n" : "paraLLEl-RDP: async DMA guard on (whole pages, N64_RDP_ASYNC_GUARD=1).\n");
	const char *bx = getenv("N64_AGUARD_BOX");
	const char *pz = getenv("N64_PD_ZOLD");
	const bool pd_guard = rom_is_pd() && !little_cores_only() && !rsp_native_on(); // PD default: the exact read guard, without native RSP
	const bool pdz = narrow && pz && pz[0] == '1' && rom_is_pd();
	box = narrow && ((bx ? bx[0] == '1' : pd_guard) || pdz);
	const char *fw = getenv("N64_AGUARD_FORWARD");
	// FORWARD only behind BOX (2026-12-10): BOX lets through every DMA that touches no drawn byte, so only true
	// overlaps forward (PD: 0 a frame, against 262 without BOX).
	forward = box && fw && fw[0] == '1' && frontend && frontend->forwarding_possible() && active_upscaling == 1;
	{
		const char *rd = getenv("N64_AGUARD_READ");
		if (!rd && pd_guard)
			rd = "3";
		read_mode = box && rd && (rd[0] == '1' || rd[0] == '2' || rd[0] == '3') ? rd[0] - '0' : 0;
		if (pdz && read_mode != 1 && read_mode != 3)
			read_mode = 3; // N64_PD_ZOLD needs the CPU traps
		// Without the full read guard, the one for small off-screen pictures (aux_mode's comment).
		const char *ax = getenv("N64_AGUARD_AUX");
		aux_mode = !narrow || read_mode || rd || (ax && ax[0] == '0') ? 0 : ax && ax[0] == '2' ? 2 : 1;
		aux_seen = aux_target = false;
		aux_pages.clear();
		aux_image_count = aux_draws = 0;
		aux_loads = 0; aux_others = 0;
		if (aux_mode)
			read_mode = 1;
		aux_.assign(aux_mode ? pages : 0, 0);
		aux_last.assign(aux_mode ? pages : 0, 0);
		aux_stamp.assign(aux_mode ? pages : 0, 0);
		// CPU traps: smart sync's handler is installed and parallel-RDP writes RDRAM through the alias (or the GPU
		// writes the imported pages itself), so shut pages of the main mapping only stop the emulation's own accesses.
		read_cpu = (read_mode == 1 || read_mode == 3) && Smart::enabled && Smart::handler_installed && Smart::rdram && Smart::page_shift >= 12;
		host_shift = Smart::enabled ? uint32_t(Smart::page_shift) : 12;
		aux_beside.assign(aux_mode ? (0x800000u >> host_shift) : 0, 0);
		aux_idle.assign(aux_mode ? (0x800000u >> host_shift) : 0, 0);
		aux_rest.assign(aux_mode ? (0x800000u >> host_shift) : 0, 0);
		aux_given_up = 0;
		release_all();
		shut.assign(read_cpu ? (0x800000u >> host_shift) : 0, 0);
		seq_mode = read_mode == 3 && active_upscaling == 1;
		last_draw.assign(read_mode == 3 ? pages : 0, 0);
		stamp_draw.assign(read_mode == 3 ? pages : 0, 0);
		stamp_ring_n = 0;
		rd_rsp_checks = rd_rsp_waits = rd_dma_checks = rd_dma_waits = rd_shuts = rd_dma_opens = 0;
		rd_cpu_faults = 0; rd_cpu_waits = 0; rd_cpu_emulated = 0; rd_cpu_page_waits = 0; rd_cpu_gaveup = 0;
		rd_ns_rsp = 0; rd_ns_dma = 0; rd_ns_cpu = 0; rd_ns_page = 0; rd_ns_max = 0;
		rd_seq_skips = 0; rd_pos_n = 0; rd_pos_sum = 0;
		rd_note_count = 0; rd_notes_logged = 0;
		zold = pdz && read_cpu && seq_mode && g_rdram_alias && frontend;
		zold_lo = ~0u; zold_hi = 0; zold_n = 0;
		for (uint64_t &v : zold_vals) v = 0;
		rd_zold_served = 0; rd_zold_waits = 0; rd_zold_missed = 0; rd_ns_zold = 0;
		if (frontend)
			frontend->snapshot_reset();
		if (pz && pz[0] == '1' && log_cb)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: PD old depth %s.\n",
			       zold ? "on (CPU loads of depth still to land read the previous SyncFull's depth)"
			       : !rom_is_pd() ? "off (not Perfect Dark)" : !narrow ? "off (needs the narrow async guard)"
			       : "off (needs CPU traps, 1x and the RDRAM alias)");
		if (aux_mode && !read_cpu)
			aux_mode = read_mode = 0; // the reads that matter are the CPU's
		aux_keep = aux_mode && !(ax && (ax[0] == '1' || ax[0] == '2')) && g_rdram_alias && frontend && frontend->forwarding_possible() && active_upscaling == 1;
		aux_served = 0; aux_served_age = 0; aux_not_ready = 0;
		if (aux_mode && log_cb)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: reads of small %s pictures %s.\n", aux_mode == 2 ? "off-screen" : "8-bit",
			       aux_keep ? "get the last one that landed" : "wait for their drawing");
		if (rd && log_cb)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: read guard %s%s%s.\n",
			       !read_mode ? "off (needs N64_AGUARD_BOX=1)" : read_cpu ? "on (RSP/DMA reads, CPU traps)" : "on (RSP/DMA reads)",
			       read_mode == 3 ? (seq_mode ? ", waits by draw number" : ", waits by timeline value (draw numbers are 1x only)") : "",
			       (read_mode == 1 || read_mode == 3) && !read_cpu ? "; CPU traps need smart sync's handler and the RDRAM alias" : "");
	}
	if (frontend)
	{
		if (forward || aux_keep)
			frontend->enable_forwarding();
		else
			frontend->disable_forwarding();
		frontend->keep_reset(aux_keep);
	}
	fwd_pending.clear();
	const char *st = getenv("N64_AGUARD_STATS");
	stats = enabled && ((st && st[0] == '1') || box || (fw && fw[0] == '1'));
	st_frames = st_drains = st_fwd = st_fwd_bytes = 0;
	st_masked_base = frontend ? frontend->forward_masked_bytes() : 0;
	if (enabled && log_cb && (bx || fw))
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: box marks %s, forwarded RSP writes %s%s.\n", box ? "on" : "off",
		       forward ? "on" : "off", fw && fw[0] == '1' && !forward ? " (needs N64_AGUARD_BOX=1, 1x and no host-imported RDRAM)" : "");
}

// The frontend was made again (upscaling changed) after a full drain: every copy-back has landed, and the old
// timeline's stamps mean nothing to the new one (a DMA into a page stamped by the old one would wait for a value the
// new timeline only reaches later). Forwarding goes with the scale (1x only).
static void reset_after_drain()
{
	if (!enabled)
		return;
	std::fill(stamp.begin(), stamp.end(), 0);
	std::fill(open_.begin(), open_.end(), 0);
	std::fill(mask_.begin(), mask_.end(), 0);
	std::fill(aux_.begin(), aux_.end(), 0);
	std::fill(aux_last.begin(), aux_last.end(), 0);
	std::fill(aux_stamp.begin(), aux_stamp.end(), 0);
	aux_pages.clear();
	open_list.clear();
    prefix_limit[0] = prefix_limit[1] = 0;
	fwd_pending.clear();
	release_all(); // everything has landed
	// The new frontend numbers its draws from 0 again.
	std::fill(last_draw.begin(), last_draw.end(), 0);
	std::fill(stamp_draw.begin(), stamp_draw.end(), 0);
	stamp_ring_n = 0;
	seq_mode = read_mode == 3 && active_upscaling == 1;
	// N64_PD_ZOLD: snapshots belong to the old timeline; 1x only.
	if (zold && !seq_mode)
		zold = false;
	zold_lo = ~0u; zold_hi = 0; zold_n = 0;
	for (uint64_t &v : zold_vals) v = 0;
	if (frontend)
		frontend->snapshot_reset();
	if (frontend)
	{
		const char *fw = getenv("N64_AGUARD_FORWARD");
		forward = box && fw && fw[0] == '1' && frontend->forwarding_possible() && active_upscaling == 1;
		const char *ax = getenv("N64_AGUARD_AUX");
		aux_keep = aux_mode && !(ax && (ax[0] == '1' || ax[0] == '2')) && g_rdram_alias && frontend->forwarding_possible() && active_upscaling == 1;
		if (forward || aux_keep)
			frontend->enable_forwarding();
		else
			frontend->disable_forwarding();
		frontend->keep_reset(aux_keep);
		st_masked_base = frontend->forward_masked_bytes();
	}
}

// Opens the pages of [start, end) (the copy-back's range) and sets mask bits for the bytes of [mstart, mend) in them
// (the bytes the draw may write; mstart == start, mend == end without BOX).
static void mark(uint32_t start, uint32_t end, uint32_t mstart, uint32_t mend)
{
	if (start >= 0x800000 || end <= start)
		return;
	if (end > 0x800000)
		end = 0x800000;
	if (rg353p_native_active && narrow && last_draw.empty() && mstart == start && mend >= end)
    {
        const unsigned slot = start == depth_addr;
        ++prefix_walk;
        if (prefix_base[slot] == start && end <= prefix_limit[slot])
        {
            const bool first_hit = prefix_skip == 0;
            prefix_skip += ((end-1) >> 12) - (start >> 12) + 1u;
            if (first_hit)
                log_cb(RETRO_LOG_INFO, "RG353 openmask pass %llu hits %llu\n",
                       (unsigned long long)prefix_walk,(unsigned long long)prefix_skip);
            return;
        }
        prefix_base[slot] = start;
        prefix_limit[slot] = end;
    }
    for (uint32_t p = start >> 12; p <= ((end - 1) >> 12); p++)
	{
		if (narrow)
		{
			// First draw since the last SyncFull: if the page's earlier draws have all landed, start its range afresh.
			if (!open_[p] && (!stamp[p] || (frontend && frontend->timeline_reached(stamp[p]))))
			{
				stamp[p] = 0;
				mask_[p] = 0;
				if (aux_mode)
					aux_[p] = 0;
			}
			uint32_t base = p << 12;
			uint32_t a = std::max(mstart, base);
			uint32_t b = std::min(mend, base + 0x1000);
			if (a < b)
			{
				mask_[p] |= block_mask(a - base, b - base);
				if (!last_draw.empty())
					last_draw[p] = cur_draw;
			}
		}
		if (aux_mode)
		{
			// The first of an image's draws comes here (the ones after it may skip, prefix_limit), which is enough for
			// AUX_SHARED; draw_aux keeps the number for a small picture's own rows. Cleared when stamped.
			if (!aux_target || start == depth_addr)
				aux_last[p] = AUX_SHARED;
		}
		if (!open_[p]) { open_[p] = 1; open_list.push_back(p); }
	}
}

static void mark(uint32_t start, uint32_t end)
{
	mark(start, end, start, end);
}

// A draw into a small off-screen picture (aux_mode): marks the rows it spans, after draw() opened their pages.
static void draw_aux(int32_t yh_sub, int32_t yl_sub)
{
	const uint32_t stride = color_size ? (color_width << (color_size - 1)) : (color_width >> 1);
	const int32_t last = std::min<int32_t>(yl_sub - 1, int32_t(scissor_yl_sub) - 1) >> 2;
	const int32_t top = std::max<int32_t>(yh_sub >> 2, int32_t(scissor_yh));
	if (!stride || last < top || last < 0)
		return;
	const uint32_t start = color_addr + uint32_t(std::max<int32_t>(top, 0)) * stride;
	const uint32_t end = std::min<uint32_t>(color_addr + uint32_t(last + 1) * stride, 0x800000);
	if (start >= end)
		return;
	const uint64_t n = frontend ? frontend->draws_enqueued() : 0; // this draw's number (track runs after it was queued)
	for (uint32_t p = color_addr >> 12; p <= ((end - 1) >> 12); p++) // its copy-back: from the image's first row
		if (aux_last[p] != AUX_SHARED)
			aux_last[p] = n;
	for (uint32_t p = start >> 12; p <= ((end - 1) >> 12); p++)
	{
		const uint32_t base = p << 12;
		aux_[p] |= block_mask(std::max(start, base) - base, std::min(end, base + 0x1000) - base);
		if (aux_keep)
			frontend->keep_picture(p);
	}
	if (!aux_seen && log_cb)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: first small off-screen picture: %06x, %u wide, size %u\n", color_addr, color_width, color_size);
	aux_seen = true;
	if (stats)
	{
		aux_draws++;
		unsigned i = 0;
		while (i < aux_image_count && aux_images[i].addr != color_addr)
			i++;
		if (i == aux_image_count && i < 16)
		{
			aux_images[i] = { color_addr, color_width, color_size, 0, 0 };
			aux_image_count++;
		}
	}
}

// Like Smart sync, guard depth updates even when the opcode carries no Z coefficients.
static void draw()
{
	uint32_t stride = color_size ? (color_width << (color_size - 1)) : (color_width >> 1);
	// parallel-RDP writes back rows 0 .. ((yhi - 1) >> 2) (Renderer::update_deduced_height): with a whole-line scissor
	// (OoT: yhi 960) that is 240 rows, not 241; the extra row was the bytes right after OoT's depth buffer, which its
	// DMAs fill every frame (2026-12-08).
	uint32_t rows = scissor_yl_sub ? ((scissor_yl_sub - 1) >> 2) + 1 : 0;
	if (stride)
		mark(color_addr, color_addr + rows * stride);
	if (depth_write)
	{
		mark(depth_addr, depth_addr + rows * color_width * 2);
		zold_note(depth_addr, depth_addr + rows * color_width * 2);
	}
}

// N64_AGUARD_BOX: yh_sub / yl_sub are the primitive's top and bottom (subscanlines, s11.2 / u10.2).
static void draw_box(int32_t yh_sub, int32_t yl_sub)
{
	uint32_t stride = color_size ? (color_width << (color_size - 1)) : (color_width >> 1);
	// Renderer::update_deduced_height: the copy-back covers rows 0 .. last.
	int32_t last = std::min<int32_t>(yl_sub - 1, int32_t(scissor_yl_sub) - 1) >> 2;
	uint32_t rows = uint32_t(std::max<int32_t>(last + 1, 0));
	int32_t top = std::max<int32_t>(yh_sub >> 2, int32_t(scissor_yh));
	uint32_t y0 = top > 0 ? std::min(uint32_t(top), rows) : 0;
	if (stride)
		mark(color_addr, color_addr + rows * stride, color_addr + y0 * stride, color_addr + rows * stride);
	if (depth_write)
	{
		uint32_t dstride = color_width * 2;
		mark(depth_addr, depth_addr + rows * dstride, depth_addr + y0 * dstride, depth_addr + rows * dstride);
		zold_note(depth_addr, depth_addr + rows * dstride);
	}
}

static void track(RDP::Op op, uint32_t w1, uint32_t w2)
{
	if (!last_draw.empty() && frontend)
		cur_draw = frontend->draws_enqueued(); // track runs after the command was queued: this draw's number
	switch (op)
	{
	case RDP::Op::SetColorImage:
		color_addr = w2 & 0x00FFFFFF; color_size = (w1 >> 19) & 3; color_width = (w1 & 0x3FF) + 1;
		aux_target = aux_mode && color_width <= AUX_WIDTH && (aux_mode == 2 || color_size == 1); break;
	case RDP::Op::SetMaskImage:
		depth_addr = w2 & 0x00FFFFFF; break;
	case RDP::Op::SetScissor:
		scissor_yh = (w1 & 0xFFF) >> 2; scissor_yl = (w2 & 0xFFF) >> 2; scissor_yl_sub = w2 & 0xFFF; break;
	case RDP::Op::SetOtherModes:
		depth_write = ((w1 >> 20) & 2) == 0 && ((w2 >> 5) & 1); fill_copy = ((w1 >> 20) & 2) != 0; break;
	case RDP::Op::FillTriangle: case RDP::Op::TextureTriangle: case RDP::Op::ShadeTriangle: case RDP::Op::ShadeTextureTriangle:
	case RDP::Op::FillZBufferTriangle: case RDP::Op::TextureZBufferTriangle: case RDP::Op::ShadeZBufferTriangle:
	case RDP::Op::ShadeTextureZBufferTriangle:
		// Triangle: YL in the first word's low 14 bits, YH in the second's (both s11.2).
		if (box) draw_box(int32_t(w2 << 18) >> 18, int32_t(w1 << 18) >> 18);
		else draw();
		if (aux_target) draw_aux(int32_t(w2 << 18) >> 18, int32_t(w1 << 18) >> 18);
		break;
	case RDP::Op::TextureRectangle: case RDP::Op::TextureRectangleFlip: case RDP::Op::FillRectangle:
		// Rectangle: YL in w1 bits 0-11, YH in w2 bits 0-11 (u10.2); fill/copy mode takes the whole last row.
		if (box) draw_box(int32_t(w2 & 0xFFF), int32_t((w1 & 0xFFF) | (fill_copy ? 3u : 0u)));
		else draw();
		if (aux_target) draw_aux(int32_t(w2 & 0xFFF), int32_t((w1 & 0xFFF) | (fill_copy ? 3u : 0u)));
		break;
	default: break;
	}
}

// Stamps the open pages with timeline value v (and, READ=3, their newest draw numbers).
static void stamp_pages(uint64_t v)
{
    prefix_limit[0] = prefix_limit[1] = 0;
	if (aux_mode)
		for (uint32_t p : open_list) { aux_stamp[p] = aux_last[p]; aux_last[p] = 0; }
	if (aux_keep)
	{
		aux_pages.erase(std::remove_if(aux_pages.begin(), aux_pages.end(), [](uint32_t p) { return !page_need(p) || open_[p]; }), aux_pages.end());
		for (uint32_t p : open_list)
			if (aux_[p] && !aux_rest[(p << 12) >> host_shift])
				aux_pages.push_back(p);
	}
	for (uint32_t p : open_list) { stamp[p] = v; open_[p] = 0; }
	if (aux_mode && aux_seen && stats && frontend)
		stamp_ring[stamp_ring_n++ & 15] = { v, frontend->draws_enqueued() };
	if (!last_draw.empty())
	{
		for (uint32_t p : open_list)
			stamp_draw[p] = last_draw[p];
		stamp_ring[stamp_ring_n++ & 15] = { v, frontend->draws_enqueued() };
	}
}

static void on_sync_full()
{
	if (open_list.empty() || !frontend)
		return;
	uint64_t v;
	if (zold && zold_hi > zold_lo && zold_hi <= 0x800000 && zold_hi - zold_lo <= 0x100000)
	{
		v = frontend->signal_timeline_snapshot(static_cast<const uint8_t *>(g_rdram_alias) + zold_lo, zold_lo, zold_hi - zold_lo);
		zold_vals[zold_n++ & 3] = v;
	}
	else
		v = frontend->signal_timeline();
	zold_lo = ~0u;
	zold_hi = 0;
	stamp_pages(v);
	shut_pages(open_list); // N64_AGUARD_READ=1: CPU reads of the marked blocks fault until they land
	open_list.clear();
}

static void guard_write(uint32_t addr, uint32_t len)
{
	if (!enabled || !frontend || !len)
		return;
	addr &= 0x7fffff;
	uint32_t end = addr + len > 0x800000 ? 0x800000 : addr + len;
	uint64_t need = 0;
	bool need_all = false;
	bool skipped = false;
	for (uint32_t p = addr >> 12; p <= ((end - 1) >> 12); p++)
	{
		if (narrow && (open_[p] || stamp[p]))
		{
			uint32_t base = p << 12;
			uint32_t a = addr > base ? addr - base : 0;
			uint32_t b = end < base + 0x1000 ? end - base : 0x1000;
			if (!(mask_[p] & block_mask(a, b)))
			{
				skipped = true; // shares the page, touches no drawn byte
				continue;
			}
		}
		if (open_[p]) need_all = true;
		else if (stamp[p] && !frontend->timeline_reached(stamp[p])) need = std::max(need, stamp[p]);
		else stamp[p] = 0;
	}
	checks++;
	const bool from_rsp = rdram_dma_guard_src != 0;
	if (from_rsp) rsp_checks++;
	if (!need_all && !need)
	{
		if (skipped)
		{
			skipped_total++;
			if (log_cb && (skipped_total <= 8 || (skipped_total & (skipped_total - 1)) == 0))
				log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: async guard (narrow): DMA into %06x (+%x) shares a drawn page, no drawn byte: no wait (%u so far)\n",
				       addr, len, skipped_total);
		}
		return;
	}
	const bool forwarding = forward && rdram_dma_guard_src == 1 && addr + len <= 0x800000 && len <= 0x10000 && active_upscaling == 1;
	if (need_all)
	{
		uint64_t v = frontend->signal_timeline();
		stamp_pages(v);
		if (forwarding)
			shut_pages(open_list); // not waited for here
		open_list.clear();
		need = v;
	}
	// N64_AGUARD_FORWARD: an RSP DMA writing one whole run of bytes goes ahead; the copy-backs up to [need] leave
	// its bytes alone, and they go to the GPU before the next command (flush_forwards). Not uploaded when every
	// copy-back up to [need] had landed by then: the next pass reading the page takes the bytes from RDRAM anyway.
	if (forwarding)
	{
		if (frontend->forward_register(addr, len, need))
			fwd_pending.push_back({ addr, len });
		st_fwd++;
		st_fwd_bytes += len;
		return;
	}
	frontend->wait_for_timeline(need);
	waits++; waits_total++;
	st_drains++;
	if (from_rsp)
	{
		rsp_waits++;
		if (log_cb && (rsp_waits <= 8 || (rsp_waits & (rsp_waits - 1)) == 0))
			log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: async guard [RSP]: microcode DMA into %06x (+%x) waited for the GPU%s (%u RSP waits of %u RSP DMAs checked); colour image %06x w %u size %u, depth %06x\n",
			       addr, len, need_all ? " (drawn since the last SyncFull)" : "", rsp_waits, rsp_checks, color_addr, color_width, color_size, depth_addr);
	}
	if (log_cb && (waits_total <= 8 || (waits_total & (waits_total - 1)) == 0))
	{
		if (narrow)
			log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: async guard: DMA into %06x (+%x) waited for the GPU%s (%u waits so far); page mask %016llx, colour image %06x w %u size %u, depth %06x\n",
			       addr, len, need_all ? " (drawn since the last SyncFull)" : "", waits_total,
			       (unsigned long long)mask_[addr >> 12], color_addr, color_width, color_size, depth_addr);
		else
			log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: async guard: DMA into %06x (+%x) waited for the GPU%s (%u waits so far)\n",
			       addr, len, need_all ? " (drawn since the last SyncFull)" : "", waits_total);
	}
}

// A DMA write: the guard, then (N64_AGUARD_READ=1) its range's shut host pages open for the copy.
static void guard(uint32_t addr, uint32_t len)
{
	guard_write(addr, len);
	if (any_shut && len)
	{
		addr &= 0x7fffff;
		dma_open(addr, addr + len > 0x800000 ? 0x800000 : addr + len);
	}
}

// N64_AGUARD_FORWARD: the forwarded DMAs' bytes (written by now) go to the GPU, in command order before what comes next.
// Overlapping and touching ranges go as one upload (2026-12-10): each upload is two barriers and two buffer updates.
static void flush_forwards()
{
	if (fwd_pending.size() > 1)
	{
		std::sort(fwd_pending.begin(), fwd_pending.end());
		size_t n = 0;
		for (size_t i = 1; i < fwd_pending.size(); i++)
		{
			auto &cur = fwd_pending[n];
			const auto &next = fwd_pending[i];
			if (next.first <= cur.first + cur.second)
				cur.second = std::max(cur.first + cur.second, next.first + next.second) - cur.first;
			else
				fwd_pending[++n] = next;
		}
		fwd_pending.resize(n + 1);
	}
	for (auto &f : fwd_pending)
		frontend->forward_upload(f.first, f.second);
	fwd_pending.clear();
}

static void on_frame()
{
	if (any_shut && synchronous)
		release_all(); // switched to sync: smart sync owns the page protections now
	if (!stats || !frontend)
		return;
	if (++st_frames < 600)
		return;
	uint64_t masked = frontend->forward_masked_bytes();
	if (log_cb)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: per frame over 600 frames: %.2f drains, %.2f forwarded writes (%.1f bytes), %.1f drawn bytes masked out of copy-backs%s%s%s\n",
		       st_drains / 600.0, st_fwd / 600.0, st_fwd_bytes / 600.0, double(masked - st_masked_base) / 600.0,
		       box ? ", box marks" : "", forward ? ", forwarding" : "", read_mode ? ", read guard" : "");
	if (read_mode && log_cb)
	{
		// Read log: reads checked and waits by reader (RSP DMA, other DMA, CPU), per frame.
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: reads per frame over 600 frames: RSP %.2f checked %.2f waits; other DMA %.2f checked %.2f waits; "
		       "CPU %.2f faults %.2f waits, %.2f through the alias, %.2f whole-page waits, %u gave up (other threads); %.2f page shuts, %.2f DMA opens%s\n",
		       rd_rsp_checks / 600.0, rd_rsp_waits / 600.0, rd_dma_checks / 600.0, rd_dma_waits / 600.0,
		       rd_cpu_faults.load() / 600.0, rd_cpu_waits.load() / 600.0, rd_cpu_emulated.load() / 600.0, rd_cpu_page_waits.load() / 600.0,
		       rd_cpu_gaveup.load(), rd_shuts / 600.0, rd_dma_opens / 600.0, read_cpu ? "" : " (CPU traps off)");
		if (aux_mode)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: small pictures per frame over 600 frames: %.2f draws, CPU %.3f loads and %.3f other accesses on shut pages, %u pages given up\n",
			       aux_draws / 600.0, aux_loads.load() / 600.0, aux_others.load() / 600.0, aux_given_up.load());
			for (unsigned i = 0; i < aux_image_count; i++)
				if (aux_images[i].loads || aux_images[i].others)
				{
					log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: small picture %06x, %u wide, size %u: CPU %u loads, %u others\n",
					       aux_images[i].addr, aux_images[i].width, aux_images[i].size, aux_images[i].loads, aux_images[i].others);
					aux_images[i].loads = aux_images[i].others = 0;
				}
			if (aux_keep)
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: last landed pictures handed out %.3f times a frame, on average %.1f signals behind, %.3f times not there yet (a wait)\n",
				       aux_served.load() / 600.0, aux_served.load() ? double(aux_served_age.load()) / aux_served.load() : 0.0, aux_not_ready.load() / 600.0);
			aux_draws = 0; aux_loads = 0; aux_others = 0; aux_served = 0; aux_served_age = 0; aux_not_ready = 0;
		}
		// Wait time per read wait (round 3), by reader, and READ=3's draw-number figures.
		{
			auto avg_us = [](uint64_t ns, unsigned n) { return n ? double(ns) / n / 1000.0 : 0.0; };
			const unsigned cw = rd_cpu_waits.load(), pw = rd_cpu_page_waits.load(), pn = rd_pos_n.load();
			const uint64_t all_ns = rd_ns_rsp.load() + rd_ns_dma.load() + rd_ns_cpu.load() + rd_ns_page.load();
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: read wait time: %.2f ms a frame; per wait RSP %.0f us, other DMA %.0f us, CPU %.0f us, "
			       "whole-page %.0f us, longest %.0f us; %s %.2f reads a frame found their draws landed before the stamp (no wait), "
			       "last writer at %.0f%% of its SyncFull's draws (%u waits)\n",
			       all_ns / 600.0 / 1e6, avg_us(rd_ns_rsp.load(), rd_rsp_waits), avg_us(rd_ns_dma.load(), rd_dma_waits),
			       avg_us(rd_ns_cpu.load(), cw), avg_us(rd_ns_page.load(), pw), rd_ns_max.load() / 1000.0,
			       seq_mode || (aux_mode && active_upscaling == 1) ? "by draw number:" : read_mode == 3 ? "by timeline value (not 1x):" : "by timeline value:",
			       rd_seq_skips.load() / 600.0, pn ? rd_pos_sum.load() / 10.0 / pn : 0.0, pn);
		}
		if (zold)
		{
			const unsigned zw = rd_zold_waits.load();
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: PD old depth per frame over 600 frames: %.2f loads served from the previous frame, "
			       "%.2f waited for that frame first (%.0f us each), %.2f not served (exact wait)\n",
			       rd_zold_served.load() / 600.0, zw / 600.0, zw ? double(rd_ns_zold.load()) / zw / 1000.0 : 0.0, rd_zold_missed.load() / 600.0);
			rd_zold_served = 0; rd_zold_waits = 0; rd_zold_missed = 0; rd_ns_zold = 0;
		}
		unsigned n = std::min(rd_note_count.load(), 8u);
		for (; rd_notes_logged < n; rd_notes_logged++)
		{
			const ReadNote &r = rd_notes[rd_notes_logged];
			char pcs[48] = "";
			if (r.pc)
				snprintf(pcs, sizeof(pcs), ", host pc %llx insn %08x", (unsigned long long)r.pc, r.insn);
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: async guard: read wait %u: %s at %06x%s; colour image now %06x w %u, depth %06x\n",
			       rd_notes_logged + 1, r.who == 'R' ? "RSP DMA" : r.who == 'D' ? "other DMA" : r.who == 'P' ? "C code, whole page" : r.who == 'Q' ? "CPU, whole page" : "CPU", r.addr, pcs,
			       color_addr, color_width, depth_addr);
		}
		rd_rsp_checks = rd_rsp_waits = rd_dma_checks = rd_dma_waits = rd_shuts = rd_dma_opens = 0;
		rd_cpu_faults = 0; rd_cpu_waits = 0; rd_cpu_emulated = 0; rd_cpu_page_waits = 0; rd_cpu_gaveup = 0;
		rd_ns_rsp = 0; rd_ns_dma = 0; rd_ns_cpu = 0; rd_ns_page = 0; rd_ns_max = 0;
		rd_seq_skips = 0; rd_pos_n = 0; rd_pos_sum = 0;
	}
	st_frames = st_drains = st_fwd = st_fwd_bytes = 0;
	st_masked_base = masked;
}
}

void dma_guard(uint32_t addr, uint32_t len)
{
	if (!synchronous)
		AGuard::guard(addr, len);
}

void read_guard(uint32_t addr, uint32_t len)
{
	if (!synchronous)
		AGuard::read_guard(addr, len);
}

void dma_guard_end()
{
	AGuard::dma_end();
}

bool dma_guard_on()
{
	return AGuard::enabled && !synchronous;
}

bool smart_on()
{
	return Smart::enabled && synchronous && frontend;
}

// A copy of all of RDRAM would wait now: pages of the last SyncFull's drawing are shut and the GPU isn't through it.
bool smart_drawing()
{
	return smart_on() && Smart::any_locked && Smart::sync_signal && !frontend->timeline_reached(Smart::sync_signal);
}

// Waits for everything the RDP drew up to the last SyncFull and opens the pages again (what a fault on them does).
void smart_settle()
{
	if (!Smart::enabled || !frontend)
		return;
	if (Smart::any_locked || Smart::any_opened)
		frontend->wait_for_timeline(Smart::sync_signal);
	Smart::unlock_all(0, false);
}

// Draws in the frontend's queue at the last SyncFull, or at the last ra_settle that waited for more.
static uint64_t synced_draws;

// Run-ahead's take and put back (libretro.c ra_cow_allowed, audit 3 M2): smart sync's settle, or else a wait for all
// queued work, so RDRAM holds everything the RDP drew (async parallel-RDP copies its drawing back on a worker as the
// GPU finishes it, which could land after the put back).
// A display list can also run on past the frame's end (World Driver Championship, 2 refreshes a picture): what it has
// drawn so far is after the last SyncFull, so smart_settle alone doesn't wait for it. The state then had RDRAM without
// those draws, and the put back lost them: whole buildings and the sky were missing from the picture. That case waits for
// everything queued; without such draws nothing changes.
void ra_settle()
{
	if (Smart::enabled && synchronous)
	{
		// A frame can end in the middle of a display list. Finish those draws
		// before the state boundary so a later SyncFull cannot protect a page
		// marked before copy-on-write was armed (Blast Corps), and so RDRAM has
		// every draw since the last SyncFull (World Driver Championship).
		if (frontend && (frontend->draws_enqueued() != synced_draws ||
		                 std::any_of(Smart::dirty.begin(), Smart::dirty.end(),
		                             [](uint8_t d) { return d != 0; })))
		{
			synced_draws = frontend->draws_enqueued();
			frontend->wait_for_timeline(frontend->signal_timeline());
			Smart::reset_after_drain();
		}
		else
			smart_settle();
	}
	else if (frontend)
	{
		frontend->wait_for_timeline(frontend->signal_timeline());
		AGuard::release_all(); // landed: nothing left to guard
	}
}

// Before a savestate, a load of one and a hard reset (savestates.c, savestates_load_settle): everything queued so far
// has finished and is in RDRAM, in every sync mode. smart_settle alone waits only up to the last full sync, so a display
// list that has none yet could still be drawing. The wait is the timeline's: the fence worker's copy-back (memory
// that isn't host coherent) comes before the signal.
void state_settle()
{
	if (!frontend)
		return;
	frontend->wait_for_timeline(frontend->signal_timeline());
	AGuard::release_all(); // landed: nothing left to guard
	if (AGuard::aux_keep)
		frontend->keep_reset(true); // a loaded state's first picture isn't the one before it
	if (Smart::enabled && synchronous)
		smart_settle();
}

// Joey64 run-ahead (2026-11-09): with upscaling, some frames' draws are done at native size only (RDRAM stays exact;
// a later upscaled pass picks up what they drew, blown up from native). [av] is the frontend's GET_AUDIO_VIDEO_ENABLE.
// N64_RA_NATIVE_HIDDEN=1: frames without video (run-ahead's real frame). Thor: visibly blockier, since most games show
// at a frame's end what they drew in the frame before, so the real frame's drawing is what's on screen.
// N64_RA_NATIVE_HIDDEN=2: the extra frames (bit 3), whose drawing is put back afterwards. Thor: 9 of the 14 quick-set
// games show exactly the same pictures; Paper Mario, Smash, Snap, Perfect Dark and Cruis'n USA show at a frame's end
// what that same frame drew (often or sometimes), so their pictures went blocky.
// N64_RA_NATIVE_HIDDEN=3 (automatic): only the shown extra frame (bits 0 and 3), and only once 600 of them in a row
// showed rows no draw of that same frame touched (Dup's tracking); the first one that did turns it off for good.
// Mode 3 also covers the opposite games (2026-11-21): once mode 3 is off and 600 shown
// extra frames in a row drew what they showed (Smash: every frame; DK64: none), the hidden real frames are drawn at
// native size instead (mode 1's choice), since what those games show is the extra frame's own drawing. The first
// shown frame after that whose picture changed without its own drawing (it would show the real frame's native
// drawing) is held (the last picture stays one refresh) and turns this off for good. Before it starts, such a frame
// only starts the count again. Odin 3 Portal Smash capped with mode 1: GPU busy 22.1 -> 18.1% (game 59), 29.0 ->
// 24.7% (91), the same pictures; Flip 19.9 -> 26.7 fps and 15.0 -> 19.7. N64_RA_NATIVE_REAL=0 turns this part off.
// Mode 3 is the default (2026-11-09, after all 14 quick-set games showed the same pictures at 4x on the Thor);
// N64_RA_NATIVE_HIDDEN=0 turns it off. Without run-ahead no frame has bit 3, so nothing changes.
// Set at each retro_run, before the frame's commands, so it applies in command order.
namespace RaNative
{
static int mode = -1, cur_av = 3;
static bool off;
static unsigned clean; // shown extra frames in a row whose shown rows that frame didn't draw
// The first 60 shown frames don't count: starting from a state, GoldenEye's first shown frame looked like it drew what
// it showed and no other one in 1200 did (Thor). Native draws can't start before 600 anyway.
static unsigned warm;
// This frame's draws are at native size only (set_hidden_frame's choice for it). When such a frame turns out to have
// drawn what it shows, that picture is not shown: the last one is held one refresh instead. Spider-Man (Thor
// 2026-11-09): the first frame of its copyright screen, drawn straight into the shown buffer after 600 frames that
// weren't, came out with softer text and a faint bar; held, it shows the black frame before once more.
static bool native_now;
// The opposite case: shown extra frames in a row that drew what they showed (counted once mode 3 is off), whether
// hidden real frames are now drawn at native size, and whether that was turned off for good.
static unsigned drew_run;
static bool real_native, real_off;
// set_hidden_frame's own: whether the frontend draws skip frames at native size now, and the 1200-frame log's counts.
static bool skip_set;
static unsigned frames, native;
// Whether this frontend was asked to build the native-size pipelines ahead (Renderer::prewarm_native_draws).
static bool prewarmed;
static unsigned prewarm_frames; // run-ahead frames before it (mode 3 waits 300 of them)
// A new game in the same process starts over (release audit 0.2.7, item 4): after Smash had turned the shown extra frames
// native, the next game's started native at once, before its own 600 clean frames. RDP::init calls it, as FSkip::init.
static void init()
{
	cur_av = 3;
	off = false;
	clean = warm = 0;
	native_now = false;
	drew_run = 0;
	real_native = real_off = false;
	skip_set = false; // the new frontend draws everything upscaled
	prewarmed = false;
	prewarm_frames = 0;
	frames = native = 0;
}
}
void set_hidden_frame(int av)
{
	static int allow = -1;
	bool &last = RaNative::skip_set;
	unsigned &frames = RaNative::frames, &native = RaNative::native;
	if (allow < 0)
	{
		const char *e = getenv("N64_RA_NATIVE_HIDDEN");
		allow = e ? atoi(e) : 3;
		if (e && allow)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: run-ahead: %s frames drawn at native size\n",
			       allow == 3 ? "shown extra (automatic)" : allow == 2 ? "extra" : "hidden");
		RaNative::mode = allow;
	}
	RaNative::cur_av = av;
	if (!allow || !frontend)
		return;
	bool hidden = allow == 3 ? ((av & 9) == 9 && !RaNative::off && RaNative::clean >= 600) ||
	                           (!(av & 1) && RaNative::real_native && !RaNative::real_off) :
	              allow == 2 ? (av & 8) != 0 : !(av & 1);
	// With super-sampled read-back (the default since 2026-11-17) the skip frames draw the plain 1x pass
	// (Renderer::ssrb_live); N64_RA_NATIVE_SSRB=0 keeps them upscaled as before 2026-11-21.
	static const bool ssrb_native = !(getenv("N64_RA_NATIVE_SSRB") && getenv("N64_RA_NATIVE_SSRB")[0] == '0');
	bool skip = hidden && active_upscaling > 1 && (ssrb_native || !super_sampled_read_back);
	// Run-ahead is on (a frame without video, or an extra one): native draws may come, so their pipelines get built
	// ahead. Mode 3 draws none before 600 clean frames, so it waits 300 run-ahead frames: built at the first one, they
	// competed with the load's own compiles (RP5: the first frame 930 -> 1080 ms).
	if (av != 3 && active_upscaling > 1 && (ssrb_native || !super_sampled_read_back) && !RaNative::prewarmed &&
	    (allow != 3 || ++RaNative::prewarm_frames >= 300))
	{
		frontend->prewarm_native_draws();
		RaNative::prewarmed = true;
	}
	if (skip != last)
	{
		frontend->set_skip_upscaled(skip);
		last = skip;
	}
	RaNative::native_now = skip;
	native += skip;
	if (++frames >= 1200)
	{
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: run-ahead: %u of the last %u frames drawn at native size only\n", native, frames);
		frames = native = 0;
	}
}

static const unsigned cmd_len_lut[64] = {
	1, 1, 1, 1, 1, 1, 1, 1, 4, 6, 12, 14, 12, 14, 20, 22,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,
	1, 1, 1, 1, 2, 2, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,
};

// Repeat frames (default; env N64_RDP_SKIP_DUP=0 turns it off): most games draw 20-30 frames a second, but the VI scans one out every
// refresh. A refresh is skipped (the frontend keeps showing the last picture) when the VI registers are the same as
// last time, the RDP drew nothing into the scanned-out rows since, and those rows' RDRAM hashes the same (CPU
// writes). Interlaced output always scans out. With smart sync, RDRAM is read through the never-protected alias.
// Joey64 frame skip that skips the drawing (order item 11, 2026-11-08; the rule is armN64's src/rdp.c
// frameSkipImage/skipCommand, GPL-2.0-or-later, by the armGBA author): N64_FRAMESKIP=1 leaves every other frame drawn
// into a framebuffer the VI shows undrawn: its triangles and rectangles are not handed to parallel-RDP (modes, loads,
// syncs and drawing into other images such as render-to-texture still are), and its scanout is not made, so the picture
// before it stays on screen. A frame starts at a SET_COLOR_IMAGE into one of the VI's last four origins (within 64 KB)
// other than the one being drawn. A speed setting, not exact: a game that reads back or draws on top of last frame's
// picture sees an old one. N64_FRAMESKIP=2 is automatic: a frame is skipped only when the frontend's audio buffer was at
// a third of its target or less, or ran dry, since the last frame start (it is falling behind), never two in a row.
namespace FSkip
{
static bool enabled, automatic;
static std::atomic<bool> behind{false};
static uint32_t shown[8]; // the VI's last 8 origins (DK64 shows 5)
static unsigned shown_next;
static uint32_t drawing;
static bool into_shown, skipping;
// The buffer being drawn was scanned out since its frame started: a game drawing every frame into the one buffer it
// shows (SM64 Elise; DK64's title) never switches buffers, so a colour image into it starts a new frame once it was
// shown. Without it `skipping` stayed as it was at the last switch: Every other frame left such a game black.
static bool drawing_shown;
// The last scanout showed a buffer the RDP never drew as a frame: the game copies a drawn picture there (DK64's title:
// it draws into 024000 / 04fa00 and shows 0caa00). Skipping a frame would leave the copy's source undrawn, and with two
// buffers the same one is skipped every time, so the picture went black; no frame is skipped while that lasts, nor for
// the next 120 frame starts (`hold`): DK64 shows a drawn buffer between copies, and skipping then left the copy black.
static bool shows_copy;
// The RDP took a texture from a shown buffer: the game draws last frame's picture again (Perfect Dark's Enter Agent
// Name blurs it behind the keyboard). A skipped frame there is a black background, so no frame is skipped for the next
// 120 frame starts. Not the buffer being drawn: SM64 Elise draws into the one buffer it shows and textures from it
// every frame, which is no earlier picture.
static unsigned hold;
static unsigned d_reads; // N64_FRAMESKIP_DEBUG count
static uint64_t frames;
// The buffers frames were drawn into, whether each was skipped, and the frame it was last used: 8 of them, the least
// recently used replaced. With 4 and slot 0 always replaced DK64 (7 addresses) kept stale entries in slots 1-3, so
// its copy 0caa00 matched an old 0ca000 and the copy rule never ran.
static const int NBUF = 8;
static uint32_t buffer[NBUF];
static bool skipped[NBUF];
static uint64_t used[NBUF];
static uint32_t bytes[NBUF]; // the picture's size: its colour image width x 3/4 of it x the pixel size
static int trace_left; // N64_FRAMESKIP_TRACE=1: the first 6000 scanouts are logged
static unsigned dropped, scanouts_skipped, scanouts;
static unsigned d_ci_shown, d_ci_same, d_ci_other, d_starts, d_starts_behind; // N64_FRAMESKIP_DEBUG counts
static std::atomic<unsigned> d_cb_calls{0}, d_cb_active{0}, d_cb_low{0}, d_cb_dry{0}, d_cb_min{100};

// The closest one, not the first: DK64's buffers start 0x9e00 apart (04fa00, 059800), so an origin can be within 64 KB
// of two, and the first match depended on the order the game first used them.
static int shown_index(uint32_t addr)
{
	int best = -1;
	for (int i = 0; i < 8; i++)
		if (shown[i] && shown[i] >= addr && shown[i] - addr < 0x10000 && (best < 0 || shown[i] - addr < shown[best] - addr))
			best = i;
	return best;
}

// Whether an address is inside an earlier frame's picture: a buffer a frame was drawn into other than the one being
// drawn, from its start to its size (a texture taken from last frame's picture starts at the rows it copies). Shown
// origins with 640 x 480 x 2 bytes after each matched Perfect Dark's own textures in play (thousands a window), which
// turned frame skip off there.
static uint32_t cur_width, cur_bpp; // the last colour image's
static bool in_shown(uint32_t addr)
{
	for (int i = 0; i < NBUF; i++)
		if (buffer[i] && buffer[i] != drawing && addr >= buffer[i] && addr < buffer[i] + bytes[i])
			return true;
	return false;
}

// N64_FRAMESKIP_TRACE: each frame's commands, for frame starts 950-990 (what the game draws where).
static struct { unsigned tris, rects, fills, dropped, ci_other, ci_same; uint32_t tex[4], other[4], z; } ft;
static void ft_add(uint32_t *list, uint32_t a)
{
	for (int i = 0; i < 4; i++)
	{
		if (list[i] == a)
			return;
		if (!list[i])
		{
			list[i] = a;
			return;
		}
	}
}
static void ft_log()
{
	if (trace_left > 0 && frames >= 950 && frames <= 990)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: fsframe f%llu into %06x skip %d: tris %u rects %u fills %u dropped %u; z %06x; textures %06x %06x %06x %06x; other images %06x %06x %06x %06x (%u), same %u\n",
		       (unsigned long long)frames, drawing, skipping, ft.tris, ft.rects, ft.fills, ft.dropped, ft.z,
		       ft.tex[0], ft.tex[1], ft.tex[2], ft.tex[3], ft.other[0], ft.other[1], ft.other[2], ft.other[3], ft.ci_other, ft.ci_same);
	memset(&ft, 0, sizeof(ft));
}

static void color_image(uint32_t addr)
{
	into_shown = shown_index(addr) >= 0;
	if (!into_shown)
	{
		ft.ci_other++;
		ft_add(ft.other, addr);
	}
	else if (addr == drawing && !drawing_shown)
		ft.ci_same++;
	else
		ft_log();
	if (!into_shown) d_ci_other++; else if (addr == drawing) d_ci_same++; else d_ci_shown++;
	if (!into_shown || (addr == drawing && !drawing_shown))
		return; // textures drawn in between don't start a frame
	drawing = addr;
	drawing_shown = false;
	frames++;
	d_starts++;
	const bool was_behind = behind.exchange(false, std::memory_order_relaxed); // any low or dry report since the last start
	if (was_behind) d_starts_behind++;
	const bool holding = hold > 0;
	if (holding) hold--;
	int slot = -1;
	for (int i = 0; i < NBUF && slot < 0; i++)
		if (buffer[i] == addr)
			slot = i;
	skipping = shows_copy || holding ? false : automatic ? was_behind && !skipping : (frames & 1) != 0;
	for (int i = 0; i < NBUF && slot < 0; i++)
		if (!buffer[i])
			slot = i;
	if (slot < 0)
	{
		slot = 0;
		for (int i = 1; i < NBUF; i++)
			if (used[i] < used[slot])
				slot = i;
	}
	buffer[slot] = addr;
	skipped[slot] = skipping;
	used[slot] = frames;
	bytes[slot] = cur_width * (cur_width * 3 / 4) * cur_bpp;
}

// Whether to leave this command out.
static bool drop(uint32_t command, uint32_t w1, uint32_t w2)
{
	if (command == 0x3f)
	{
		cur_width = (w1 & 0x3ff) + 1;
		const uint32_t size = (w1 >> 19) & 3; // 2 = 16-bit, 3 = 32-bit
		cur_bpp = size == 3 ? 4 : size == 2 ? 2 : 1;
		color_image(w2 & 0xffffff);
		return false;
	}
	if (trace_left > 0)
	{
		if (command == 0x3d)
			ft_add(ft.tex, w2 & 0xffffff);
		if (command == 0x3e)
			ft.z = w2 & 0xffffff;
		if (command >= 0x08 && command <= 0x0f)
			ft.tris++;
		else if (command == 0x24 || command == 0x25)
			ft.rects++;
		else if (command == 0x36)
			ft.fills++;
	}
	if (command == 0x3d && in_shown(w2 & 0xffffff))
	{
		hold = 120;
		d_reads++;
		return false;
	}
	const bool draws = (command >= 0x08 && command <= 0x0f) || command == 0x24 || command == 0x25 || command == 0x36;
	static const bool nodrop = getenv("N64_FRAMESKIP_NODROP") && *getenv("N64_FRAMESKIP_NODROP") == '1'; // debug: skip scanouts, draw everything
	if (draws && into_shown && skipping && !nodrop)
	{
		dropped++;
		ft.dropped++;
		return true;
	}
	return false;
}

// At a scanout: note the origin; whether the frame there was left undrawn.
static bool skip_scanout(uint32_t origin)
{
	if (shown_index(origin) < 0)
	{
		shown[shown_next] = origin;
		shown_next = (shown_next + 1) & 7;
	}
	int near = -1; // the closest buffer at or below the origin, as shown_index
	for (int i = 0; i < NBUF; i++)
		if (buffer[i] && origin >= buffer[i] && origin - buffer[i] < 0x10000 && (near < 0 || origin - buffer[i] < origin - buffer[near]))
			near = i;
	const bool known = near >= 0;
	if (drawing && (known ? buffer[near] == drawing : origin >= drawing && origin - drawing < 0x10000))
		drawing_shown = true;
	const bool skip = known && skipped[near];
	shows_copy = !known && buffer[0];
	if (shows_copy) hold = 120;
	if (trace_left > 0)
	{
		trace_left--;
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: fstrace f%llu origin %06x near %06x skip %d copy %d hold %u drawing %06x\n",
		       (unsigned long long)frames, origin, known ? buffer[near] : 0, skip, shows_copy, hold, drawing);
	}
	if (++(skip ? scanouts_skipped : scanouts) + scanouts_skipped >= 600)
	{
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: frame skip: %u of the last %u scanouts skipped, %u draws left out.\n",
		       scanouts_skipped, scanouts + scanouts_skipped, dropped);
		static const bool debug = getenv("N64_FRAMESKIP_DEBUG") && *getenv("N64_FRAMESKIP_DEBUG") == '1';
		if (debug)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: frame skip debug: colour images %u into a new shown buffer, %u into the one drawn, %u elsewhere; "
			       "%u frame starts, %u while behind; %u textures from a shown buffer; shown %06x %06x %06x %06x, drawing %06x.\n",
			       d_ci_shown, d_ci_same, d_ci_other, d_starts, d_starts_behind, d_reads, shown[0], shown[1], shown[2], shown[3], drawing);
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: frame skip debug: audio status %u calls, %u active, %u at 33%% or less, %u ran dry, lowest %u%%.\n",
			       d_cb_calls.load(), d_cb_active.load(), d_cb_low.load(), d_cb_dry.load(), d_cb_min.load());
		}
		scanouts = scanouts_skipped = dropped = 0;
		d_cb_calls = 0; d_cb_active = 0; d_cb_low = 0; d_cb_dry = 0; d_cb_min = 100;
		d_ci_shown = d_ci_same = d_ci_other = d_starts = d_starts_behind = d_reads = 0;
	}
	return skip;
}

static void init()
{
	const char *e = getenv("N64_FRAMESKIP");
	enabled = e && (e[0] == '1' || e[0] == '2');
	automatic = e && e[0] == '2';
	behind = false;
	memset(shown, 0, sizeof(shown));
	memset(buffer, 0, sizeof(buffer));
	memset(skipped, 0, sizeof(skipped));
	memset(used, 0, sizeof(used));
	memset(bytes, 0, sizeof(bytes));
	cur_width = cur_bpp = 0;
	trace_left = getenv("N64_FRAMESKIP_TRACE") && *getenv("N64_FRAMESKIP_TRACE") == '1' ? 6000 : 0;
	shown_next = 0;
	drawing = 0;
	into_shown = skipping = drawing_shown = shows_copy = false;
	hold = 0;
	frames = 0;
	dropped = scanouts_skipped = scanouts = 0;
	if (enabled)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: frame skip on: %s.\n", automatic ?
		       "automatic, a frame into a shown buffer is left undrawn while audio runs low (never two in a row)" :
		       "every other frame into a shown buffer is left undrawn");
}
}

namespace Dup
{
static bool enabled;
static uint32_t color_addr, color_width, color_size, scissor_yh, scissor_yl;
static vector<std::pair<uint32_t, uint32_t>> drawn; // byte ranges the RDP drew into since the last scanout
static SamePicture seen;
static bool last_drew; // the last refresh's rows were drawn into since the scanout before (run-ahead's automatic native draws)
static unsigned skipped, scanned;
// Why refreshes were new, over the same 600 (one refresh can count for several): VI registers changed, the RDP
// drew into the scanned-out range (overflow: more than 32 targets, so everything counted), the RDRAM hash changed.
static unsigned why_vi, why_drew, why_overflow, why_hash;

static void add_draw()
{
	uint32_t stride = color_size ? (color_width << (color_size - 1)) : (color_width >> 1);
	uint32_t y0 = scissor_yh, y1 = scissor_yl + 1;
	if (!stride || y1 <= y0)
		return;
	std::pair<uint32_t, uint32_t> r(color_addr + y0 * stride, color_addr + y1 * stride);
	for (auto &d : drawn)
		if (d == r)
			return;
	if (drawn.size() >= 32)
	{
		drawn.assign(1, std::pair<uint32_t, uint32_t>(0, 0xFFFFFFFFu)); // too many targets: everything is dirty
		why_overflow++;
	}
	else
		drawn.push_back(r);
}

static void track(RDP::Op op, uint32_t w1, uint32_t w2)
{
	switch (op)
	{
	case RDP::Op::SetColorImage:
		color_addr = w2 & 0x00FFFFFF;
		color_size = (w1 >> 19) & 3;
		color_width = (w1 & 0x3FF) + 1;
		break;
	case RDP::Op::SetScissor:
		scissor_yh = (w1 & 0xFFF) >> 2;
		scissor_yl = (w2 & 0xFFF) >> 2;
		break;
	case RDP::Op::FillTriangle:
	case RDP::Op::TextureTriangle:
	case RDP::Op::ShadeTriangle:
	case RDP::Op::ShadeTextureTriangle:
	case RDP::Op::TextureRectangle:
	case RDP::Op::TextureRectangleFlip:
	case RDP::Op::FillRectangle:
	case RDP::Op::FillZBufferTriangle:
	case RDP::Op::TextureZBufferTriangle:
	case RDP::Op::ShadeZBufferTriangle:
	case RDP::Op::ShadeTextureZBufferTriangle:
		add_draw();
		break;
	default:
		break;
	}
}

static uint32_t rows_from, rows_to; // what the last refresh showed of RDRAM; none: from >= to
static uint64_t hash_rows()
{
	uint64_t hash = 1469598103934665603ull;
	if (rows_from < rows_to)
	{
		const uint8_t *mem = g_rdram_alias ? static_cast<const uint8_t *>(g_rdram_alias) : DRAM;
		const uint64_t *w = reinterpret_cast<const uint64_t *>(mem + (rows_from & ~7u));
		for (size_t i = 0, n = (rows_to - (rows_from & ~7u)) / 8; i < n; i++)
			hash = (hash ^ w[i]) * 1099511628211ull;
	}
	return hash;
}

// After the old renderer's last work is in RDRAM (wait_for_timeline), before the game goes on.
static void new_renderer()
{
	if (enabled && seen.have_last)
		seen.new_renderer(hash_rows());
}

// True when this refresh would scan out the same picture as the last one.
static bool same_as_last()
{
	const uint32_t vi[SamePicture::Regs] = { *GET_GFX_INFO(VI_STATUS_REG), *GET_GFX_INFO(VI_ORIGIN_REG), *GET_GFX_INFO(VI_WIDTH_REG),
	                          *GET_GFX_INFO(VI_X_SCALE_REG), *GET_GFX_INFO(VI_Y_SCALE_REG), *GET_GFX_INFO(VI_H_START_REG),
	                          *GET_GFX_INFO(VI_V_START_REG), *GET_GFX_INFO(VI_V_SYNC_REG), *GET_GFX_INFO(VI_H_SYNC_REG) };
	// Rows the VI reads: from the origin, the active lines stepped by the Y scale (2.10 fixed point, plus its
	// subpixel start offset), and the next row when it interpolates between two. Exact, because games keep their
	// frame buffers back to back (SM64): a margin made drawing the next frame look like drawing into this one.
	uint32_t type = vi[0] & 3, bpp = type == 3 ? 4 : 2, stride = (vi[2] & 0xFFF) * bpp;
	uint32_t v0 = (vi[6] >> 16) & 0x3FF, v1 = vi[6] & 0x3FF;
	uint32_t lines = v1 > v0 ? (v1 - v0) / 2 : 0;
	uint32_t yscale = vi[4] & 0xFFF, yoff = (vi[4] >> 16) & 0xFFF;
	uint32_t last = lines ? (lines - 1) * yscale + yoff : 0;
	uint32_t rows = lines ? last / 1024 + 1 + ((last & 1023) ? 1 : 0) : 0;
	uint32_t origin = vi[1] & 0x00FFFFFF;
	uint32_t s = origin;
	uint32_t e = std::min<uint64_t>(uint64_t(origin) + uint64_t(rows) * stride, frontend_rdram_size);
	bool drew = false;
	for (auto &d : drawn)
		drew |= d.first < e && s < d.second;
	// N64_RDP_SKIP_DUP_DEBUG=1: the VI registers, the scanned-out range and what the RDP drew, every 60 refreshes
	static const bool dbg = getenv("N64_RDP_SKIP_DUP_DEBUG") && getenv("N64_RDP_SKIP_DUP_DEBUG")[0] == '1';
	static unsigned dbg_n;
	if (dbg && ++dbg_n % 60 == 0)
	{
		char buf[512];
		int n = snprintf(buf, sizeof(buf), "status %x origin %x width %u xs %x ys %x hstart %x vstart %x -> rows %u stride %u [%x,%x) drew %d; draws",
		                 vi[0], vi[1], vi[2], vi[3], vi[4], vi[5], vi[6], rows, stride, s, e, drew);
		for (size_t i = 0; i < drawn.size() && i < 8 && n < int(sizeof(buf)) - 24; i++)
			n += snprintf(buf + n, sizeof(buf) - n, " [%x,%x)", drawn[i].first, drawn[i].second);
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: dup debug: %s\n", buf);
	}
	drawn.clear();
	last_drew = drew;
	rows_from = type >= 2 ? s : 0;
	rows_to = type >= 2 ? e : 0;
	const uint64_t hash = hash_rows();
	// No active picture: the H_START range is empty, or starts past the right edge, after parallel-RDP's offset
	// (video_interface.cpp decode_vi_registers / scanout). parallel-RDP holds the last picture for under 4 such
	// scanouts and then shows black (persist_frame_on_invalid_input). Skipping them as repeats stopped that count,
	// so the hold never ended: osViBlack (H_START 0) during Perfect Dark's mission loads kept the menu on screen.
	const int h_off = int(vi[7] & 0x3FF) > int(RDP::VI_V_SYNC_NTSC + 25) ? int(RDP::VI_H_OFFSET_PAL) : int(RDP::VI_H_OFFSET_NTSC);
	const int h_lo = std::max(int((vi[5] >> 16) & 0x3FF) - h_off, 0);
	const int h_hi = std::min(int(vi[5] & 0x3FF) - h_off, int(RDP::VI_SCANOUT_WIDTH));
	const bool no_picture = h_hi <= h_lo || h_lo >= int(RDP::VI_SCANOUT_WIDTH);
	SamePicture::Refresh now;
	memcpy(now.vi, vi, sizeof(vi));
	now.hash = hash;
	now.drew = drew;
	now.never = no_picture || (vi[0] & 0x40); // serrate: interlaced fields alternate
	// timeline_value is signalled for this frame in complete_frame
	const bool same = seen.same(now, timeline_value, [](uint64_t value) { return frontend->timeline_reached(value); });
	why_vi += !seen.vi_same; why_drew += drew; why_hash += !seen.hash_same;
	return same;
}
}

// Texture pack keys, measurement only (env N64_RDP_TEXKEYS=<file>; master list item 35, step A). Off: nothing runs.
// Computes, for every textured draw, the key GLideN64 would look a texture pack up with (TextureCache::update ->
// _calcTileSizes -> _loadHiresTexture, GLideN64/src/Textures.cpp; state from gDPSetTextureImage, gDPSetTile,
// gDPSetTileSize, gDPLoadTile, gDPLoadBlock, gDPLoadTLUT in gDP.cpp, decoded as RDP.cpp does), hashed with GLideNHQ's
// Rice CRC (TxUtil::checksum64, copied). Nothing is rendered differently. Every 60 frames the key counts go to the
// file; the pack lookup happens on the PC (tools/htsindex.py), so the pack never has to be on the device.
// GLideN64 code: GPLv2-or-later (Joey64 is GPL-3.0-or-later).
// Texture packs (env N64_RDP_TEXPACK=<folder>; master list item 35, step B). The folder holds a GLideN64 pack for this
// ROM (<ROM name>_HIRESTEXTURES.hts, or a PNG pack folder named after the ROM); GLideNHQ reads it (joey/texpack_ghq).
// TexKeys computes GLideN64's key at each textured draw; the first time a key is seen, a worker thread looks it up,
// decodes it to RGBA8 and writes it into the renderer's replacement buffer (N64_RDP_TEXPACK_MB, default 256, capped at
// the GPU's storage buffer range). Until it is there the draw keeps the N64 texture (as Dolphin, PCSX2, PPSSPP and Azahar
// do with async loading), so loading never stalls a frame. Draws whose texture has a replacement get it through
// CommandProcessor::set_tile_replace, queued just before the draw; the TEXPACK shaders sample it in place of TMEM.
// The buffer is a ring: when it is full, the worker evicts the replacements in its way that no draw has used for a
// while (first 10 s, then down to 8 frames, past what the GPU can still have in flight) and skips the ones in use; an
// evicted replacement loads again the next time a draw wants it. Where the driver allows it the replacements go into a
// 2D image instead (CommandProcessor::enable_texpack), sampled with one hardware bilinear read: placed on shelves (rows
// of one height class, 2^k + 2 for the 1-texel wrap gutter around each), each shelf its own eviction ring. Without this a whole pack (Mario Kart 64 Reloaded:
// 217 MB in 40 s) fills the buffer and new textures stop being replaced; 256 MB is also the Mali-G52's limit.
// Off: nothing runs and the stock shaders are used.
namespace TexPack
{
static bool enabled;
static uint32_t *texels;
static size_t capacity; // texels
static RDP::CommandProcessor::TexpackImage image; // width 0: the buffer path
static std::string dir, rom;

struct Key
{
	uint64_t crc;
	uint16_t fmt, siz;
	bool operator==(const Key &o) const { return crc == o.crc && fmt == o.fmt && siz == o.siz; }
};
// state: 0 queued, 1 ready, 2 none (not in the pack, or too big), 3 being evicted (worker), 4 evicted or found no room
// (a draw from frame retry_at on queues it again). last_used: the frame of the last draw that wanted it. Eviction and
// use meet as in Dekker's algorithm (both sequentially consistent): a draw stores last_used, then reads state; the
// worker moves state 1 -> 3, then reads last_used and backs out if it is recent. So either the draw sees 3 and keeps
// the N64 texture, or the worker sees the draw and leaves the replacement alone.
struct Entry
{
	std::atomic<int> state{0};
	std::atomic<uint32_t> last_used{0};
	std::atomic<uint32_t> retry_at{0};
	uint32_t offset = 0, size = 0; // offset: texels into the buffer, or x | y << 14 of the first texel in the image
	uint32_t span = 0;             // worker only: length in its ring (texels, or the image slot's width)
	bool mips = false;             // the image holds its mip chain (written before state 1)
	bool was_evicted = false;      // worker only, dev counter: evicted once
	uint32_t carve = 0;            // worker only: not a replacement but a carved column (its id; size = its shelves' height)
	Key key{};
	uint64_t strong = 0;           // GLideN64's strong CRC of the texture, the worker's second try (set before queueing)
	bool warm = false;             // queued by the warm-up at start (set before queueing)
	bool bumped = false;           // render thread: a draw asked for it while its warm-up job waited, so it was queued again
	bool warm_done = false;        // worker only: its warm-up job has been counted
	bool rice = false;             // render thread: used as a Rice Video key (alt_used counts it once)
	uint32_t win = 0;              // render thread: the count window it was last drawn in (count_draw), and whether the
	bool win_pack = false;         // pack's texture was on it there
};
// What a key was computed from (hiresKey), for the strong CRC of a texture seen for the first time: RDRAM is read
// then, as GLideN64 does at the same draw; the worker runs later, when RDRAM may hold something else.
struct KeyIn
{
	const uint8_t *src = nullptr, *pal = nullptr;
	int width = 0, height = 0, size = 0, bpl = 0;
};
struct KeyHash
{
	size_t operator()(const Key &k) const { return size_t(k.crc * 0x9E3779B97F4A7C15ull) ^ (size_t(k.fmt) << 3) ^ k.siz; }
};
static std::unordered_map<Key, Entry, KeyHash> entries; // render thread only (pointers stay valid)
static std::unordered_set<Key, KeyHash> alt_seen;       // render thread: GLideN64 keys already probed (alt_mode)

static std::thread worker;
static std::mutex lock;
static std::condition_variable wake;
// Signalled (under lock) whenever the worker finishes a job, for draws that wait for their replacement (wait_budget_us).
static std::condition_variable loaded_cv;
static std::vector<std::pair<Key, Entry *>> queue;
static bool stopping;
static std::atomic<unsigned> loaded_count, loaded_kb, failed_count, evicted_count;
// Dev (N64_RDP_TEXPACK_DEBUG=1, 5u): evictions by the pass that made them (unused 600, 120 or only 8 frames: the last
// shows on screen as the N64 texture until it loads again) and replacements loaded again after an eviction.
static bool debug_on;
static std::atomic<unsigned> evicted_by[3], reloaded_count, reclaimed_count;
// Dev (debug on): worker time in microseconds since start, in the lookup (read + decode), the mip chain and the copy
// into the image or buffer, and the most a single load took (5u: how long a texture shows the N64 one first).
static std::atomic<uint64_t> us_lookup, us_mips, us_write;
// Replacements loaded at half size (or less) because the room was full of ones in use (5u flicker fix, below).
static std::atomic<unsigned> halved_count;
// The shortest time a replacement must go undrawn before the worker may take it out. It was 8 frames: a replacement
// drawn 8 frames ago and taken out showed as the N64 texture until it loaded again, and with the room full that
// repeated, the texture flickering between the pack's and the N64's (2026-11-29: "prioritize Fixing texture
// pack flicker to not happen"). Now a replacement drawn in the last 2 s stays; a new one that finds no room comes in
// at half size, and again, until it fits. N64_RDP_TEXPACK_HOT8=1 (dev) brings back the 8-frame pass.
static bool hot8_on;
static std::atomic<unsigned> us_worst;
static std::atomic<unsigned> strong_hits; // found by the strong CRC (the Rice key wasn't in the pack)
// Rice Video's palette keys (2026-12-08, the alternative CRC gap of the second pack review). For a
// 4-bit texture with palette N, Rice Video takes the palette CRC from TLUT entry 32 N, not 16 N: RDP_Texture.h already
// points PalAddress at palette N and TextureManager.cpp adds palette << 4 again (with its default, no full TMEM). Packs
// it dumped are keyed that way; GLideN64 has txHresAltCRC for them (off by default, "Alternative CRC calculation (for
// old Rice Video packs)": TexFilterPalette + (palette << 5)). Trying that key on every miss could give a draw with
// palette N what a GLideN64-dumped pack has for palette 2N (entry 32 N is where palette 2N starts), so a pack has to
// show it is keyed that way first. Every 4-bit texture with palette > 0 whose two keys differ is looked up once by
// both (exact keys, no fallbacks). With 4 found by Rice Video's key and 8 times more than by GLideN64's, Rice Video's
// key is tried first for the rest of the game (GLideN64 with the option on uses only it; GLideN64's key still when
// the pack lacks it); with 4 found by GLideN64's and 8 times more than by Rice Video's, the probing stops. Dev:
// N64_RDP_TEXPACK_ALTCRC=1 tries Rice Video's key from the start, 0 never.
enum { ALT_PROBE, ALT_ON, ALT_OFF };
static int alt_mode;
static unsigned alt_norm, alt_rice; // probed textures found by GLideN64's key / Rice Video's
static unsigned alt_used;           // replacements found by Rice Video's key and used

// Warm-up (2026-12-08: texture packs warm up the way the pipeline lists do): the replacements this
// device's plays of the game asked for, in the order they were first asked for, are kept in N64_RDP_TEXPACK_WARM (the
// app names one file per game and pack). At start the first of them, up to 88% of the replacement image, are queued
// before the game draws, so its opening scenes find them loaded instead of drawing the N64 texture while they load. A
// draw that wants one still waiting is queued again at the front. The first play of a pack has no list. A key the pack
// no longer has is dropped at the next save. N64_RDP_TEXPACK_WARMUP=0 (dev): the list is kept, nothing is queued.
struct WarmRec
{
	uint64_t crc;
	uint16_t fmt, siz;
	uint32_t texels; // the replacement's size, for the start budget
	uint64_t strong;
};
static_assert(sizeof(WarmRec) == 24, "the warm-up file's record is 24 bytes");
static const uint32_t warm_max = 16384;
static std::string warm_path;
static std::vector<WarmRec> warm_list; // the file's list, then the worker's additions (worker only once it runs)
static std::unordered_map<Key, size_t, KeyHash> warm_index; // key -> place in warm_list
static std::vector<char> warm_gone; // per place: the pack didn't have it (left out at the next save)
static unsigned warm_dirty, warm_queued, warm_found, warm_added;
static unsigned warm_left; // worker only: warm-up jobs not taken yet
// The replacement image's size at the last save (J64TWRM2), for the pre-size: width, and the tallest it was.
static uint32_t warm_img_w, warm_img_h;
static std::chrono::steady_clock::time_point warm_t0, warm_saved_at;

// The pack while the game runs (joey64_rdp_texpack_set and _show, any thread): which one, and whether it shows. Taken in
// between two frames (apply_upscaling_change). Not shown, the draws get no replacements and the pack stays loaded; another
// pack, or the same one read again, comes with a new renderer, as at the start. Until the first ask the environment says
// which pack there is. asked counts the asks; done is the last one taken in.
struct Pick
{
	bool given = false; // dir, warm and mb are the app's; else the environment's
	std::string dir, warm;
	size_t mb = 0;
	bool shown = true;
};
static std::mutex pick_lock;
static Pick pick_next;                     // under pick_lock
static bool pick_other;                    // under pick_lock: another pack was asked for since the last take
static std::atomic<uint32_t> pick_asked{0}, pick_done{0};
static Pick pick;                          // render thread: what is on now
static bool parked;                        // render thread: there is a pack, not loaded because it isn't shown
// What the app shows (joey64_rdp_texpack_state): 0 no pack on, 1 its index is being read, 2 it is in, 3 it couldn't be read.
static std::atomic<int> now_state{0};
// The textures drawn in the last half second and how many of them came from the pack; the draws of the last frame that
// still wait for theirs.
static std::atomic<uint64_t> now_counts{0}; // textures drawn (low half) and those of them from the pack, read as one
static std::atomic<unsigned> now_waiting{0};
static uint32_t win_no = 1, win_frames;
static unsigned win_drawn, win_from;

static void warm_read()
{
	warm_list.clear();
	warm_index.clear();
	warm_gone.clear();
	warm_dirty = warm_queued = warm_found = warm_added = warm_left = 0;
	warm_img_w = warm_img_h = 0;
	const char *p = pick.given ? pick.warm.c_str() : getenv("N64_RDP_TEXPACK_WARM");
	warm_path = p ? p : "";
	if (warm_path.empty())
		return;
	if (FILE *f = fopen(warm_path.c_str(), "rb"))
	{
		char magic[8];
		uint32_t n = 0;
		const bool v2 = fread(magic, 1, 8, f) == 8 && memcmp(magic, "J64TWRM2", 8) == 0;
		const bool v1 = !v2 && memcmp(magic, "J64TWRM1", 8) == 0;
		uint32_t wh[2] = {};
		if ((v1 || v2) && fread(&n, 4, 1, f) == 1 && n <= warm_max && (!v2 || fread(wh, 4, 2, f) == 2))
		{
			warm_img_w = wh[0];
			warm_img_h = wh[1];
			warm_list.resize(n);
			if (n && fread(warm_list.data(), sizeof(WarmRec), n, f) != n)
				warm_list.clear();
		}
		fclose(f);
	}
	for (size_t i = 0; i < warm_list.size(); i++)
		warm_index.emplace(Key{ warm_list[i].crc, warm_list[i].fmt, warm_list[i].siz }, i);
	warm_gone.assign(warm_list.size(), 0);
}

// Render thread, before the worker starts: the list's first replacements into the queue, the first asked for at the
// back (the worker takes the newest first, and a draw's own requests go behind it, so they come before these).
static void warm_queue()
{
	const char *w = getenv("N64_RDP_TEXPACK_WARMUP");
	if (warm_list.empty() || (w && w[0] == '0'))
		return;
	// At most 88% of the image, which is pre-sized to the last play's size, so the warm-up doesn't grow it mid-start (a
	// grow costs ~40 ms); a list with no last size: 88% of the 128 MB start. The cost below counts a full mip chain for
	// every replacement, so less is used (189 MB counted was 119 MB of textures). Was 96 MB (2026-12-08 morning, Paper
	// Mario intro, LZ4 pack: about half of the 650-700 on the list; the rest loaded mid-play, 4-20 low-res frames at the
	// 8 ms budget on the Odin 2 Portal, RG477M and RP5). 75% left the last 40 of 695 out: 2 low-res frames at one late
	// scene, 30 evicted; 88% took all 694 (206 MB counted, 421 ms on the Odin 2 Portal): 0 low-res frames, 0-2 ms
	// waited, 1 evicted. N64_RDP_TEXPACK_WARM_PCT (dev, 50-95) sets the share, N64_RDP_TEXPACK_WARM_MB (dev) a lower cap.
	unsigned pct = 88;
	if (const char *wp = getenv("N64_RDP_TEXPACK_WARM_PCT"))
		if (atoi(wp) >= 50 && atoi(wp) <= 95)
			pct = unsigned(atoi(wp));
	uint64_t budget = uint64_t(capacity) * 4 * pct / 100;
	if (const char *wmb = getenv("N64_RDP_TEXPACK_WARM_MB"))
		if (atoi(wmb) > 0)
			budget = std::min<uint64_t>(budget, uint64_t(atoi(wmb)) << 20);
	uint64_t used = 0;
	size_t n = 0;
	for (; n < warm_list.size(); n++)
	{
		const uint64_t cost = uint64_t(warm_list[n].texels) * 16 / 3; // RGBA8 with its mip chain
		if (used + cost > budget)
			break;
		used += cost;
	}
	for (size_t i = n; i-- > 0;)
	{
		const WarmRec &r = warm_list[i];
		const Key k = { r.crc, r.fmt, r.siz };
		Entry *e = &entries[k];
		e->key = k;
		e->strong = r.strong;
		e->warm = true;
		queue.emplace_back(k, e);
	}
	warm_queued = warm_left = unsigned(n);
	warm_t0 = std::chrono::steady_clock::now();
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: warm-up: the first %u of %u replacements this game used before "
	       "(%u MB) queued before the first frame.\n", unsigned(n), unsigned(warm_list.size()), unsigned(used >> 20));
}

// Worker (or stop, after it ended): the list without the keys the pack didn't have, written whole and renamed in.
static void warm_save()
{
	if (warm_path.empty() || !warm_dirty)
		return;
	std::vector<WarmRec> out;
	out.reserve(warm_list.size());
	for (size_t i = 0; i < warm_list.size() && out.size() < warm_max; i++)
		if (!warm_gone[i])
			out.push_back(warm_list[i]);
	const std::string tmp = warm_path + ".part";
	FILE *f = fopen(tmp.c_str(), "wb");
	bool ok = f != nullptr;
	if (f)
	{
		const uint32_t n = uint32_t(out.size());
		// the tallest the image was in this play or the last one, at the same width
		if (image.width && image.width != warm_img_w)
			warm_img_w = image.width, warm_img_h = 0;
		warm_img_h = std::max(warm_img_h, uint32_t(image.height));
		const uint32_t wh[2] = { warm_img_w, warm_img_h };
		ok = fwrite("J64TWRM2", 1, 8, f) == 8 && fwrite(&n, 4, 1, f) == 1 && fwrite(wh, 4, 2, f) == 2 &&
		     (n == 0 || fwrite(out.data(), sizeof(WarmRec), n, f) == n);
		ok = fclose(f) == 0 && ok;
	}
	if (ok && rename(tmp.c_str(), warm_path.c_str()) == 0)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: warm-up list saved, %u replacements (%u new this play).\n",
		       unsigned(out.size()), warm_added);
	else
	{
		remove(tmp.c_str());
		log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: texture packs: could not write the warm-up list %s.\n", warm_path.c_str());
	}
	warm_dirty = 0;
	warm_saved_at = std::chrono::steady_clock::now();
}

// Worker: a job's warm-up count, once per entry (a bumped entry has two jobs).
static void warm_taken(Entry *e)
{
	if (!e->warm || e->warm_done)
		return;
	e->warm_done = true;
	if (warm_left && --warm_left == 0)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: warm-up done, %u of %u loaded in %.0f ms.\n", warm_found,
		       warm_queued, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - warm_t0).count());
}
static bool full_logged;
static std::atomic<uint32_t> frame_no{1}; // render thread counts frames, the worker reads them
// The frame the oldest generated picture still in work took its replacements from (ItpPack), 0 for none: the worker leaves
// everything drawn since then in its place.
static std::atomic<uint32_t> held_from{0};
static bool held(const Entry *e)
{
	const uint32_t from = held_from.load();
	return from && int32_t(e->last_used.load() - from) >= 0;
}
// Worker only. A ring of positions [0, len): the buffer, or one image shelf (x positions).
struct Ring
{
	size_t len = 0, cursor = 0;
	std::map<uint32_t, Entry *> resident; // ready replacements by position
};
struct Shelf
{
	uint32_t y, height;
	Ring ring;
	uint32_t x0 = 0;     // a carved column's shelf: its left edge in the image (its ring is the column's width)
	uint32_t parent = 0; // the carved column it is part of, 0 for a full-width shelf
	bool dead = false;   // its column was taken out: removed at the next placement
};
static Ring buffer_ring;
static std::vector<Shelf> shelves; // image path
// Carved columns (5u room, 2026-11-29). A replacement whose height class had no room went on a taller shelf, and the rows
// over it in its slot held nothing: with Mario Kart 64's pack 21-30% of the image. Now it takes a column on the taller
// shelf (free room, or in the eviction passes room made there), up to 4 times its height wide, and the column becomes a
// stack of shelves of its own class (`subs`) that later replacements fill first. The column stays in the taller shelf's
// ring as one placeholder (`carves`), taken out only with everything on its shelves. With the doubling heights (below),
// Odin 2 Portal, Mario Kart 64's 11.2 GB pack, 2 minutes of attract and a race at 4x, 256 MB, two runs each against the
// old placement: level 0 50-51% of the image against 35-38%, evicted after 2 s unused 542-559 against 868-878, loaded
// again 42-49 against 70-90, loaded at half size 250-271 against 334-356, 60 fps both; at 512 MB about level (loaded
// again 25 against 28). N64_RDP_TEXPACK_CARVE=0 (dev): a slot on the taller shelf, as before.
static std::vector<Shelf> subs;
static std::unordered_map<uint32_t, std::unique_ptr<Entry>> carves;
static uint32_t next_carve = 1;
static bool carve_on = true;
static std::atomic<unsigned> carved_count;
static uint32_t shelves_end;       // image rows below this belong to a shelf
static const uint32_t NEVER = UINT32_MAX;

static size_t texels_of(const Entry *e) { return size_t(e->size & 0xffffu) * (e->size >> 16); }

// Worker: take e out of the buffer unless a draw used it in the last `hot` frames (NEVER: leave everything).
static bool try_evict(Entry *e, uint32_t hot)
{
	if (frame_no.load() - e->last_used.load() < hot || held(e))
		return false; // recent: not even the brief state 3, which would make a draw skip it
	int one = 1;
	if (!e->state.compare_exchange_strong(one, 3))
		return false;
	if (frame_no.load() - e->last_used.load() < hot || held(e)) // the frame first, then the hold: see ItpPack::Use
	{
		e->state.store(1);
		return false;
	}
	loaded_kb -= unsigned(texels_of(e) * 4 / 1024);
	evicted_count++;
	evicted_by[hot >= 600 ? 0 : hot >= 120 ? 1 : 2]++;
	e->was_evicted = true;
	e->state.store(4);
	return true;
}

// Worker: whether e (a replacement, or a carved column with all it holds) went undrawn for `hot` frames.
static bool cold_any(const Entry *e, uint32_t hot)
{
	if (!e->carve)
		return frame_no.load() - e->last_used.load() >= hot && !held(e);
	for (auto &s : subs)
		if (!s.dead && s.parent == e->carve)
			for (auto &r : s.ring.resident)
				if (!cold_any(r.second, hot))
					return false;
	return true;
}

// Worker: try_evict, and for a carved column every replacement on its shelves (all or the column stays; those taken out
// before one in use stay out). The column's shelves are marked dead, so no reference into `subs` moves meanwhile.
static bool evict_any(Entry *e, uint32_t hot)
{
	if (!e->carve)
		return try_evict(e, hot);
	const uint32_t id = e->carve;
	for (auto &s : subs)
		if (!s.dead && s.parent == id)
			for (auto it = s.ring.resident.begin(); it != s.ring.resident.end();)
			{
				if (!evict_any(it->second, hot))
					return false;
				it = s.ring.resident.erase(it);
			}
	for (auto &s : subs)
		if (!s.dead && s.parent == id)
		{
			s.dead = true;
			s.ring.len = 0;
		}
	carves.erase(id); // e goes with it: callers only erase its ring position after this
	return true;
}

// Worker: room for n in ring r from its cursor on, evicting what is in the way and was not used in the last `hot`
// frames. Returns the position or SIZE_MAX after a full lap.
static size_t ring_place(Ring &r, size_t n, uint32_t hot)
{
	if (n > r.len)
		return SIZE_MAX;
	size_t travelled = 0;
	while (travelled <= r.len + n)
	{
		if (r.cursor + n > r.len)
		{
			travelled += r.len - r.cursor;
			r.cursor = 0;
		}
		const size_t end = r.cursor + n;
		// replacements overlapping [cursor, end): the one starting before cursor, then those starting inside
		auto it = r.resident.upper_bound(uint32_t(r.cursor));
		if (it != r.resident.begin())
		{
			auto prev = std::prev(it);
			if (prev->first + prev->second->span > r.cursor)
				it = prev;
		}
		bool blocked = false;
		while (it != r.resident.end() && it->first < end)
		{
			Entry *e = it->second;
			if (!evict_any(e, hot))
			{
				const size_t past = it->first + e->span;
				travelled += past - r.cursor;
				r.cursor = past;
				blocked = true;
				break;
			}
			it = r.resident.erase(it);
		}
		if (blocked)
			continue;
		const size_t at = r.cursor;
		r.cursor = end;
		return at;
	}
	return SIZE_MAX;
}

// Worker, buffer path: n texels. Returns the offset or SIZE_MAX.
static size_t place(size_t n)
{
	for (uint32_t hot : { 600u, 120u, 8u })
	{
		if (hot < 120 && !hot8_on)
			break;
		const size_t at = ring_place(buffer_ring, n, hot);
		if (at != SIZE_MAX)
			return at;
	}
	return SIZE_MAX;
}

// Worker, image path: a slot of sw x sh texels (replacement plus gutter). Free room on a shelf of its height class
// first, then a new shelf, then eviction on shelves of its class and then taller ones. Returns the shelf or -1.
// Worker, image path: rows for a new shelf of height cls from neighbouring shelves (any class) whose replacements no
// draw used in the last `hot` frames. A shelf keeps its height class for good otherwise, so the rows a game's menus
// gave small textures stayed theirs in the races, while the race's big classes had 2-3 shelves and evicted what was
// in use 8 frames ago over and over (5u, Odin 3 Portal 2026-11-28, Mario Kart 64 with a 11.2 GB pack: 3499 such
// evictions and 3050 loads again in 2 minutes; on screen the textures flickered between the pack's and the N64's).
// The shelves' replacements are evicted, the new shelf takes their first rows and the rest become shelves of the
// largest classes that fit (under 18 rows left: unused). Returns the new shelf's index or -1.
static bool reclaim_on = true; // N64_RDP_TEXPACK_RECLAIM=0 (dev): shelves keep their rows, as before
// Shelf heights (slot rows, gutter included), smallest first: 18 << k (18, 36, 72, ... 4608), each twice the one below,
// so a carved column (above) on the next class up holds two of its slots. They were 2^k + 2 (18, 34, 66, ...), which fit
// the N64's power-of-two sizes exactly but left a 34-row shelf room for only one 18-row slot: a small replacement whose
// class was full took a whole taller slot (5u room line, Odin 2 Portal 2026-11-29, Mario Kart 64 at 256 MB: 21-30% of the
// image was rows over replacements on taller shelves). Quarter steps between the powers of two did worse (more shelves
// part used). N64_RDP_TEXPACK_CLASSES=2 (dev): 2^k + 2, as before.
static std::vector<uint32_t> classes;
static void make_classes(bool doubling)
{
	classes.clear();
	if (doubling)
		for (uint32_t c = 18; c < 4098 * 2; c *= 2)
			classes.push_back(c);
	else
		for (uint32_t c = 18; c <= 4098; c = (c - 2) * 2 + 2)
			classes.push_back(c);
}
// The smallest class at least sh rows tall, or 0.
static uint32_t class_for(uint32_t sh)
{
	for (uint32_t c : classes)
		if (c >= sh)
			return c;
	return 0;
}
static int reclaim_rows(uint32_t cls, uint32_t hot)
{
	auto cold = [hot](const Shelf &s) {
		for (auto &r : s.ring.resident)
			if (!cold_any(r.second, hot))
				return false;
		return true;
	};
	for (size_t i = 0; i < shelves.size(); i++)
	{
		uint32_t rows = 0;
		size_t j = i;
		while (j < shelves.size() && rows < cls && cold(shelves[j]) &&
		       (j == i || shelves[j].y == shelves[j - 1].y + shelves[j - 1].height))
			rows += shelves[j++].height;
		if (rows < cls)
			continue;
		bool all = true;
		for (size_t k = i; k < j && all; k++)
			for (auto it = shelves[k].ring.resident.begin(); it != shelves[k].ring.resident.end();)
			{
				if (!evict_any(it->second, hot))
				{
					all = false; // a draw wanted it meanwhile: these shelves stay, some of them emptied
					break;
				}
				it = shelves[k].ring.resident.erase(it);
			}
		if (!all)
			continue;
		const uint32_t y = shelves[i].y;
		shelves.erase(shelves.begin() + long(i), shelves.begin() + long(j));
		std::vector<Shelf> made(1);
		made[0].y = y;
		made[0].height = cls;
		made[0].ring.len = image.width;
		uint32_t at = y + cls, left = rows - cls;
		for (auto c = classes.rbegin(); c != classes.rend(); ++c)
			while (left >= *c)
			{
				Shelf s;
				s.y = at;
				s.height = *c;
				s.ring.len = image.width;
				made.push_back(std::move(s));
				at += *c;
				left -= *c;
			}
		shelves.insert(shelves.begin() + long(i), std::make_move_iterator(made.begin()), std::make_move_iterator(made.end()));
		reclaimed_count++;
		return int(i);
	}
	return -1;
}

// Worker, image path: a column of the taller shelf `tall` made into shelves of class cls, and the slot on its first.
// Without carving, or too short for two, the slot on `tall` itself.
static Shelf *carve(Shelf &tall, uint32_t cls, uint32_t sw, uint32_t &x, uint32_t hot = NEVER)
{
	const uint32_t k = tall.height / cls;
	if (!carve_on || k < 2)
	{
		const size_t at = ring_place(tall.ring, sw, hot);
		return at == SIZE_MAX ? nullptr : (x = uint32_t(at), &tall);
	}
	uint32_t cw = std::max(sw, std::min(4 * (cls - 2), 512u));
	if (cw > tall.ring.len)
		cw = sw;
	size_t at = ring_place(tall.ring, cw, hot);
	if (at == SIZE_MAX && cw > sw)
		at = ring_place(tall.ring, cw = sw, hot);
	if (at == SIZE_MAX)
		return nullptr;
	const uint32_t id = next_carve++, x0 = tall.x0 + uint32_t(at), y0 = tall.y;
	std::unique_ptr<Entry> col(new Entry);
	col->carve = id;
	col->span = cw;
	col->size = cls;
	col->state.store(1);
	tall.ring.resident[uint32_t(at)] = col.get();
	carves[id] = std::move(col);
	const size_t first = subs.size(); // `tall` may be in subs: not used past here
	for (uint32_t i = 0; i < k; i++)
	{
		Shelf s;
		s.x0 = x0;
		s.y = y0 + i * cls;
		s.height = cls;
		s.ring.len = cw;
		s.parent = id;
		subs.push_back(std::move(s));
	}
	carved_count++;
	const size_t a = ring_place(subs[first].ring, sw, NEVER);
	return a == SIZE_MAX ? nullptr : (x = uint32_t(a), &subs[first]);
}

// Worker, image path (2026-12-06): the image made taller by at least cls rows, in 128 MB steps up
// to its cap, keeping every placed replacement where it is (same width, the used rows copied on the GPU). After the
// first refusal it stays at its size.
static std::atomic<unsigned> grown_count;
#ifdef JOEY64_INTERP_TRACE
static void shared_changed(); // the second processor's pictures use the same image (ItpPack)
static void shared_gone();
static void shared_history_gone();
}
namespace Itp { static void pack_ends(bool any = false); }
namespace TexPack
{
#endif
static bool grow(uint32_t cls)
{
	if (image.max_height <= image.height || !image.grow_rows)
		return false;
	uint32_t h = image.height;
	while (h < image.max_height && h < shelves_end + cls)
		h = std::min(image.max_height, h + image.grow_rows);
	if (h < shelves_end + cls)
		return false;
	using clk = std::chrono::steady_clock;
	const auto t0 = clk::now();
	size_t pitch = 0;
	void *p = frontend->texpack_grow(h, shelves_end, pitch, [] {
		std::lock_guard<std::mutex> l(lock);
		return stopping;
	});
	if (!p)
	{
		image.max_height = image.height;
		log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: texture packs: the replacement image stays %ux%u.\n", image.width,
			   image.height);
		return false;
	}
	texels = static_cast<uint32_t *>(p);
	image.height = h;
	image.row_pitch = pitch;
	capacity = std::min(pitch * h / 4, size_t(1) << 28);
#ifdef JOEY64_INTERP_TRACE
	shared_changed(); // before a draw can name the new rows
#endif
	grown_count++;
	if (!warm_path.empty() && h > warm_img_h)
		warm_dirty++; // the pre-size remembers it
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: replacement image now %ux%u (%u MB), took %u ms.\n",
		   image.width, h, unsigned((pitch * h) >> 20),
		   unsigned(std::chrono::duration_cast<std::chrono::milliseconds>(clk::now() - t0).count()));
	return true;
}

static Shelf *place2d(uint32_t sw, uint32_t sh, uint32_t &x)
{
	subs.erase(std::remove_if(subs.begin(), subs.end(), [](const Shelf &s) { return s.dead; }), subs.end());
	const uint32_t cls = class_for(sh);
	if (!cls || cls > std::max(image.height, image.max_height) || sw > image.width)
		return nullptr;
	auto on = [&](Shelf &s, uint32_t hot) {
		const size_t at = ring_place(s.ring, sw, hot);
		return at == SIZE_MAX ? false : (x = uint32_t(at), true);
	};
	for (auto &s : subs)
		if (s.height == cls && on(s, NEVER))
			return &s;
	for (auto &s : shelves)
		if (s.height == cls && on(s, NEVER))
			return &s;
	if (shelves_end + cls <= image.height)
	{
		Shelf sh_new;
		sh_new.y = shelves_end;
		sh_new.height = cls;
		sh_new.ring.len = image.width;
		shelves.push_back(std::move(sh_new));
		shelves_end += cls;
		if (on(shelves.back(), NEVER))
			return &shelves.back();
	}
	// Free room on a taller shelf before taking anything out (5u: the race's 1024-tall class evicted while taller and
	// same-class shelves elsewhere had room), as a carved column (above). By index: carve() adds to subs.
	for (uint32_t c : classes)
	{
		if (c <= cls)
			continue;
		for (size_t i = 0; i < subs.size(); i++)
			if (subs[i].height == c)
				if (Shelf *s = carve(subs[i], cls, sw, x))
					return s;
		for (size_t i = 0; i < shelves.size(); i++)
			if (shelves[i].height == c)
				if (Shelf *s = carve(shelves[i], cls, sw, x))
					return s;
	}
	for (uint32_t hot : { 600u, 120u, 8u })
	{
		// Nothing unused for 2 s made room: a taller image before taking out what was drawn in the last 2 s. (Grown
		// after the 10 s pass instead, Majora's Mask Reloaded 4K grew to the full 1 GB for the same replaced share as a
		// fixed 512 MB image, 500 MB more memory: tg2, Odin 2 Portal, 2026-12-06.)
		if (hot == 8 && grow(cls))
		{
			Shelf sh_new;
			sh_new.y = shelves_end;
			sh_new.height = cls;
			sh_new.ring.len = image.width;
			shelves.push_back(std::move(sh_new));
			shelves_end += cls;
			if (on(shelves.back(), NEVER))
				return &shelves.back();
		}
		if (hot < 120 && !hot8_on)
			break;
		for (auto &s : subs)
			if (s.height == cls && on(s, hot))
				return &s;
		for (auto &s : shelves)
			if (s.height == cls && on(s, hot))
				return &s;
		for (uint32_t c : classes)
		{
			if (c <= cls)
				continue;
			for (size_t i = 0; i < subs.size(); i++)
				if (subs[i].height == c)
					if (Shelf *s = carve(subs[i], cls, sw, x, hot))
						return s;
			for (size_t i = 0; i < shelves.size(); i++)
				if (shelves[i].height == c)
					if (Shelf *s = carve(shelves[i], cls, sw, x, hot))
						return s;
		}
		// Before the next, hotter pass: rows of other classes' shelves no draw has used for as long (never at 8 frames,
		// where an eviction shows as the N64 texture until it loads again).
		if (hot >= 120 && reclaim_on)
		{
			const int s = reclaim_rows(cls, hot);
			if (s >= 0 && on(shelves[s], NEVER))
				return &shelves[s];
		}
	}
	return nullptr;
}

// Dev (N64_RDP_TEXPACK_DEBUG=1), worker: each height class's shelves and how much of their width holds replacements.
static void log_shelves()
{
	if (!debug_on || !image.width)
		return;
	static auto last = std::chrono::steady_clock::now();
	const auto now = std::chrono::steady_clock::now();
	if (now - last < std::chrono::seconds(10))
		return;
	last = now;
	std::map<uint32_t, std::pair<unsigned, uint64_t>> cls; // height -> shelves, texels of width used
	for (auto &sh : shelves)
	{
		auto &c = cls[sh.height];
		c.first++;
		for (auto &r : sh.ring.resident)
			c.second += r.second->span;
	}
	std::string line;
	char one[64];
	for (auto &c : cls)
	{
		snprintf(one, sizeof(one), "%s%u: %u x %.0f%%", line.empty() ? "" : ", ", c.first, c.second.first,
		         100.0 * double(c.second.second) / (double(c.second.first) * image.width));
		line += one;
	}
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs (debug): rows %u of %u in shelves; by height: %s; evicted unused 600 / "
	       "120 / 8 frames: %u / %u / %u; loaded again: %u; shelves made from others' rows: %u; worker ms lookup / mips / "
	       "rest %.0f / %.0f / %.0f, worst load %.1f ms; loaded at half size or less: %u; columns carved %u, %zu held now.\n",
	       shelves_end, image.height, line.c_str(),
	       evicted_by[0].load(), evicted_by[1].load(), evicted_by[2].load(), reloaded_count.load(), reclaimed_count.load(),
	       us_lookup.load() / 1000.0, us_mips.load() / 1000.0, us_write.load() / 1000.0, us_worst.load() / 1000.0,
	       halved_count.load(), carved_count.load(), carves.size());
	// Where the image's room goes (5u room line): level 0, the mip chain beside it, the 1-texel gutters, the rows a shelf
	// of the height class has over the slot, width on shelves holding nothing, and rows no shelf has yet.
	double lv0 = 0, mip = 0, gut = 0, round = 0, taller = 0, gap = 0;
	auto room = [&](const Shelf &sh) {
		uint64_t used = 0;
		for (auto &r : sh.ring.resident)
		{
			const Entry *e = r.second;
			if (e->carve)
			{
				// a column: its shelves are counted on their own; rows under its last one held nothing
				used += e->span;
				taller += double(e->span) * (sh.height % e->size);
				continue;
			}
			const double w = e->size & 0xffffu, h = e->size >> 16, span = e->span;
			lv0 += w * h;
			gut += (w + 2) * (h + 2) - w * h;
			mip += (span - (w + 2)) * (h + 2);
			(sh.height == class_for(uint32_t(h) + 2) ? round : taller) += span * (double(sh.height) - (h + 2));
			used += e->span;
		}
		gap += double(sh.ring.len - std::min<uint64_t>(used, sh.ring.len)) * sh.height;
	};
	for (auto &sh : shelves)
		room(sh);
	for (auto &sh : subs)
		if (!sh.dead)
			room(sh);
	const double all = double(image.width) * image.height, none = double(image.height - shelves_end) * image.width;
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs (debug): room: level 0 %.1f%%, mips %.1f%%, gutters %.1f%%, "
	       "height rounding %.1f%%, on taller shelves %.1f%%, free on shelves %.1f%%, no shelf %.1f%%.\n", 100 * lv0 / all,
	       100 * mip / all, 100 * gut / all, 100 * round / all, 100 * taller / all, 100 * gap / all, 100 * none / all);
}

// Worker, image path: writes the w x h replacement with its first texel at (ox, oy) and the 1-texel gutter around it
// (the texels a repeating texture has there), then flushes those rows.
static void write2d(const uint32_t *src, uint32_t w, uint32_t h, uint32_t ox, uint32_t oy)
{
	uint8_t *base = reinterpret_cast<uint8_t *>(texels);
	for (int y = -1; y <= int(h); y++)
	{
		const uint32_t *srow = src + size_t((y + int(h)) % int(h)) * w;
		uint32_t *row = reinterpret_cast<uint32_t *>(base + size_t(int(oy) + y) * image.row_pitch) + ox;
		row[-1] = srow[w - 1];
		memcpy(row, srow, size_t(w) * 4);
		row[w] = srow[0];
	}
	const size_t first = size_t(oy - 1) * image.row_pitch;
	frontend->texpack_flush(first, size_t(h + 2) * image.row_pitch);
}

// Mip levels on the image path (N64_RDP_TEXPACK_MIPS=0 turns them off): level l is max(1, w >> l) x max(1, h >> l),
// down to 1 x 1, each with its gutter (texpack_level in texture.h). Replacements at least 8 tall: level 1 right of the
// replacement at its top, levels 2 and on left to right under level 1 (queue 5u, 2026-11-29: the slot ~1.5 x w wide, was
// ~2 x w, so ~25% more fit before eviction). Shorter ones: every level left to right after the replacement.
// Each texel of a level averages the 2 x 2 below it (clamped at an odd edge), colour weighted by alpha so cut-out
// edges don't darken. Only replacements up to 2048 wide get them (the chain is about twice as wide).
static bool mips_on = true;
static uint32_t mip_levels(uint32_t w, uint32_t h)
{
	uint32_t n = 1;
	while ((w >> n) || (h >> n))
		n++;
	return n; // findMSB(max(w, h)) + 1
}
static bool mip_column(uint32_t h)
{
	return h >= 8; // level 1 and the row under it fit in the replacement's height: h/2 + 2 + h/4 <= h
}
static uint32_t mip_chain_width(uint32_t w, uint32_t h)
{
	uint32_t sw = 0;
	const uint32_t n = mip_levels(w, h);
	if (mip_column(h))
	{
		for (uint32_t l = 2; l < n; l++)
			sw += std::max(1u, w >> l) + 2;
		return w + 2 + std::max(std::max(1u, w >> 1) + 2, sw);
	}
	for (uint32_t l = 0; l < n; l++)
		sw += std::max(1u, w >> l) + 2;
	return sw;
}
static void mip_down(const std::vector<uint32_t> &src, uint32_t w, uint32_t h, std::vector<uint32_t> &dst, uint32_t &dw, uint32_t &dh)
{
	dw = std::max(1u, w >> 1);
	dh = std::max(1u, h >> 1);
	dst.resize(size_t(dw) * dh);
	for (uint32_t y = 0; y < dh; y++)
		for (uint32_t x = 0; x < dw; x++)
		{
			uint32_t r = 0, g = 0, b = 0, a = 0;
			for (uint32_t j = 0; j < 2; j++)
				for (uint32_t i = 0; i < 2; i++)
				{
					const uint32_t c = src[size_t(std::min(2 * y + j, h - 1)) * w + std::min(2 * x + i, w - 1)];
					const uint32_t ca = c >> 24;
					r += (c & 0xff) * ca;
					g += ((c >> 8) & 0xff) * ca;
					b += ((c >> 16) & 0xff) * ca;
					a += ca;
				}
			uint32_t o = 0;
			if (a)
				o = ((r + a / 2) / a) | (((g + a / 2) / a) << 8) | (((b + a / 2) / a) << 16);
			dst[size_t(y) * dw + x] = o | (((a + 2) / 4) << 24);
		}
	texpack_ghq_bleed(dst, dw, dh); // transparent texels next to visible ones get their colour (else black: dark fringes)
}

// what the renderer was last told per tile (present, offset, size, orig)
static uint32_t sent[8][4];
// textured: textured draws summed here over the 600 frames, from each frame's count (TexKeys' own count restarts every
// 60 frames while N64_RDP_TEXKEYS writes its log, which made this line's "of M" wrong).
static unsigned frames, hits, pending_draws, textured_sum;
static unsigned lod_rep; // draws whose mip tiles took a replacement (key log W line)
// Waiting for a replacement still loading (Paper Mario player report 2026-12-07, NPCs glitching: a draw whose replacement
// isn't loaded yet draws the N64 texture, so a new NPC or animation frame shows low-res frames among HD ones; GLideN64
// loads on first use and never does). N64_RDP_TEXPACK_WAIT_MS: the most a frame's draws wait in all (default 8; 0 = never,
// as before; the worker takes the newest request first, so the one waited for is usually next). Counted per 600 frames:
// frames with a draw left on the N64 texture, waits that got their replacement, waits that ran out, and the time spent
// waiting. Measured 2026-12-07 (compat/texwait1.sh, PMRHD 4.03, 4x; frames showing an N64 texture, wait 0 / 4 / 8 ms):
// Odin 3 Portal power-on 39 / 13 / 7, walking 38 / 4 / 2; Retroid Pocket 5 power-on 38 / 17 / 11, walking 30 / 6 / 3;
// same fps and stutter counts at every setting (Odin 3 Portal 59.9 fps, 1 / 0 stutters).
static int wait_budget_us = -1;
static int64_t wait_left_us;
static unsigned pending_frame, frames_pending, waits_ok, waits_out;
// The pack's index is loaded (the worker's init returned true): find() can then ask it before queueing (research idea 4,
// 2026-12-07). Before that, every new key is queued as it always was. misses_skipped counts keys never queued.
static std::atomic<bool> index_ready{false};
static std::atomic<unsigned> misses_skipped{0};
static uint64_t waited_us;

static void run()
{
	joey_name_thread("j64-texpack");
	if (!texpack_ghq_init(dir.c_str(), rom.c_str()))
	{
		log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: texture packs: no pack for '%s' in %s.\n", rom.c_str(), dir.c_str());
		now_state = 3;
	}
	else
	{
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: '%s' from %s.\n", rom.c_str(), dir.c_str());
		index_ready.store(true, std::memory_order_release);
		now_state = 2;
	}
	std::vector<uint32_t> img;
	for (;;)
	{
		std::pair<Key, Entry *> job;
		{
			std::unique_lock<std::mutex> l(lock);
			wake.wait(l, [] { return stopping || !queue.empty(); });
			if (stopping)
				return;
			job = queue.back(); // newest first: what is on screen now
			queue.pop_back();
		}
		if (job.second->warm && job.second->state.load() != 0)
		{
			warm_taken(job.second); // its other job (a draw's, or the warm-up's) loaded it already
			continue;
		}
		unsigned w = 0, h = 0;
		int state = 2;
		using clk = std::chrono::steady_clock;
		auto us = [](clk::time_point a, clk::time_point b) {
			return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(b - a).count());
		};
		const auto t0 = clk::now();
		auto t_mips = t0;
		uint64_t mips_us = 0;
		bool found = texpack_ghq_lookup(job.first.crc, job.first.fmt, job.first.siz, nullptr, img, w, h);
		if (!found && job.second->strong &&
		    (found = texpack_ghq_lookup(job.second->strong, job.first.fmt, job.first.siz, nullptr, img, w, h)))
			strong_hits++;
		const auto t1 = clk::now();
		if (found)
		{
			size_t n = size_t(w) * h;
			size_t at = SIZE_MAX;
			uint32_t span = 0;
			Ring *ring = nullptr;
			bool halved = false;
			for (;;)
			{
			if (w <= 4096 && h <= 4096)
			{
				if (image.width)
				{
					const bool mips = mips_on && w <= 2048 && h <= 2048 && (w > 1 || h > 1);
					const uint32_t sw = mips ? mip_chain_width(w, h) : w + 2;
					uint32_t x = 0;
					Shelf *s = place2d(sw, h + 2, x);
					if (s)
					{
						const uint32_t ox = s->x0 + x + 1, oy = s->y + 1;
						write2d(img.data(), w, h, ox, oy);
						t_mips = clk::now();
						if (mips)
						{
							std::vector<uint32_t> cur = img, next;
							uint32_t cw = w, ch = h, lx = ox + w + 2, ly = oy;
							const bool column = mip_column(h);
							for (uint32_t l = 1, nl = mip_levels(w, h); l < nl; l++)
							{
								uint32_t nw, nh;
								mip_down(cur, cw, ch, next, nw, nh);
								write2d(next.data(), nw, nh, lx, ly);
								if (column && l == 1)
									ly = oy + nh + 2; // the rest go under level 1, from its left edge
								else
									lx += nw + 2;
								cur.swap(next);
								cw = nw;
								ch = nh;
							}
						}
						mips_us = us(t_mips, clk::now());
						job.second->mips = mips;
						at = ox | (oy << 14);
						span = sw;
						ring = &s->ring;
						ring->resident[x] = job.second;
					}
				}
				else if ((at = place(n)) != SIZE_MAX)
				{
					memcpy(texels + at, img.data(), n * 4);
					span = uint32_t(n);
					ring = &buffer_ring;
					ring->resident[uint32_t(at)] = job.second;
				}
			}
			// No room (or over 4096): half size, as its next mip level, down to 16 texels on the longer side. The draw
			// maps the replacement onto the N64 texture by their sizes, so a smaller one draws in the same place.
			if (at != SIZE_MAX || std::max(w, h) <= 16)
				break;
			std::vector<uint32_t> half;
			uint32_t hw, hh;
			mip_down(img, w, h, half, hw, hh);
			img.swap(half);
			w = hw;
			h = hh;
			n = size_t(w) * h;
			halved = true;
			}
			if (halved && at != SIZE_MAX)
				halved_count++;
			if (at == SIZE_MAX)
			{
				if (w <= 4096 && h <= 4096 && !full_logged)
					log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: texture packs: no room in the replacement buffer (%u MB) "
					       "for a %ux%u replacement: what is in use fills it; set N64_RDP_TEXPACK_MB higher.\n",
					       unsigned((capacity * 4) >> 20), w, h);
				if (w <= 4096 && h <= 4096)
				{
					// everything in the buffer is in use: try again in 2 s, when the scene may have moved on
					full_logged = true;
					job.second->retry_at.store(frame_no.load() + 120);
					state = 4;
				}
				failed_count++;
			}
			else
			{
				job.second->offset = uint32_t(at);
				job.second->size = w | (h << 16);
				job.second->span = span;
				state = 1;
				loaded_count++;
				if (job.second->was_evicted)
					reloaded_count++;
				loaded_kb += unsigned(n * 4 / 1024);
			}
		}
		// The texels are in the (coherent) buffer before a draw can see state 1, and that draw is submitted after.
		job.second->state.store(state, std::memory_order_release);
		if (!warm_path.empty())
		{
			auto wi = warm_index.find(job.first);
			if (wi == warm_index.end())
			{
				// asked for by a draw and in the pack: on the list for the next start
				if (found && warm_list.size() < warm_max)
				{
					warm_index.emplace(job.first, warm_list.size());
					warm_list.push_back({ job.first.crc, job.first.fmt, job.first.siz, uint32_t(size_t(w) * h), job.second->strong });
					warm_gone.push_back(0);
					warm_added++;
					warm_dirty++;
				}
			}
			else if (!found && !warm_gone[wi->second])
			{
				warm_gone[wi->second] = 1; // the pack doesn't have it (any more)
				warm_dirty++;
			}
			if (job.second->warm && found)
				warm_found++;
			warm_taken(job.second);
			if (warm_dirty && (warm_dirty >= 64 || std::chrono::steady_clock::now() - warm_saved_at > std::chrono::seconds(10)))
				warm_save();
		}
		{
			std::lock_guard<std::mutex> l(lock); // a waiting draw checks the state under lock: no lost wake-up
		}
		loaded_cv.notify_all();
		if (debug_on)
		{
			const uint64_t all = us(t0, clk::now()), look = us(t0, t1);
			us_lookup += look;
			us_mips += mips_us;
			us_write += all - look - mips_us;
			if (all > us_worst.load())
				us_worst.store(unsigned(all));
		}
		log_shelves();
	}
}

// A new window, with nothing drawn yet: what the textures drawn before it counted is gone.
static void count_anew()
{
	now_counts = 0;
	win_frames = win_drawn = win_from = 0;
	win_no++;
}

static void stop()
{
	if (worker.joinable())
	{
		{
			std::lock_guard<std::mutex> l(lock);
			stopping = true;
		}
		wake.notify_all();
		worker.join();
		warm_save();
	}
#ifdef JOEY64_INTERP_TRACE
	Itp::pack_ends(); // while the image is still this pack's
	shared_gone();
#endif
	stopping = false;
	index_ready.store(false);
	queue.clear();
	buffer_ring = Ring();
	shelves.clear();
	subs.clear();
	carves.clear();
	shelves_end = 0;
	entries.clear(); // offsets are into the renderer's buffer, which goes with it
	enabled = false;
	texels = nullptr;
	parked = false;
	now_state = 0;
	now_waiting = 0;
	count_anew();
}

// A pick waits (render thread, between two frames). A pack left out because it wasn't shown comes in once it is.
static bool pick_waits()
{
	return pick_asked.load(std::memory_order_acquire) != pick_done.load(std::memory_order_relaxed);
}
// The one that waits brings a pack in where the renderer has none: that one's programs are built before it is taken.
static bool pick_brings()
{
	if (!pick_waits() || frontend->has_texpack())
		return false;
	std::lock_guard<std::mutex> l(pick_lock);
	return (pick_other || parked) && pick_next.shown && !(pick_next.given && pick_next.dir.empty());
}
// Takes it in; n is its number, done with pick_finished. True: it needs a new renderer (another pack, one read again, or one
// that isn't loaded). other: the index in memory is another pack's. Else it is on or off from the next draw on.
static bool pick_take(bool &other, uint32_t &n)
{
	{
		std::lock_guard<std::mutex> l(pick_lock);
		n = pick_asked.load(std::memory_order_relaxed);
		pick = pick_next;
		other = pick_other;
		pick_other = false;
	}
	texpack_ghq_show(pick.shown);
	return other || (parked && pick.shown);
}
// The state read with this number is what came of it: after a new renderer, that one's.
static void pick_finished(uint32_t n) { pick_done.store(n, std::memory_order_release); }
// The game ends: the next one starts from its own environment. Its first ask is a new number, not one already done.
static void pick_forget()
{
	std::lock_guard<std::mutex> l(pick_lock);
	pick = pick_next = Pick();
	pick_other = false;
	pick_done.store(pick_asked.load());
	texpack_ghq_show(true);
}

// A textured draw's texture, once per window: whether it was drawn with the pack's.
static void count_draw(Entry *e, bool from_pack)
{
	if (e->win != win_no)
	{
		e->win = win_no;
		e->win_pack = false;
		win_drawn++;
	}
	if (from_pack && !e->win_pack)
	{
		e->win_pack = true;
		win_from++;
	}
}

// Whether dir holds a pack for this ROM, named as GLideNHQ looks for it (':' and '/' in the name become '-'): the
// <name>_HIRESTEXTURES.hts cache or a <name> PNG folder. Without one the switch stays off for this game, so it keeps the
// stock shaders and skips the key hashing (both cost speed, master list 35).
static bool pack_exists(const char *d, const char *romname)
{
	std::string base = std::string(d) + "/" + romname;
	for (size_t i = strlen(d) + 1; i < base.size(); i++)
		if (base[i] == ':' || base[i] == '/')
			base[i] = '-';
	struct stat st;
	if (joey_stat((base + "_HIRESTEXTURES.hts").c_str(), &st) == 0 && S_ISREG(st.st_mode))
		return true;
	return stat(base.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static void init(const char *romname)
{
	stop();
	const char *d = pick.given ? pick.dir.c_str() : getenv("N64_RDP_TEXPACK");
	if (!d || !*d || !frontend)
		return;
	if (!pick.shown)
	{
		// Turned off in this play: a renderer made since (another resolution) goes without it.
		parked = true;
		return;
	}
	if (!pack_exists(d, romname))
	{
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: no pack for '%s' in %s; off for this game.\n", romname, d);
		if (pick.given)
			now_state = 3;
		return;
	}
	size_t mb = 256;
	if (pick.given && pick.mb)
		mb = pick.mb;
	else if (const char *e = getenv("N64_RDP_TEXPACK_MB"))
		mb = strtoul(e, nullptr, 0);
	{
		const char *m = getenv("N64_RDP_TEXPACK_MIPS");
		mips_on = !(m && m[0] == '0');
		const char *f = getenv("N64_RDP_TEXPACK_FMTSTATS");
		texpack_ghq_fmtstats(f && f[0] == '1');
		const char *g = getenv("N64_RDP_TEXPACK_DEBUG");
		debug_on = g && g[0] == '1';
		const char *rc = getenv("N64_RDP_TEXPACK_RECLAIM");
		reclaim_on = !(rc && rc[0] == '0');
		const char *h8 = getenv("N64_RDP_TEXPACK_HOT8");
		hot8_on = h8 && h8[0] == '1';
		const char *cl = getenv("N64_RDP_TEXPACK_CLASSES");
		make_classes(!(cl && cl[0] == '2'));
		const char *cv = getenv("N64_RDP_TEXPACK_CARVE");
		carve_on = !(cv && cv[0] == '0');
	}
	size_t bytes = 0;
	warm_read(); // before the image: its last size pre-sizes it
	size_t last = size_t(warm_img_w) * 4 * warm_img_h;
	// Fit the warm list (2026-12-08 morning): at least what the whole list needs at the warm-up's 88% (its cost as
	// warm_queue counts it), up to the app's cap (N64_RDP_TEXPACK_MB: 512 MB on 8 GB devices, 1 GB on 12 GB). The image
	// grows only for what a scene can't fit, so a pack bigger than 256 MB (Super Smash Bros. Reloaded: ~1240 on the list,
	// 930 warmed) stayed at 256 MB and loaded the rest mid-play: 4-15 low-res frames. N64_RDP_TEXPACK_WARMFIT=0 (dev): off.
	const char *wfit = getenv("N64_RDP_TEXPACK_WARMFIT");
	if (!(wfit && wfit[0] == '0') && !warm_list.empty())
	{
		uint64_t need = 0;
		for (const WarmRec &r : warm_list)
			need += uint64_t(r.texels) * 16 / 3;
		need = need * 100 / 88;
		if (need > last)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: the warm list needs %u MB (last size %u MB).\n",
			       unsigned(need >> 20), unsigned(last >> 20));
			last = size_t(std::min<uint64_t>(need, uint64_t(mb) << 20));
		}
	}
	texels = static_cast<uint32_t *>(frontend->enable_texpack(mb << 20, bytes, &image, last));
	if (!texels)
	{
		log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: texture packs: could not make the replacement buffer.\n");
		now_state = 3;
		return;
	}
	capacity = std::min(bytes / 4, size_t(1) << 28); // texel offsets are 28 bits in the tile
	if (image.width)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: replacement image %ux%u, mip levels %s.\n", image.width,
		       image.height, mips_on ? "on" : "off");
	buffer_ring = Ring();
	buffer_ring.len = capacity;
	shelves.clear();
	subs.clear();
	carves.clear();
	shelves_end = 0;
	loaded_count = 0;
	strong_hits = 0;
	misses_skipped = 0;
	alt_mode = ALT_PROBE;
	alt_norm = alt_rice = alt_used = 0;
	alt_seen.clear();
	if (const char *a = getenv("N64_RDP_TEXPACK_ALTCRC"))
		if (a[0] == '0' || a[0] == '1')
		{
			alt_mode = a[0] == '1' ? ALT_ON : ALT_OFF;
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: Rice Video palette keys %s (N64_RDP_TEXPACK_ALTCRC).\n",
			       a[0] == '1' ? "always tried first" : "never tried");
		}
	loaded_kb = 0;
	failed_count = 0;
	evicted_count = 0;
	full_logged = false;
	memset(sent, 0, sizeof(sent));
	dir = d;
	rom = romname;
	warm_saved_at = std::chrono::steady_clock::now();
	warm_queue();
#ifdef JOEY64_INTERP_TRACE
	shared_changed();
#endif
	now_state = index_ready ? 2 : 1;
	worker = std::thread(run);
	enabled = true;
}

// The entry for a key; the first time, its strong CRC taken from in and queued for the worker.
static Entry *find(uint64_t crc, uint16_t fmt, uint16_t siz, const KeyIn &in)
{
	Key k = { crc, fmt, siz };
	auto it = entries.find(k);
	if (it != entries.end())
		return &it->second;
	Entry *e = &entries[k];
	e->key = k;
	if (in.src)
		e->strong = texpack_ghq_strong(in.src, in.width, in.height, in.size, in.bpl, in.pal);
	e->last_used.store(frame_no.load(std::memory_order_relaxed), std::memory_order_relaxed);
	if (index_ready.load(std::memory_order_acquire) && !texpack_ghq_has(crc, fmt, siz) &&
	    !(e->strong && texpack_ghq_has(e->strong, fmt, siz)))
	{
		// not in the pack: never queued, and a draw never waits for it (state 2 = none)
		e->state.store(2);
		misses_skipped.fetch_add(1, std::memory_order_relaxed);
		return e;
	}
	{
		std::lock_guard<std::mutex> l(lock);
		queue.emplace_back(k, e);
	}
	wake.notify_one();
	return e;
}

// A 4-bit texture with palette > 0 whose Rice Video key (alt) differs from GLideN64's (k, its entry e): the entry to
// use (alt_mode above). switched: this lookup found the pack keyed the Rice Video way (the caller re-picks its slots).
static Entry *alt_pick(Entry *e, const Key &k, uint64_t alt, bool &switched)
{
	if (alt_mode == ALT_OFF || !index_ready.load(std::memory_order_acquire))
		return e;
	if (alt_mode == ALT_PROBE)
	{
		if (alt_seen.size() < 65536 && alt_seen.insert(k).second)
		{
			alt_norm += texpack_ghq_has_exact(k.crc, k.fmt, k.siz) ? 1 : 0;
			alt_rice += texpack_ghq_has_exact(alt, k.fmt, k.siz) ? 1 : 0;
			if (alt_rice >= 4 && alt_rice >= 8 * alt_norm)
			{
				alt_mode = ALT_ON;
				switched = true;
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: the pack has Rice Video's palette keys (%u 4-bit textures with a "
				       "palette found by them, %u by GLideN64's): tried first from now on.\n", alt_rice, alt_norm);
			}
			else if (alt_norm >= 4 && alt_norm >= 8 * alt_rice)
			{
				alt_mode = ALT_OFF;
				alt_seen.clear();
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: the pack has GLideN64's palette keys (%u 4-bit textures with a "
				       "palette found by them, %u by Rice Video's): Rice Video's not tried.\n", alt_norm, alt_rice);
			}
		}
		if (alt_mode != ALT_ON)
			return e;
	}
	// Only the Rice Video key itself: its texture-only fallback is GLideN64's key's too (e has it), and a key the pack
	// lacks gets no entry (one whose palette keeps changing would add one a frame). No strong CRC for Rice Video keys:
	// packs keyed by it are GLideN64 dumps.
	if (!texpack_ghq_has_exact(alt, k.fmt, k.siz))
		return e;
	Entry *a = find(alt, k.fmt, k.siz, KeyIn());
	if (a->state.load() == 2)
		return e;
	if (!a->rice)
	{
		a->rice = true;
		alt_used++;
	}
	return a;
}

// Before a textured draw: the draw's tiles get their replacement (when loaded), every other tile none.
static void apply(const uint32_t *tiles, unsigned count, Entry *const *e, const uint16_t (*orig)[2], unsigned lod_top)
{
	// a grown image goes in before any draw can name its new rows (the loader publishes them only after the grow ran)
	frontend->texpack_grow_poll();
	uint32_t want[8][4] = {};
	for (unsigned t = 0; t < count; t++)
	{
		if (!e[t])
			continue;
		e[t]->last_used.store(frame_no.load(std::memory_order_relaxed)); // before reading state: see Entry
		int s = e[t]->state.load();
		if (s == 4 && int32_t(frame_no.load(std::memory_order_relaxed) - e[t]->retry_at.load(std::memory_order_relaxed)) >= 0 &&
		    e[t]->state.compare_exchange_strong(s, 0))
		{
			// evicted earlier: load it again
			{
				std::lock_guard<std::mutex> l(lock);
				queue.emplace_back(e[t]->key, e[t]);
			}
			wake.notify_one();
			s = 0;
		}
		if (s == 0 && wait_left_us > 0)
		{
			const auto t0 = std::chrono::steady_clock::now();
			{
				std::unique_lock<std::mutex> l(lock);
				loaded_cv.wait_for(l, std::chrono::microseconds(wait_left_us), [&] { return e[t]->state.load() != 0; });
			}
			const int64_t spent = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
			wait_left_us -= spent;
			waited_us += uint64_t(spent);
			s = e[t]->state.load();
			if (s == 0)
				waits_out++;
			else
				waits_ok++;
		}
		if (s == 0)
		{
			pending_draws++;
			if (e[t]->warm && !e[t]->bumped)
			{
				// its warm-up job may be far down the queue: a draw wants it now
				e[t]->bumped = true;
				{
					std::lock_guard<std::mutex> l(lock);
					queue.emplace_back(e[t]->key, e[t]);
				}
				wake.notify_one();
			}
			pending_frame++;
		}
		if (s != 1 || orig[t][0] == 0 || orig[t][1] == 0 || orig[t][0] > 1024 || orig[t][1] > 1024)
		{
			count_draw(e[t], false);
			continue;
		}
		count_draw(e[t], true);
		if (t == 0)
			hits++;
		uint32_t *w = want[tiles[t] & 7];
		w[0] = e[t]->mips ? 3 : 1;
		w[1] = e[t]->offset;
		w[2] = e[t]->size;
		w[3] = orig[t][0] | (uint32_t(orig[t][1]) << 16);
	}
	// N64 mip levels (texture LOD on): the RDP samples tile + level, up to tile + lod_top. GLideN64 keeps every level
	// past the first in texture slot 1, which is tile + 1's replacement when the pack has one (or, with no second
	// texel, draws slot 0 at every distance). Those tiles get that replacement, spread over their own N64 size, which
	// halves per level, so a far surface shows the pack's art as in GLideN64 (second pack review).
	if (lod_top)
	{
		const unsigned from = count == 2 ? 1u : 0u;
		const uint32_t *src = want[tiles[from] & 7];
		if (src[0] != 0)
		{
			for (unsigned k = from + 1; k <= lod_top && k < 8; k++)
			{
				uint32_t *w = want[(tiles[0] + k) & 7];
				const unsigned sh = k - from;
				const uint32_t ow = std::max(1u, (src[3] & 0xFFFFu) >> sh), oh = std::max(1u, (src[3] >> 16) >> sh);
				w[0] = src[0];
				w[1] = src[1];
				w[2] = src[2];
				w[3] = ow | (oh << 16);
			}
			lod_rep++;
		}
	}
	for (unsigned i = 0; i < 8; i++)
	{
		if (memcmp(want[i], sent[i], sizeof(want[i])) == 0)
			continue;
		frontend->set_tile_replace(i, want[i][0] != 0, want[i][1], want[i][2], want[i][3], (want[i][0] & 2) != 0);
		memcpy(sent[i], want[i], sizeof(want[i]));
	}
}

// Turned off: every tile back to the N64's own texture.
static void hide()
{
	for (unsigned i = 0; i < 8; i++)
	{
		if (sent[i][0])
			frontend->set_tile_replace(i, false, 0, 0, 0, false);
		memset(sent[i], 0, sizeof(sent[i]));
	}
	now_waiting = 0;
	count_anew();
}

// Dev (N64_RDP_TEXPACK_WSET=1; queue "Replacement image sized to the pack", 2026-11-29): the
// pack's working set, every 120 frames (2 s at 60): the MB of loaded replacements drawn in those 2 s, and how many
// textures were wanted in them but not in the image (evicted, no room); the peak of each goes in the 600-frame line.
// Walks every entry (render thread, which owns the map), so dev only.
static int wset_on = -1;
static unsigned wset_peak_kb, wset_peak_out, wset_last_kb, wset_last_out;

static void wset_sample()
{
	const uint32_t now = frame_no.load(std::memory_order_relaxed);
	uint64_t kb = 0;
	unsigned out = 0;
	for (auto &it : entries)
	{
		const Entry &e = it.second;
		if (e.carve || now - e.last_used.load(std::memory_order_relaxed) >= 120)
			continue;
		const int s = e.state.load(std::memory_order_relaxed);
		if (s == 1)
			kb += texels_of(&e) * 4 / 1024;
		else if (s == 4 || s == 3)
			out++;
	}
	wset_last_kb = unsigned(kb);
	wset_last_out = out;
	wset_peak_kb = std::max(wset_peak_kb, wset_last_kb);
	wset_peak_out = std::max(wset_peak_out, out);
}

static void on_frame(unsigned textured)
{
	frame_no.fetch_add(1, std::memory_order_relaxed);
	frontend->texpack_grow_poll();
	now_waiting.store(pending_frame, std::memory_order_relaxed);
	if (++win_frames >= 30)
	{
		now_counts.store(uint64_t(win_from) << 32 | uint32_t(win_drawn), std::memory_order_relaxed);
		win_frames = win_drawn = win_from = 0;
		win_no++;
	}
	textured_sum += textured;
	if (wait_budget_us < 0)
	{
		const char *wm = getenv("N64_RDP_TEXPACK_WAIT_MS");
		wait_budget_us = (wm && wm[0]) ? std::max(0, int(atof(wm) * 1000.0)) : 8000;
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: draws wait up to %d us a frame for a replacement still loading.\n",
		       wait_budget_us);
	}
	wait_left_us = wait_budget_us;
	if (pending_frame)
		frames_pending++;
	pending_frame = 0;
	if (wset_on < 0)
	{
		const char *w = getenv("N64_RDP_TEXPACK_WSET");
		wset_on = w && w[0] == '1';
	}
	if (wset_on && (frames + 1) % 120 == 0)
		wset_sample();
	if (++frames < 600)
		return;
	if (wset_on)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: working set (drawn within 2 s): now %u MB, peak %u MB; wanted but not in the image: now %u, peak %u.\n",
		       wset_last_kb >> 10, wset_peak_kb >> 10, wset_last_out, wset_peak_out);
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: %u loaded (%u by strong CRC, %u MB of textures in the %u MB image, mips and rounding not counted), %u failed, %u "
	       "evicted; %u keys in the table; last 600 frames: %u of %u textured draws replaced, %u waiting.\n", loaded_count.load(),
	       strong_hits.load(), loaded_kb.load() >> 10, unsigned((capacity * 4) >> 20), failed_count.load(), evicted_count.load(),
	       unsigned(entries.size()), hits, textured_sum, pending_draws);
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: last 600 frames: %u frames drew an N64 texture while its replacement "
	       "loaded; waits %u got it, %u ran out, %.1f ms waited in all; %u keys not in the pack never queued.\n", frames_pending,
	       waits_ok, waits_out, waited_us / 1000.0, misses_skipped.load());
	if (alt_mode != ALT_PROBE || alt_norm || alt_rice)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: Rice Video palette keys %s (4-bit textures with a palette found by "
		       "GLideN64's key %u, by Rice Video's %u); %u replacements found by Rice Video's.\n",
		       alt_mode == ALT_ON ? "on" : alt_mode == ALT_OFF ? "off" : "probing", alt_norm, alt_rice, alt_used);
	frames = hits = pending_draws = textured_sum = 0;
	frames_pending = waits_ok = waits_out = 0;
	waited_us = 0;
	if (const char *f = getenv("N64_RDP_TEXPACK_FMTSTATS"))
		if (f[0] == '1')
		{
			char line[400];
			texpack_ghq_fmtstats_line(line, sizeof(line));
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: formats: %s.\n", line);
		}
}
}

namespace TexKeys
{
static bool enabled;
static FILE *out;

// G_IM_SIZ_*, G_IM_FMT_*, LOADTYPE_*
enum { SIZ_4b = 0, SIZ_8b = 1, SIZ_16b = 2, SIZ_32b = 3 };
enum { FMT_CI = 2 };
enum { LOADTYPE_BLOCK = 0, LOADTYPE_TILE = 1 };

struct Tile
{
	uint32_t format, size, line, tmem, palette, cmt, cms, maskt, masks, originalMaskT, originalMaskS;
	uint32_t uls, ult, lrs, lrt, loadType, imageAddress;
	uint16_t loadWidth, loadHeight;
	uint32_t clamps() const { return (cms >> 1) & 1; }
	uint32_t clampt() const { return (cmt >> 1) & 1; }
};
struct LoadInfo
{
	uint8_t size, loadType;
	uint16_t uls, ult, lrs, lrt, width, height, texWidth;
	uint32_t texAddress, dxt, bytes;
};
static Tile tiles[8];
static LoadInfo loadInfo[512];
// gDP.TexFilterPalette, and the 2 bytes before it as GLideN64 has them: a palette CRC of one entry (a texture that uses
// only index 0) reads 4 bytes from 2 before its palette (RiceCRC32 starts at bytesPerLine - 4). In GLideN64 those 2 are
// the top half of gDP.changed, which GraphicsDrawer sets to 0xFFFFFFFF at start and nothing clears (its flags are all
// under 0x10000), so packs key such textures with 0xFFFF there (Paper Mario HD-NWO has 15; ours read 0x0080 from
// whatever the linker put before the array, code review 2026-12-08).
alignas(4) static uint16_t palette_mem[2 + 512] = { 0xFFFF, 0xFFFF };
static uint16_t *const palette = palette_mem + 2;
static uint32_t timg_format, timg_size, timg_width, timg_address, timg_bpl;
static uint32_t loadTileIdx;
static uint32_t textureLUT, cycleType, scissorLry;
static uint32_t textureLOD, textureDetail; // other modes: texture LOD on; 1 sharpen, 2 detail
static unsigned lod_draws;                 // textured draws with LOD on and mip levels (key log W line)
static uint32_t gspTextureTile; // gSP.texture.tile: set by LLE triangles only
static uint32_t combine_w0, combine_w1;
static bool hackMK64;
static uint8_t const *mem;
static uint32_t memSize;

// colour images drawn this frame and last (framebuffer textures)
static uint32_t color_addr, color_width, color_size;
static vector<pair<uint32_t, uint32_t>> drawn_now, drawn_prev;

// Key record: what the PC needs to look it up and to sort the misses.
struct Rec
{
	uint64_t crc;
	uint16_t fmt, siz, w, h;
	uint8_t kind, fb;
	bool operator==(const Rec &o) const
	{
		return crc == o.crc && fmt == o.fmt && siz == o.siz && w == o.w && h == o.h && kind == o.kind && fb == o.fb;
	}
};
struct RecHash
{
	size_t operator()(const Rec &r) const
	{
		return size_t(r.crc * 0x9E3779B97F4A7C15ull) ^ (size_t(r.fmt) << 1) ^ (size_t(r.siz) << 5) ^ (size_t(r.w) << 9) ^
		       (size_t(r.h) << 20) ^ (size_t(r.kind) << 40) ^ (size_t(r.fb) << 48);
	}
};
static std::unordered_map<Rec, uint32_t, RecHash> counts;
// key log only: how each key's texture was found (L lines) and why draws got no key (F lines), to compare with GLideN64
static std::unordered_map<Rec, std::string, RecHash> detail; // kind 0, fb 0
static std::unordered_map<std::string, uint32_t> fails;
static unsigned frames, draws_tex, draws_nokey, lookups, copy8; // copy8: copy-mode texrects onto an 8-bit colour image
static unsigned draws_tex_seen; // draws_tex at the last frame end, so TexPack gets each frame's count
static uint64_t frame_total;

// cached keys per texture slot until the tile/TMEM state changes (GLideN64 only re-runs update() on CHANGED_TILE /
// CHANGED_TMEM; _calcTileSizes has side effects on loadInfo, so it must not run more often than GLideN64 runs it)
static bool dirty = true;
static bool have[2];
static Rec cached[2];
static uint32_t cached_tile[2];
static TexPack::Entry *cached_entry[2]; // texture packs: the pack entry for cached[t]
static TexPack::KeyIn key_in[2];        // texture packs: what hiresKey computed cached[t] from
static uint64_t alt_crc[2];             // texture packs: cached[t]'s Rice Video key when it differs (else 0)
static uint32_t rect_key[2];            // the texrect size cached[t]'s key was taken from (rect_size; 0 none)
static uint32_t rect_used;              // calcTileSizes: the texrect size it took a 1x1 tile's size from (0 none)

// A texrect's size as calcTileSizes reads it (never 0).
static uint32_t rect_size(const uint32_t *w)
{
	const uint32_t ulx = (w[1] >> 14) & 0x3FF, uly = (w[1] >> 2) & 0x3FF, lrx = (w[0] >> 14) & 0x3FF, lry = (w[0] >> 2) & 0x3FF;
	return 0x80000000u | ((lrx - ulx + 1) & 0x7FFF) << 16 | ((lry - uly + 1) & 0xFFFF);
}

// ---- GLideNHQ TxUtil.cpp (C paths) ----
static uint32_t RiceCRC32(const uint8_t *src, int width, int height, int size, int rowStride)
{
	uint32_t crc32Ret = 0;
	const uint32_t bytesPerLine = width << size >> 1;
	int y = height - 1;
	do
	{
		uint32_t esi = 0;
		int x = int(bytesPerLine) - 4;
		do
		{
			memcpy(&esi, src + x, 4);
			esi ^= uint32_t(x);
			crc32Ret = (crc32Ret << 4) + ((crc32Ret >> 28) & 15);
			crc32Ret += esi;
			x -= 4;
		} while (x >= 0);
		esi ^= uint32_t(y);
		crc32Ret += esi;
		src += rowStride;
		--y;
	} while (y >= 0);
	return crc32Ret;
}

static uint8_t CalculateMaxCI8b(const uint8_t *src, uint32_t width, uint32_t height, uint32_t rowStride)
{
	uint8_t val = 0;
	for (uint32_t y = 0; y < height; ++y)
	{
		const uint8_t *buf = src + rowStride * y;
		for (uint32_t x = 0; x < width; ++x)
		{
			if (buf[x] > val)
				val = buf[x];
			if (val == 0xFF)
				return 0xFF;
		}
	}
	return val;
}

static uint8_t CalculateMaxCI4b(const uint8_t *src, uint32_t width, uint32_t height, uint32_t rowStride)
{
	uint8_t val = 0;
	width >>= 1;
	for (uint32_t y = 0; y < height; ++y)
	{
		const uint8_t *buf = src + rowStride * y;
		for (uint32_t x = 0; x < width; ++x)
		{
			uint8_t v1 = buf[x] >> 4, v2 = buf[x] & 0xF;
			if (v1 > val) val = v1;
			if (v2 > val) val = v2;
			if (val == 0xF)
				return 0xF;
		}
	}
	return val;
}

// alt_pal (4-bit only): *alt gets the key with the palette CRC taken from there instead (Rice Video's, TexPack alt_mode).
static uint64_t checksum64(const uint8_t *src, int width, int height, int size, int rowStride, const uint8_t *pal,
                           const uint8_t *alt_pal = nullptr, uint64_t *alt = nullptr)
{
	uint64_t crc64Ret = 0;
	if (pal)
	{
		uint32_t crc32 = 0, cimax = 0;
		switch (size & 0xff)
		{
		case 1:
			crc32 = RiceCRC32(src, width, height, 1, rowStride);
			cimax = CalculateMaxCI8b(src, width, height, rowStride);
			crc64Ret = uint64_t(RiceCRC32(pal, cimax + 1, 1, 2, 512)) << 32 | crc32;
			break;
		case 0:
			crc32 = RiceCRC32(src, width, height, 0, rowStride);
			cimax = CalculateMaxCI4b(src, width, height, rowStride);
			crc64Ret = uint64_t(RiceCRC32(pal, cimax + 1, 1, 2, 32)) << 32 | crc32;
			if (alt_pal && alt)
				*alt = uint64_t(RiceCRC32(alt_pal, cimax + 1, 1, 2, 32)) << 32 | crc32;
			break;
		}
	}
	if (!crc64Ret)
		crc64Ret = RiceCRC32(src, width, height, size, rowStride);
	return crc64Ret;
}

// ---- GLideN64 Textures.cpp ----
static const uint32_t sizeBytes[4] = { 0, 1, 2, 4 };
static uint32_t CalculateDXT(uint32_t txl2words) { return txl2words == 0 ? 1 : (2048 + txl2words - 1) / txl2words; }
static uint32_t Txl2Words(uint32_t width, uint32_t size)
{
	return size == 0 ? max(1u, width / 16) : max(1u, width * sizeBytes[size] / 8);
}
static uint32_t ReverseDXT(uint32_t val, uint32_t lrs, uint32_t width, uint32_t size)
{
	(void)lrs;
	if (val == 0x800) return 1;
	int low = 2047 / int(val);
	if (CalculateDXT(uint32_t(low)) > val) low++;
	int high = 2047 / int(val - 1);
	if (low == high) return uint32_t(low);
	for (int i = low; i <= high; i++)
		if (Txl2Words(width, size) == uint32_t(i))
			return uint32_t(i);
	return uint32_t((low + high) / 2);
}
// ImageFormat::tlp[textureLUT][size][format].maxTexels
static uint32_t maxTexels(uint32_t lut, uint32_t size, uint32_t format)
{
	if (size >= SIZ_32b) return 1024;
	if (size == SIZ_16b) return 2048;
	if (lut == 0) return size == SIZ_4b ? 8192 : 4096;
	if (format == 1) return size == SIZ_4b ? 8192 : 4096; // YUV
	return size == SIZ_4b ? 4096 : 2048;
}

struct TileSizes { uint32_t width, height, clampWidth, clampHeight, bytes; };

static void calcTileSizes(uint32_t ti, TileSizes &s, const uint32_t *rect_words)
{
	Tile &t = tiles[ti];
	Tile &lt = tiles[loadTileIdx];
	t.masks = t.originalMaskS;
	t.maskt = t.originalMaskT;
	uint32_t tileWidth = ((t.lrs - t.uls) & 0x03FF) + 1;
	uint32_t tileHeight = ((t.lrt - t.ult) & 0x03FF) + 1;
	const uint32_t tMemMask = textureLUT == 0 ? 0x1FF : 0xFF;
	LoadInfo &info = loadInfo[t.tmem & tMemMask];
	if (t.tmem == lt.tmem)
	{
		if (lt.loadWidth != 0 && lt.masks == 0)
			info.width = lt.loadWidth;
		if (lt.loadHeight != 0 && lt.maskt == 0)
		{
			info.height = lt.loadHeight;
			info.bytes = info.height * (lt.line << 3);
			if (lt.size == SIZ_32b)
				info.bytes *= 2;
		}
	}
	lt.loadWidth = lt.loadHeight = 0;
	s.bytes = info.bytes;
	rect_used = 0;
	if (tileWidth == 1 && tileHeight == 1 && cycleType == 2 && rect_words)
	{
		rect_used = rect_size(rect_words);
		// RDP.w1 / RDP.w0 of the texrect: GLideN64's w0 is the command word, w1 the second word
		const uint32_t w0 = rect_words[0], w1 = rect_words[1];
		const uint32_t ulx = (w1 >> 14) & 0x3FF, uly = (w1 >> 2) & 0x3FF;
		const uint32_t lrx = (w0 >> 14) & 0x3FF, lry = (w0 >> 2) & 0x3FF;
		tileWidth = lrx - ulx + 1;
		tileHeight = lry - uly + 1;
	}
	uint32_t width = 0, height = 0;
	if (info.loadType == LOADTYPE_TILE)
	{
		width = min<uint32_t>(info.width, info.texWidth);
		if (width == 0) width = tileWidth;
		if (info.size > t.size) width <<= info.size - t.size;
		height = info.height;
		if (height == 0) height = tileHeight;
		if (hackMK64 && (height % 2) != 0) height--;
	}
	else
	{
		const uint32_t mt = maxTexels(textureLUT, t.size, t.format);
		int tile_width = int(t.lrs - t.uls + 1);
		int tile_height = int(t.lrt - t.ult + 1);
		int mask_width = t.masks == 0 ? tile_width : (1 << t.masks);
		int mask_height = t.maskt == 0 ? tile_height : (1 << t.maskt);
		if (t.clamps())
			width = uint32_t(min(mask_width, tile_width));
		else if (uint32_t(mask_width * mask_height) <= mt)
			width = uint32_t(mask_width);
		else
			width = tileWidth;
		if (t.clampt())
			height = uint32_t(min(mask_height, tile_height));
		else if (uint32_t(mask_width * mask_height) <= mt)
			height = uint32_t(mask_height);
		else
			height = tileHeight;
	}
	s.clampWidth = (t.clamps() && cycleType != 2) ? tileWidth : width;
	s.clampHeight = (t.clampt() && cycleType != 2) ? tileHeight : height;
	s.width = (info.loadType == LOADTYPE_TILE && t.clamps() != 0 && t.masks == 0) ? s.clampWidth : width;
	s.height = (info.loadType == LOADTYPE_TILE && t.clampt() != 0 && t.maskt == 0) ? s.clampHeight : height;
}

static bool in_framebuffer(uint32_t addr)
{
	for (auto &r : drawn_now)
		if (addr >= r.first && addr < r.second) return true;
	for (auto &r : drawn_prev)
		if (addr >= r.first && addr < r.second) return true;
	return false;
}

// _loadHiresTexture's key for texture slot t (tile index ti), or false where GLideN64 computes none.
static bool hiresKey(uint32_t t, uint32_t ti, const uint32_t *rect_words, Rec &rec)
{
	const Tile &tile = tiles[ti];
	TileSizes sz;
	calcTileSizes(ti, sz, rect_words);
	rect_key[t & 1] = rect_used;
	LoadInfo &info = loadInfo[tile.tmem & 511];
	char why[200];
	alt_crc[t & 1] = 0;
	if (info.texAddress == 0)
	{
		if (out)
		{
			snprintf(why, sizeof(why), "noaddr t%u tile %u tmem %u fmt %u siz %u", t, ti, tile.tmem, tile.format, tile.size);
			fails[why]++;
		}
		return false;
	}
	int bpl, width, height;
	uint32_t addr = info.texAddress;
	if (info.loadType == LOADTYPE_TILE)
	{
		bpl = info.texWidth << info.size >> 1;
		addr += info.ult * bpl + (((info.uls << info.size) + 1) >> 1);
		width = min<int>(info.width, info.texWidth);
		if (info.size > tile.size) width <<= info.size - tile.size;
		height = info.height;
		if (hackMK64 && (height % 2) != 0) height--;
	}
	else
	{
		int tile_width = int(((tile.lrs - tile.uls) & 0x03FF) + 1);
		int tile_height = int(((tile.lrt - tile.ult) & 0x03FF) + 1);
		int mask_width = tile.masks == 0 ? tile_width : (1 << tile.masks);
		int mask_height = tile.maskt == 0 ? tile_height : (1 << tile.maskt);
		width = (tile.clamps() && tile_width <= 256) ? min(mask_width, tile_width) : mask_width;
		height = ((tile.clampt() && tile_height <= 256) || mask_height > 256) ? min(mask_height, tile_height) : mask_height;
		if (tile.size == SIZ_32b)
			bpl = int(tile.line << 4);
		else if (info.dxt == 0)
			bpl = int(tile.line << 3);
		else
		{
			uint32_t dxt = info.dxt;
			if (dxt > 1)
				dxt = ReverseDXT(dxt, info.width, sz.width, tile.size);
			bpl = int(dxt << 3);
		}
	}
	const uint8_t *pal = nullptr, *alt_pal = nullptr;
	if (tile.size < SIZ_16b && (textureLUT != 0 || tile.format == FMT_CI))
	{
		pal = reinterpret_cast<const uint8_t *>(tile.size == SIZ_8b ? palette : palette + (tile.palette << 4));
		// Rice Video's key (TexPack alt_mode): the palette CRC from entry palette << 5, as GLideN64's txHresAltCRC
		// (entry 480 at most: its 16 entries stay inside the 512)
		if (tile.size == SIZ_4b && tile.palette != 0 && (TexPack::enabled || out))
			alt_pal = reinterpret_cast<const uint8_t *>(palette + (tile.palette << 5));
	}
	// GLideN64 reads RDRAM unchecked; skip what would run past it (and degenerate sizes the CRC can't take)
	// (a line under 4 bytes still reads 4 bytes from bytesPerLine - 4, before the line, as GLideNHQ does)
	const int bytesPerLine = width << tile.size >> 1;
	const int64_t first = int64_t(addr) + min(0, bytesPerLine - 4);
	if (width <= 0 || height <= 0 || bpl < 0 || first < 0 ||
	    uint64_t(addr) + uint64_t(bpl) * uint64_t(height - 1) + uint64_t(max(bytesPerLine, 4)) > memSize)
	{
		if (out)
		{
			snprintf(why, sizeof(why), "range t%u tile %u tmem %u fmt %u siz %u addr %06x w %d h %d bpl %d lt %u", t, ti,
			         tile.tmem, tile.format, tile.size, addr, width, height, bpl, unsigned(info.loadType));
			fails[why]++;
		}
		return false;
	}
	lookups++;
	uint64_t alt = 0;
	rec.crc = checksum64(mem + addr, width, height, int(tile.size), bpl, pal, alt_pal, &alt);
	alt_crc[t & 1] = alt != rec.crc ? alt : 0;
	TexPack::KeyIn &in = key_in[t & 1];
	in.src = reinterpret_cast<const uint8_t *>(mem) + addr;
	in.pal = pal;
	in.width = width;
	in.height = height;
	in.size = int(tile.size);
	in.bpl = bpl;
	rec.fmt = uint16_t(tile.format);
	rec.siz = uint16_t(tile.size);
	rec.w = uint16_t(sz.width);
	rec.h = uint16_t(sz.height);
	rec.kind = 0;
	rec.fb = in_framebuffer(info.texAddress) ? 1 : 0;
	if (out)
	{
		Rec k = rec;
		k.fb = 0;
		if (detail.find(k) == detail.end())
		{
			const int n = snprintf(why, sizeof(why), "addr %06x w %d h %d bpl %d lt %u tile %u tmem %u pal %u uls %u ult %u lw %u lh %u tw %u lsz %u dxt %u",
			         addr, width, height, bpl, unsigned(info.loadType), ti, tile.tmem, tile.palette, info.uls, info.ult,
			         info.width, info.height, info.texWidth, unsigned(info.size), info.dxt);
			// the Rice Video key too (TexPack alt_mode); " rice" is added when a pack's replacement came by it
			if (alt_crc[t & 1] && n > 0 && size_t(n) < sizeof(why))
				snprintf(why + n, sizeof(why) - size_t(n), " alt %016llx", (unsigned long long)alt_crc[t & 1]);
			detail.emplace(k, why);
		}
	}
	(void)t;
	return true;
}

static bool uses_texel1(bool one_cycle)
{
	// color a/b/d = 2, c = 2 or 9 (TEXEL1_ALPHA); alpha a/b/c/d = 2. As GLideN64's Combiner_GetStages: 1-cycle mode
	// uses only the second cycle's equations, so TEXEL1 left in the first cycle does not make it update slot 1.
	const uint32_t w0 = combine_w0, w1 = combine_w1;
	const bool second = ((w0 >> 5) & 15) == 2 || ((w0 >> 0) & 31) == 2 || ((w0 >> 0) & 31) == 9 ||
	                    ((w1 >> 24) & 15) == 2 || ((w1 >> 21) & 7) == 2 || ((w1 >> 18) & 7) == 2 ||
	                    ((w1 >> 6) & 7) == 2 || ((w1 >> 3) & 7) == 2 || ((w1 >> 0) & 7) == 2;
	if (one_cycle || second)
		return second;
	return ((w0 >> 20) & 15) == 2 || ((w0 >> 15) & 31) == 2 || ((w0 >> 15) & 31) == 9 || ((w0 >> 12) & 7) == 2 ||
	       ((w0 >> 9) & 7) == 2 || ((w1 >> 28) & 15) == 2 || ((w1 >> 15) & 7) == 2 || ((w1 >> 12) & 7) == 2 ||
	       ((w1 >> 9) & 7) == 2;
}

static void count(const Rec &r) { counts[r]++; }

// Slot t's texture has a Rice Video key (alt_crc): the pack entry to use instead of e, its GLideN64-key entry.
static TexPack::Entry *rice_pick(uint32_t t, TexPack::Entry *e, bool &switched)
{
	TexPack::Entry *r = TexPack::alt_pick(e, TexPack::Key{ cached[t].crc, cached[t].fmt, cached[t].siz }, alt_crc[t],
	                                     switched);
	if (out && r != e)
	{
		Rec k = cached[t];
		k.fb = 0;
		auto d = detail.find(k);
		if (d != detail.end() && d->second.find(" rice") == std::string::npos)
			d->second += " rice";
	}
	return r;
}

static void draw(uint32_t tile, uint8_t kind, const uint32_t *rect_words, uint32_t levels = 0)
{
	draws_tex++;
	if (!TexPack::pick.shown && !out)
		return; // turned off: no keys, nothing loaded
	if (kind == 6 && color_size == 1)
		copy8++;
	if (textureLOD && levels)
		lod_draws++;
	const bool two = cycleType <= 1 && uses_texel1(cycleType == 0); // combiner reads TEXEL1: GLideN64 updates slot 1
	const uint32_t ti[2] = { tile, (tile + 1) & 7 };
	bool switched = false;
	for (uint32_t t = 0; t < (two ? 2u : 1u); t++)
	{
		// a 1x1 tile in copy mode takes its size from the texrect: one of another size is another texture to GLideN64,
		// which looks textures up again at every texrect (second pack review)
		if (dirty || !have[t] || cached_tile[t] != ti[t] || (rect_key[t] && rect_words && rect_size(rect_words) != rect_key[t]))
		{
			uint32_t use = ti[t];
			// update(): gSP.texture.tile == 7 && LoadBlock && same tmem -> slot 0 uses slot 1's tile
			if (t == 0 && gspTextureTile == 7 && use == loadTileIdx && tiles[loadTileIdx].loadType == LOADTYPE_BLOCK &&
			    tiles[ti[0]].tmem == tiles[ti[1]].tmem)
				use = ti[1];
			have[t] = hiresKey(t, use, rect_words, cached[t]);
			cached_tile[t] = ti[t];
			cached_entry[t] = (have[t] && TexPack::enabled && !cached[t].fb) ?
			                  TexPack::find(cached[t].crc, cached[t].fmt, cached[t].siz, key_in[t]) : nullptr;
			if (cached_entry[t] && alt_crc[t])
				cached_entry[t] = rice_pick(t, cached_entry[t], switched);
		}
		if (have[t] && out)
		{
			Rec r = cached[t];
			r.kind = uint8_t(kind | (t ? 8 : 0) | (color_size == 1 ? 16 : 0));
			count(r);
			if (textureLOD && levels) // drawn as a mipmapped texture: the key log's L line says so
			{
				Rec k = cached[t];
				k.fb = 0;
				auto d = detail.find(k);
				if (d != detail.end() && d->second.find(" lod") == std::string::npos)
					d->second += " lod";
			}
		}
		else if (t == 0 && !have[t])
			draws_nokey++;
	}
	dirty = false;
	if (switched) // the pack was just found keyed the Rice Video way: both slots pick again from their GLideN64-key entry
		for (uint32_t s = 0; s < 2; s++)
			if (have[s] && alt_crc[s] && cached_entry[s])
				cached_entry[s] = rice_pick(s, TexPack::find(cached[s].crc, cached[s].fmt, cached[s].siz, key_in[s]), switched);
	if (TexPack::enabled && TexPack::pick.shown)
	{
		TexPack::Entry *e[2] = { have[0] ? cached_entry[0] : nullptr, (two && have[1]) ? cached_entry[1] : nullptr };
		const uint16_t orig[2][2] = { { cached[0].w, cached[0].h }, { cached[1].w, cached[1].h } };
		// mip tiles past the draw's own (texture LOD): the top tile the RDP can sample. Detail mode puts level 0 in tile + 1,
		// so with no second texel nothing past tile 0 is the same texture.
		unsigned lod_top = 0;
		if (textureLOD && levels)
		{
			const bool detail = (textureDetail & 2) != 0;
			if (two || !detail)
				lod_top = std::min(levels + (detail ? 2u : 0u), 7u);
		}
		TexPack::apply(ti, two ? 2u : 1u, e, orig, lod_top);
	}
}

static void add_drawn()
{
	uint32_t stride = color_size ? (color_width << (color_size - 1)) : (color_width >> 1);
	uint32_t rows = scissorLry + 1;
	pair<uint32_t, uint32_t> r(color_addr, color_addr + rows * stride);
	for (auto &d : drawn_now)
		if (d == r) return;
	if (drawn_now.size() < 16)
		drawn_now.push_back(r);
}

static void track(RDP::Op op, const uint32_t *w)
{
	const uint32_t w0 = w[0], w1 = w[1];
	switch (op)
	{
	case RDP::Op::SetTextureImage:
		timg_format = (w0 >> 21) & 7;
		timg_size = (w0 >> 19) & 3;
		timg_width = (w0 & 0xFFF) + 1;
		timg_address = w1 & 0x00FFFFFF;
		timg_bpl = timg_width << timg_size >> 1;
		break;
	case RDP::Op::SetTile:
	{
		Tile &t = tiles[(w1 >> 24) & 7];
		t.format = (w0 >> 21) & 7;
		t.size = (w0 >> 19) & 3;
		t.line = (w0 >> 9) & 0x1FF;
		t.tmem = w0 & 0x1FF;
		t.palette = (w1 >> 20) & 15;
		t.cmt = (w1 >> 18) & 3;
		t.cms = (w1 >> 8) & 3;
		t.maskt = t.originalMaskT = (w1 >> 14) & 15;
		t.masks = t.originalMaskS = (w1 >> 4) & 15;
		if (!t.masks) t.cms |= 2;
		if (!t.maskt) t.cmt |= 2;
		dirty = true;
		break;
	}
	case RDP::Op::SetTileSize:
	{
		Tile &t = tiles[(w1 >> 24) & 7];
		t.uls = (w0 >> 14) & 0x3FF;
		t.ult = (w0 >> 2) & 0x3FF;
		t.lrs = (w1 >> 14) & 0x3FF;
		t.lrt = (w1 >> 2) & 0x3FF;
		dirty = true;
		break;
	}
	case RDP::Op::LoadTile:
	{
		const uint32_t ti = (w1 >> 24) & 7;
		Tile &t = tiles[ti];
		t.uls = (w0 >> 14) & 0x3FF;
		t.ult = (w0 >> 2) & 0x3FF;
		t.lrs = (w1 >> 14) & 0x3FF;
		t.lrt = (w1 >> 2) & 0x3FF;
		loadTileIdx = ti;
		t.loadType = LOADTYPE_TILE;
		t.imageAddress = timg_address;
		dirty = true;
		if (t.lrs < t.uls || t.lrt < t.ult)
			break;
		const uint32_t width = (t.lrs - t.uls + 1) & 0x03FF;
		const uint32_t height = (t.lrt - t.ult + 1) & 0x03FF;
		const uint32_t bpl = t.line << 3;
		LoadInfo &info = loadInfo[t.tmem];
		info.texAddress = t.imageAddress;
		info.uls = uint16_t(t.uls);
		info.ult = uint16_t(t.ult);
		info.lrs = uint16_t(t.lrs);
		info.lrt = uint16_t(t.lrt);
		info.width = uint16_t(t.masks != 0 ? min(width, 1u << t.masks) : width);
		info.height = uint16_t(t.maskt != 0 ? min(height, 1u << t.maskt) : height);
		info.texWidth = uint16_t(timg_width);
		info.size = uint8_t(timg_size);
		info.loadType = LOADTYPE_TILE;
		info.bytes = bpl * height;
		if (t.size == SIZ_32b)
			info.bytes *= 2;
		if (t.line == 0)
			break;
		if (t.masks == 0)
			t.loadWidth = max<uint16_t>(t.loadWidth, info.width);
		if (t.maskt == 0)
		{
			if (cycleType != 1 && t.tmem % t.line == 0)
				t.loadHeight = max<uint16_t>(t.loadHeight, uint16_t(info.height + t.tmem / t.line));
			else
				t.loadHeight = max<uint16_t>(t.loadHeight, info.height);
		}
		break;
	}
	case RDP::Op::LoadBlock:
	{
		const uint32_t ti = (w1 >> 24) & 7;
		const uint32_t uls = (w0 >> 12) & 0xFFF, ult = w0 & 0xFFF, lrs = (w1 >> 12) & 0xFFF, dxt = w1 & 0xFFF;
		Tile &t = tiles[ti];
		t.uls = (uls >> 2) & 0x3FF;
		t.ult = (ult >> 2) & 0x3FF;
		t.lrs = (lrs >> 2) & 0x3FF;
		t.lrt = (dxt >> 2) & 0x3FF;
		loadTileIdx = ti;
		t.loadType = LOADTYPE_BLOCK;
		t.imageAddress = timg_address;
		dirty = true;
		LoadInfo &info = loadInfo[t.tmem];
		info.texAddress = t.imageAddress;
		info.uls = uint16_t(t.uls);
		info.ult = uint16_t(t.ult);
		info.lrs = uint16_t(t.lrs);
		info.lrt = uint16_t(t.lrt);
		info.width = uint16_t(t.lrs);
		info.dxt = dxt;
		info.size = uint8_t(timg_size);
		info.loadType = LOADTYPE_BLOCK;
		const uint32_t width = (lrs - uls + 1) & 0x0FFF;
		uint32_t bytes = width << t.size >> 1;
		if ((bytes & 7) != 0)
			bytes = (bytes & ~7u) + 8;
		info.bytes = bytes;
		const uint32_t address = timg_address + ult * timg_bpl + (uls << timg_size >> 1);
		if (bytes == 0 || address + bytes > memSize)
			break;
		const uint32_t lo = t.tmem, hi = t.tmem + (bytes >> 3);
		for (uint32_t i = 0; i < ti; ++i)
			if (tiles[i].tmem >= lo && tiles[i].tmem < hi)
				loadInfo[tiles[i].tmem].loadType = LOADTYPE_BLOCK;
		break;
	}
	case RDP::Op::LoadTLut:
	{
		Tile &t = tiles[(w1 >> 24) & 7];
		t.uls = (w0 >> 14) & 0x3FF;
		t.ult = (w0 >> 2) & 0x3FF;
		t.lrs = (w1 >> 14) & 0x3FF;
		t.lrt = (w1 >> 2) & 0x3FF;
		dirty = true;
		if (t.tmem < 256)
			break;
		uint32_t count = uint16_t((t.lrs - t.uls + 1) * (t.lrt - t.ult + 1));
		const uint32_t start = t.tmem - 256;
		if (start + count > 512) count = 512 - start;
		if (uint64_t(timg_address) + count * 2 <= memSize)
			memcpy(palette + start, mem + timg_address, count * 2);
		break;
	}
	case RDP::Op::SetOtherModes:
	{
		const uint32_t ct = (w0 >> 20) & 3, lut = (w0 >> 14) & 3;
		// keys depend on the TLUT mode (palette CRC, TMEM mask, max texels) and on copy mode (clamp sizes, 1x1 texrects);
		// GLideN64 looks its textures up again on a combiner change, which these are (second pack review)
		if (lut != textureLUT || (ct == 2) != (cycleType == 2))
			dirty = true;
		cycleType = ct;
		textureLUT = lut;
		textureLOD = (w0 >> 16) & 1;
		textureDetail = (w0 >> 17) & 3;
		break;
	}
	case RDP::Op::SetCombine:
		combine_w0 = w0 & 0x00FFFFFF;
		combine_w1 = w1;
		break;
	case RDP::Op::SetScissor:
		scissorLry = (w1 & 0xFFF) >> 2;
		break;
	case RDP::Op::SetColorImage:
		color_addr = w1 & 0x00FFFFFF;
		color_size = (w0 >> 19) & 3;
		color_width = (w0 & 0x3FF) + 1;
		break;
	case RDP::Op::FillTriangle:
	case RDP::Op::ShadeTriangle:
	case RDP::Op::FillZBufferTriangle:
	case RDP::Op::ShadeZBufferTriangle:
	case RDP::Op::FillRectangle:
		add_drawn();
		break;
	case RDP::Op::TextureTriangle:
	case RDP::Op::ShadeTextureTriangle:
	case RDP::Op::TextureZBufferTriangle:
	case RDP::Op::ShadeTextureZBufferTriangle:
		add_drawn();
		gspTextureTile = (w0 >> 16) & 7;
		draw((w0 >> 16) & 7, 1, nullptr, (w0 >> 19) & 7);
		break;
	case RDP::Op::TextureRectangle:
	case RDP::Op::TextureRectangleFlip:
		add_drawn();
		draw((w1 >> 24) & 7, uint8_t(cycleType == 2 ? 6 : 2), w);
		break;
	default:
		break;
	}
}

static void on_frame()
{
	frames++;
	frame_total++;
	drawn_prev.swap(drawn_now);
	drawn_now.clear();
	if (TexPack::enabled)
		TexPack::on_frame(draws_tex - draws_tex_seen);
	draws_tex_seen = draws_tex;
	if (!out)
	{
		if (frames >= 600)
		{
			frames = draws_tex = draws_tex_seen = draws_nokey = lookups = copy8 = lod_draws = 0;
			TexPack::lod_rep = 0;
		}
		return;
	}
	if (frames < 60)
		return;
	// window line, then one line per key record: K crc fmt siz w h kind fb count
	// kind bits: 1 triangle, 2 texrect, 4 copy mode, 8 second texture (TEXEL1), 16 drawn into an 8-bit colour image
	fprintf(out, "W %llu frames %u textured %u nokey %u keys %u lookups %u copy8 %u lod %u lodrep %u\n",
	        (unsigned long long)frame_total, frames, draws_tex, draws_nokey, unsigned(counts.size()), lookups, copy8,
	        lod_draws, TexPack::lod_rep);
	for (auto &kv : counts)
		fprintf(out, "K %016llx %u %u %u %u %u %u %u\n", (unsigned long long)kv.first.crc, kv.first.fmt, kv.first.siz,
		        kv.first.w, kv.first.h, kv.first.kind, kv.first.fb, kv.second);
	// L crc fmt siz w h : <how its texture was found>; F count <why a draw got no key>
	std::unordered_map<Rec, bool, RecHash> said;
	for (auto &kv : counts)
	{
		Rec k = kv.first;
		k.kind = 0;
		k.fb = 0;
		auto d = detail.find(k);
		if (d == detail.end() || !said.emplace(k, true).second)
			continue;
		fprintf(out, "L %016llx %u %u %u %u : %s\n", (unsigned long long)k.crc, k.fmt, k.siz, k.w, k.h, d->second.c_str());
	}
	for (auto &kv : fails)
		fprintf(out, "F %u %s\n", kv.second, kv.first.c_str());
	fails.clear();
	fflush(out);
	counts.clear();
	frames = draws_tex = draws_tex_seen = draws_nokey = lookups = copy8 = lod_draws = 0;
	TexPack::lod_rep = 0;
}

static void init(const uint8_t *rdram, uint32_t size)
{
	enabled = false;
	dirty = true;
	have[0] = have[1] = false;
	cached_entry[0] = cached_entry[1] = nullptr;
	const char *path = getenv("N64_RDP_TEXKEYS");
	if (path && *path && !out)
	{
		out = fopen(path, "w");
		if (!out)
			log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: texture keys: can't open %s.\n", path);
	}
	mem = g_rdram_alias ? static_cast<const uint8_t *>(g_rdram_alias) : rdram;
	memSize = size;
	// GLideN64's hack_MK64 (RSP.cpp: ROM name "MARIOKART64"); header bytes may be word-swapped
	char a[21] = {}, b[21] = {};
	const uint8_t *hdr = GET_GFX_INFO(HEADER);
	for (int i = 0; i < 20 && hdr; i++)
	{
		a[i] = char(hdr[0x20 + i]);
		b[i] = char(hdr[(0x20 + i) ^ 3]);
	}
	hackMK64 = strstr(a, "MARIOKART64") || strstr(b, "MARIOKART64");
	// GLideN64's RSP.romname: the header name (b, byte order as RSP.cpp reads it) without trailing spaces
	char romname[21];
	memcpy(romname, b, sizeof(romname));
	for (int i = int(strlen(romname)) - 1; i >= 0 && romname[i] == ' '; i--)
		romname[i] = 0;
	// As the app files packs (RomHeader.packName): ':' and '/' become '-'. A '/' can't be in a file name, so a header
	// like WCW/nWo Revenge's "WCW / nWo  REVENGE" made a path into a folder that isn't there and its pack was never found
	// (2026-11-30, a player's Starrcade Edition 2.0 report).
	for (char *c = romname; *c; c++)
		if (*c == '/' || *c == ':')
			*c = '-';
	TexPack::init(romname);
	if (out)
	{
		fprintf(out, "# texkeys v1 rom '%s' mk64hack %d\n", b, hackMK64 ? 1 : 0);
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture pack keys logged to %s.\n", path);
	}
	enabled = out != nullptr || TexPack::enabled;
}

// The pack was turned on or off (TexPack::pick_take): the textures of the next draws are looked at anew.
static void pack_shown()
{
	if (!TexPack::enabled)
		return;
	dirty = true;
	have[0] = have[1] = false;
	cached_entry[0] = cached_entry[1] = nullptr;
	if (!TexPack::pick.shown)
		TexPack::hide();
#ifdef JOEY64_INTERP_TRACE
	TexPack::shared_history_gone();
#endif
}
}


/* Joey64 (run-ahead): 64-bit words of a display list received but not yet run (a command that arrived in part). */
int pending_commands()
{
	return cmd_ptr - cmd_cur;
}

// Joey64 (2026-12-21): the game's last SetScissor, as sent. Space Invaders sends it once at boot and never again, and a
// new CommandProcessor starts with an empty one, so after an upscaling change, or a state loaded into a fresh start,
// everything it drew was clipped away and the picture stood still. It is sent again to each new CommandProcessor and
// kept in savestates (since 1.11).
// A state without one (made by an older core), loaded before the game sent any: a stand-in the size of the picture,
// sent after each colour image until the game sends its own.
static uint32_t scissor_cmd[2];
static bool scissor_sent, scissor_stand_in;
// The one in effect (the stand-in too), both words in one, 0: none.
static uint64_t scissor_now;

static void note_scissor(const uint32_t *words)
{
	scissor_now = uint64_t(words[0]) << 32 | words[1];
}

// Joey64: the options for textures above 1x, for every CommandProcessor: when it is made and with each frame.
static void send_quirks(CommandProcessor &to)
{
	RDP::Quirks quirks;
	quirks.set_native_texture_lod(native_texture_lod, auto_texture_lod);
	quirks.set_native_resolution_tex_rect(native_tex_rect);
	to.set_quirks(quirks);
}

static void send_scissor(const uint32_t *words)
{
	if (!frontend)
		return;
	if (!AGuard::fwd_pending.empty())
		AGuard::flush_forwards();
	note_scissor(words);
	frontend->enqueue_command(2, words);
	if (Smart::enabled && synchronous)
	{
		cpucopy_command(words, frontend->current_timeline());
		Smart::track(RDP::Op::SetScissor, words[0], words[1]);
	}
	else if (AGuard::enabled && !synchronous)
		AGuard::track(RDP::Op::SetScissor, words[0], words[1]);
	if (Dup::enabled)
		Dup::track(RDP::Op::SetScissor, words[0], words[1]);
}

// The colour image's width; its height isn't in the command: the lines the VI shows, rounded up to a whole mode (the
// drawn picture is often a few lines taller than the shown part).
static void send_stand_in_scissor(uint32_t color_image)
{
	const uint32_t v = *GET_GFX_INFO(VI_V_START_REG), scale = *GET_GFX_INFO(VI_Y_SCALE_REG) & 0xfff;
	const uint32_t from = (v >> 16) & 0x3ff, to = v & 0x3ff;
	const uint32_t shown = to > from ? ((to - from) / 2 * scale) >> 10 : 0;
	const uint32_t lines = shown <= 240 ? 240 : shown <= 288 ? 288 : shown <= 480 ? 480 : 576;
	const uint32_t width = (color_image & 0x3ff) + 1;
	const uint32_t words[2] = { uint32_t(RDP::Op::SetScissor) << 24 | 0xc0000000u,
	                            min(width << 2, 0xfffu) << 12 | lines << 2 };
	send_scissor(words);
}

void state_scissor_save(uint32_t *words)
{
	words[0] = scissor_sent ? scissor_cmd[0] : scissor_stand_in ? 1u : 0u;
	words[1] = scissor_sent ? scissor_cmd[1] : 0u;
}

void state_scissor_load(const uint32_t *words)
{
	if (!words) // an older state: what this play has already sent stays
	{
		scissor_stand_in = !scissor_sent;
		if (scissor_stand_in && log_cb)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: the state has no scissor and the game hasn't sent one: the picture's size until it does.\n");
		return;
	}
	scissor_sent = ((words[0] >> 24) & 63) == uint32_t(RDP::Op::SetScissor);
	scissor_stand_in = !scissor_sent && words[0] == 1;
	if (scissor_sent)
	{
		scissor_cmd[0] = words[0];
		scissor_cmd[1] = words[1];
		send_scissor(scissor_cmd);
	}
}

void reset_scissor()
{
	scissor_sent = scissor_stand_in = false;
	scissor_now = 0;
}

void drop_pending_commands()
{
	cmd_ptr = 0;
	cmd_cur = 0;
}

/* Joey64 (run-ahead): keep or put back the RDP's own state with the run-ahead state (CommandProcessor::ra_state). */
// Run-ahead (2026-11-10): before the put back, the compute queue's work so far is waited for (the shown extra frame's
// VI fetch, which reads RDRAM and rewrites the upscaled samples from it). Where the GPU's RDRAM is host-mapped and there
// is no external host memory (the Thor), a page upload is a CPU memcpy straight into the GPU's RDRAM with no wait, so
// the next frame's uploads of the put-back (older) RDRAM landed under that fetch: Paper Mario at 4x showed a frame of
// the other scene about 300 times a minute (Thor: 0 with the wait, also 0 with a whole-device wait there; waiting for
// all RDP work instead, or keeping the upscaled buffers with the state, didn't do it).
// Off by default: it cost 15-20% uncapped (Thor, OoT 4x 71 -> 57 fps); the renderer orders those uploads instead
// (N64_RDP_ORDERED_UPLOAD). N64_RA_PUTBACK_WAIT: 1 at the put back, 3 at the take as well, 0 off (default).
static int ra_wait_bits()
{
	static const int b = getenv("N64_RA_PUTBACK_WAIT") ? atoi(getenv("N64_RA_PUTBACK_WAIT")) : 0;
	return b;
}
bool ra_prepare(unsigned slot)
{
	return frontend && frontend->ra_prepare(slot);
}

void ra_state(bool restore, unsigned slot)
{
	if (device && (ra_wait_bits() & (restore ? 1 : 2)))
	{
		Vulkan::Fence fence;
		device->submit_empty(Vulkan::CommandBuffer::Type::AsyncCompute, &fence);
		if (fence)
			fence->wait();
	}
	if (frontend)
		frontend->ra_state(restore, slot);
}

#ifdef JOEY64_INTERP_TRACE
// Joey64 interpolation P2 (developer only, INTERP_TRACE=1 builds, N64_INTERP=1; design in armlet's hle/interp_gen.c): a second
// CommandProcessor with RDRAM of its own draws the generated frames; it is shown on the VI where a new image appears, and the
// real image on the next VI. The real frontend, its RDRAM and the emulated VI are untouched.
#include "../mupen64plus-rsp-armlet/src/interp_gen.h"
#include "itp_replay.h"
#include "../mupen64plus-rsp-armlet/src/interp_cadence.h"
#include "framegen_hold.h"
#include "itp_texture.h"
extern "C" int vi_dp_held;
// Texture packs in generated pictures (itp_texture.h). The first processor's loader owns the image and every place in it;
// the second one reads the same image. Each real task's replacements are written down as its draws get them, and its
// replays get those, never a newer one: a texture still loading looks the same in the pictures between.
// How long a place stays: the loader takes out nothing drawn in the last 120 frames, and a replay whose replacements were
// drawn over MAX_AGE frames ago isn't made. While one is in work on the GPU, whatever its replacements' frame, the loader
// leaves everything drawn since then alone (TexPack::held). The two meet as in Dekker's algorithm: a replay stores its
// frame, then reads the frame counter; the loader reads the counter, then the stored frame.
namespace ItpPack
{
static const uint32_t MAX_AGE = 60;
static std::mutex mtx;                         // all below but state and filling
static Vulkan::LinearHostImageHandle image;
static Vulkan::BufferHandle texels;
static unsigned pack, serial;                  // pack: one TexPack::init to its stop, 0 none; serial: every image
static std::shared_ptr<ItpTexTask> tasks[32];
static ItpTexHolds holds;
static ItpTexState state;                      // emulation thread, as filling: the game's own texture commands so far
static std::shared_ptr<ItpTexTask> filling, spare;
static std::atomic<unsigned> st_found{0}, st_moved{0}, st_older{0}, st_missing{0}, st_refused{0};

static void command(unsigned op, const uint32_t *w)
{
	if (!itp_textured(op))
		state.command(op, w);
	else if (filling)
		filling->add(state.key(op, w), state.draw(filling->start.commands), TexPack::sent);
}
static void hold_changed() { TexPack::held_from.store(holds.oldest()); }

// The second processor, from the thread that holds Itp::mtx: the image as it is now. have: what it has. False: another pack's.
static bool adopt_locked(CommandProcessor &cp, ItpTexShare &have)
{
	bool give;
	const bool ok = have.take(pack, serial, give);
	if (give)
		cp.share_texpack(image, texels);
	return ok;
}
static void adopt(CommandProcessor &cp, ItpTexShare &have)
{
	std::lock_guard<std::mutex> l(mtx);
	adopt_locked(cp, have);
}
// The second processor is gone, and its GPU work with it.
static void forget()
{
	std::lock_guard<std::mutex> l(mtx);
	holds.list.clear();
	hold_changed();
}
static void release(const CommandProcessor *cp)
{
	if (!TexPack::held_from.load(std::memory_order_relaxed))
		return;
	std::lock_guard<std::mutex> l(mtx);
	holds.release([cp](uint64_t v) { return !cp || cp->timeline_reached(v); });
	hold_changed();
}

// One replay's replacements, held from open to the GPU's end of the timeline value given to close.
struct Use
{
	ItpTexReplay replay;
	ItpWant now = {};
	bool on = false;

	// False: there is a pack and this picture's replacements aren't known or may be gone: it can't be drawn.
	// The image goes to the second processor under the same lock, so these places and the image are one pack's.
	bool open(uint64_t first, uint64_t last, CommandProcessor &cp, ItpTexShare &have, ItpWant &sent)
	{
		std::lock_guard<std::mutex> l(mtx);
		if (!pack)
			return !have.pack || refuse();
		const uint32_t limit = TexPack::hot8_on ? 4 : MAX_AGE;
		if (!replay.gather(tasks, first, last, pack, TexPack::frame_no.load(), limit / 2))
			return refuse();
		holds.list.push_back({ replay.frame, UINT64_MAX });
		hold_changed();
		if (TexPack::frame_no.load() - replay.frame > limit || !adopt_locked(cp, have))
		{
			holds.list.pop_back();
			hold_changed();
			return refuse();
		}
		replay.begin();
		return on = true;
	}
	void command(CommandProcessor &cp, ItpWant &sent, const uint32_t *w)
	{
		if (replay.command(w[0] >> 24 & 63, w, now))
			send(cp, sent);
	}
	void send(CommandProcessor &cp, ItpWant &sent)
	{
		for (unsigned i = 0; i < 8; i++)
			if (memcmp(now[i], sent[i], sizeof(now[i])))
			{
				cp.set_tile_replace(i, now[i][0] != 0, now[i][1], now[i][2], now[i][3], (now[i][0] & 2) != 0);
				memcpy(sent[i], now[i], sizeof(now[i]));
			}
	}
	void close(uint64_t timeline)
	{
		if (!on)
			return;
		st_found += replay.found;
		st_moved += replay.moved;
		st_older += replay.from_older;
		st_missing += replay.missing;
		std::lock_guard<std::mutex> l(mtx);
		for (auto &h : holds.list)
			if (h.value == UINT64_MAX)
				h.value = timeline;         // one at a time: Itp::mtx is held from open to close
	}

private:
	bool refuse()
	{
		st_refused++;
		return false;
	}
};
}
static void TexPack::shared_changed()
{
	std::lock_guard<std::mutex> l(ItpPack::mtx);
	static unsigned packs;
	if (!ItpPack::pack)
		ItpPack::pack = ++packs;
	frontend->get_texpack(ItpPack::image, ItpPack::texels);
	ItpPack::serial++;
}
static void TexPack::shared_gone()
{
	std::lock_guard<std::mutex> l(ItpPack::mtx);
	ItpPack::pack = 0;
	ItpPack::image.reset();
	ItpPack::texels.reset();
	for (auto &t : ItpPack::tasks) t.reset();
	ItpPack::filling.reset();
}
// On or off: a picture between two real ones takes no replacements from before the change.
static void TexPack::shared_history_gone()
{
	std::lock_guard<std::mutex> l(ItpPack::mtx);
	for (auto &t : ItpPack::tasks) t.reset();
	ItpPack::filling.reset();
}
// interp_gen.c, around a recorded task on the emulation thread. gen: its history. seq 0: it is no part of a picture.
extern "C" void itp_tex_begin(unsigned gen)
{
	using namespace ItpPack;
	filling.reset();
	if (!TexPack::enabled)
		return;
	{
		std::lock_guard<std::mutex> l(mtx);
		if (!spare || spare.use_count() > 1) // a replay still reads it
			spare.reset(new ItpTexTask);
		state.rice = TexPack::alt_mode == TexPack::ALT_ON;
		spare->begin(state, TexPack::frame_no.load(), pack, gen);
	}
	filling = std::move(spare);
}
extern "C" void itp_tex_end(uint64_t seq)
{
	using namespace ItpPack;
	if (!filling)
		return;
	std::shared_ptr<ItpTexTask> done = std::move(filling);
	filling.reset();
	if (seq)
	{
		done->seq = seq;
		done->end(state);
		std::lock_guard<std::mutex> l(mtx);
		done.swap(tasks[seq % 32]);
	}
	spare = std::move(done); // its memory for the next one
}
namespace Itp
{
// The thread driving the second processor (the emulation thread at a scanout or a rebuild, the worker at a submit)
// records on Granite thread index 2 while it holds mtx: index 0 is the main ring's and the emulation thread's own.
struct ThreadIndex2
{
	ThreadIndex2() { Util::register_thread_index(2); }
	~ThreadIndex2() { Util::register_thread_index(0); }
};
static std::mutex mtx;                        // the second processor: the worker's submit and the present's scanout
// Dev, N64_P2_WAIT_US=<us>: how long a refresh may wait for a replay (decide, Ahead::point). The worker holds the lock while it hands one
// over, 1 ms and more, and a refresh in that moment lost its picture (Pokemon Snap 45%, Cruis'n USA 18% on the Odin 2 Portal), so the
// wait covers the lock too. True with the lock taken; left: what is left of the wait.
static bool lock_in_time(std::unique_lock<std::mutex> &lk, int &left)
{
	const auto t0 = std::chrono::steady_clock::now();
	const int all = left;
	while (!lk.try_lock())
	{
		if (left <= 0) return false;
		std::this_thread::sleep_for(std::chrono::microseconds(100));
		left = all - int(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
	}
	return true;
}
static int wait_budget()
{
	static const int us = getenv("N64_P2_WAIT_US") ? atoi(getenv("N64_P2_WAIT_US")) : 0;
	return us;
}
static unique_ptr<CommandProcessor> cp;
static uint8_t *mem;                          // its RDRAM (host memory, imported where the GPU allows)
static unsigned cp_upscale;
static uint64_t last_tl;
static ItpTexShare cp_pack;                    // the pack's image it reads
static ItpWant cp_tiles;                       // the replacements it was last told
struct Drawn { uint32_t addr, width, siz; uint64_t seq; bool batched; };
static Drawn drawn[8];                        // colour images the generated frames drew, by the real task they stand for
static itp_stream pending[5];
// A producer may finish another frame between two VIs of the one being
// displayed. Keep its texture data off the active processor until selection.
struct ReplayBatch {
	itp_stream points[5]{};
	unsigned count = 0, block_count = 0;
	unsigned ready = 0;                     // the points replayed so far (no-hold: they come one by one)
	uint64_t seq = 0;
	uint32_t cimgs[8]{};
	unsigned ncimg = 0;
	struct Block { uint32_t index; uint8_t bytes[64]; };
	std::unique_ptr<Block[]> blocks;
	void release()
	{
		for (auto &p : points) { free(p.data); p = {}; }
		blocks.reset();
		count = block_count = ready = 0;
		seq = 0;
	}
};
static ReplayBatch batches[4];
// Private pilot. The worker owns this lease exclusively while copying.
static std::unique_ptr<ReplayBatch::Block[]> copy_spare;
static uint64_t copy_epoch;
static void retire_spare()
{
	++copy_epoch;
	copy_spare.reset();
}
static unsigned next_batch;
static std::atomic<unsigned> st_queued{0}, st_taken{0}, st_missed{0};
static unsigned pending_count, pending_index;   // the points replayed so far; the next one not shown yet
static unsigned pending_due, pending_total;     // the point the next slot is for; how many there will be
static int hold_wait_us;                        // what is left of this refresh's wait for them
static uint64_t pending_seq;
static uint64_t selected_seq;
static uint32_t selected_addr;
static bool selected_batch;
static bool next_point;
static bool force_next;
using StagePair = void (*)(const retro_vulkan_image *, unsigned);
static void drop_points(bool keep_shown = false);
static void drop_made();
// Query the features actually enabled by Granite, never infer from the GPU name.
extern "C" __attribute__((visibility("default"))) int joey64_ls_features(VkDevice logical, int fp16)
{
	if (!device || !context || context->get_device() != logical) return 0;
	const auto &f = device->get_device_features();
	return f.pdf2 && f.pdf2->features.shaderStorageImageWriteWithoutFormat &&
	       f.pdf2->features.shaderStorageImageExtendedFormats && f.vk12_features.vulkanMemoryModel &&
	       f.vk12_features.vulkanMemoryModelDeviceScope && (!fp16 || f.vk12_features.shaderFloat16);
}
static StagePair stage_pair;
static bool double_refresh;
static Vulkan::ImageHandle second_images[8];
static unsigned second_cursor;
// Pictures since the real ones began to wait for the generated ones at 120 Hz in a game whose pictures stay up two refreshes or more; 0: they don't.
static unsigned waiting;
// Returns the rate for the app to use: 60 of 120 once the real pictures wait. They then wait one VI (17 ms) in a 30 fps game, not one and a half
// (25 ms). A game at the screen's own rate would get nothing at 60 and stays. Dev N64_P2_HOLD_60=0: 120 there too.
extern "C" __attribute__((visibility("default"))) unsigned joey64_interp_pair(unsigned hz, StagePair stage)
{
	static const bool drop = !getenv("N64_P2_HOLD_60") || *getenv("N64_P2_HOLD_60") != '0';
	if (hz == 120 && drop && waiting >= 64) hz = 60;
	stage_pair = stage;
	if (itp_started() && itp_on != (hz != 0))
	{
		// hz 0: the app stops interpolation in a game it cannot fill. Nothing made before comes on screen after.
		itp_pause(hz == 0);
		drop_made();
	}
	const bool enable = hz == 120 && stage;
	if (enable != double_refresh)
	{
		double_refresh = enable;
		itp_set_points(enable ? 0 : 1);
		itp_reset("presentation rate");
		force_next = false;
		waiting = 0;
	}
	return hz;
}
static uint64_t gpu_base;
static unsigned gpu_samples;
static unsigned busy_cap = 5;                  // generated pictures an interval the GPU keeps up with
static bool gpu_full;                          // it was lowered in this game: what isn't filled may be the device's doing, not the game's
extern "C" __attribute__((visibility("default"))) int joey64_interp_gpu_full(void) { return gpu_full; }
static void plan_interval(unsigned held)
{
	static const bool multi = getenv("N64_INTERP_TARGET") && !strcmp(getenv("N64_INTERP_TARGET"), "60");
	if (!multi && !double_refresh) return;
	// GPU time per picture says little: an idle GPU runs at a third of its clock, and the same picture then takes three times as
	// long. What counts is whether it is busy all the time although its governor has had a second to raise the clock.
	static std::chrono::steady_clock::time_point window, retry;
	static unsigned hot, last_busy, peak;
	unsigned wanted = held && held <= 3 ? held * (double_refresh ? 2 : 1) - 1 : 0;
	// A game between 30 and 60 fps (GoldenEye, 48) mixes pictures of one refresh and of two. Which kind the next one is shows too
	// late for its replay, so it gets one point as long as one of the last eight was up for longer.
	static uint8_t longer;
	longer = uint8_t(longer << 1 | (held > 1 && held <= 3));
	if (!wanted && held && longer && itp_nohold()) wanted = 1;
	if (++gpu_samples >= 8)
	{
		const auto now = std::chrono::steady_clock::now();
		const uint64_t total = RDP::joey_gpu_total_ns.load(std::memory_order_relaxed);
		const uint64_t wall = std::chrono::duration_cast<std::chrono::nanoseconds>(now - window).count();
		if (gpu_base && total > gpu_base && wall < 2000000000ull)
		{
			last_busy = unsigned((total - gpu_base) * 100 / wall);
			peak = std::max(peak, last_busy);
			hot = last_busy > 92 ? hot + 1 : 0;
			if (hot >= 4 && std::min(busy_cap, wanted))
			{
				busy_cap = std::min(busy_cap, wanted) - 1;
				gpu_full = true;
				hot = 0;
				retry = now + std::chrono::seconds(5);
			}
			else if (busy_cap < wanted && last_busy < 70 && now >= retry)
			{
				busy_cap++;
				retry = now + std::chrono::seconds(2);
			}
		}
		gpu_base = total;
		window = now;
		gpu_samples = 0;
	}
	unsigned points = std::min(wanted, busy_cap);
	// The held display needs an integral number of real + intermediate pairs at 120 Hz.
	if (double_refresh && !itp_nohold() && points && !(points & 1)) --points;
	static const bool diagnose = getenv("N64_INTERP_CONTROL") != nullptr;
	if (diagnose)
	{
		static unsigned intervals, sum_wanted, sum_points;
		sum_wanted += wanted;
		sum_points += points;
		if (++intervals == 200)
		{
			char line[200];
			snprintf(line, sizeof(line), "interp: budget 200 intervals wanted=%u allowed=%u cap=%u gpu busy last %u%% peak %u%%",
			         sum_wanted, sum_points, busy_cap, last_busy, peak);
			itp_note_stat(line);
			intervals = sum_wanted = sum_points = peak = 0;
		}
	}
	itp_set_points(points);
}
static bool enqueue_point(const itp_stream &point);
static uint32_t last_origin;
static unsigned run_now, run_prev;
static bool create_failed;                     // not supported here: no generated frames, no retry every refresh
static bool unavailable() { return create_failed; }
static unsigned st_vis, st_new, st_shown, st_forced, st_late, st_short, st_busy, st_repeat;
namespace Ahead
{
static std::atomic<bool> audio_low{false};
static std::condition_variable queued_cv;      // a batch was queued
static unsigned st_held_us, st_held_n;
}

// The emulation thread owns the job. While it runs, cp stays empty, so
// submissions cannot use the second processor's RDRAM or thread index.
static struct
{
	pthread_t thread;
	bool running = false;
	std::atomic<bool> done{false};
	CommandProcessorFlags flags;
	unique_ptr<CommandProcessor> result;
	unsigned frames;
} rebuild;

static void *build_second(void *)
{
	joey_name_thread("j64-rdp-second");
	ThreadIndex2 ti;
	joey_ring_thread_index = 1;
	rebuild.result.reset(new CommandProcessor(*device, mem, 0, 8u << 20, 4u << 20, rebuild.flags));
	joey_ring_thread_index = 0;
	rebuild.done.store(true, std::memory_order_release);
	return nullptr;
}

// Attach the current options and texture pack only on the emulation thread,
// just before the interpolation worker can see the processor.
static void attach(bool held_real)
{
	if (!cp->device_is_supported())
	{
		cp.reset();
		create_failed = true;
		log_cb(RETRO_LOG_WARN, "interp: the second parallel-RDP is not supported: no generated frames.\n");
		return;
	}
	send_quirks(*cp);
	cp_pack = {};
	memset(cp_tiles, 0, sizeof(cp_tiles));
	ItpPack::adopt(*cp, cp_pack);
	cp_upscale = active_upscaling;
	last_tl = 0;
	memset(drawn, 0, sizeof(drawn));
	for (auto &b : batches) b.release();
	pending_count = pending_index = pending_due = pending_total = 0;
	pending_seq = 0;
	log_cb(RETRO_LOG_INFO, "interp: second parallel-RDP made (%s)%s.\n", upscale_name(active_upscaling).c_str(),
	       held_real ? ", the real picture still to be shown dropped" : "");
}

static void finish_rebuild(bool closing)
{
	if (!rebuild.running)
		return;
	if (!closing && !rebuild.done.load(std::memory_order_acquire))
	{
		++rebuild.frames;
		return;
	}
	pthread_join(rebuild.thread, nullptr);
	rebuild.running = false;
	std::lock_guard<std::mutex> lk(mtx);
	ThreadIndex2 ti;
	if (closing)
	{
		rebuild.result.reset();
		return;
	}
	cp = std::move(rebuild.result);
	attach(false);
	log_cb(RETRO_LOG_INFO, "interp: %u refreshes on the game's pictures while rebuilding.\n", rebuild.frames);
}

static void create(bool replacing)
{
	ItpPack::forget();
	// A real picture still to be shown after a generated one was drawn by the renderer before (a new resolution, with no texture
	// pack for pack_ends to see): the new one has it at native size only. The generated picture stays until the game's next one.
	const bool held_real = force_next;
	force_next = next_point = false;
	CommandProcessorFlags flags = upscale_flags(active_upscaling) | COMMAND_PROCESSOR_FLAG_SECOND_BIT;
	if (active_upscaling > 1 && super_sampled_read_back)
		flags |= COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_READ_BACK_BIT;
	if (super_sampled_dither)
		flags |= COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_DITHER_BIT;
	if (!mem)
	{
		void *p = nullptr;
		if (posix_memalign(&p, 65536, 8u << 20) != 0)
		{
			create_failed = true;
			return;
		}
		memset(p, 0, 8u << 20);
		mem = static_cast<uint8_t *>(p);
	}
	static const bool async = !getenv("N64_P2_REBUILD") || *getenv("N64_P2_REBUILD") != '0';
	if (replacing && async)
	{
		rebuild.flags = flags;
		rebuild.frames = 1;
		rebuild.done.store(false, std::memory_order_relaxed);
		if (pthread_create(&rebuild.thread, nullptr, build_second, nullptr) == 0)
		{
			rebuild.running = true;
			return;
		}
	}
	joey_ring_thread_index = 1;
	cp.reset(new CommandProcessor(*device, mem, 0, 8u << 20, 4u << 20, flags));
	joey_ring_thread_index = 0;
	attach(held_real);
}

static void log_stats()
{
	if (st_queued.load())
		log_cb(RETRO_LOG_INFO, "interp: batches queued %u selected %u displaced %u\n",
		       st_queued.exchange(0), st_taken.exchange(0), st_missed.exchange(0));
	char line[300];
	snprintf(line, sizeof(line), "interp: present, last %u VIs: %u new images; generated shown %u, real shown a VI later %u; "
	         "not ready %u, image shown under 2 VIs before %u, processor busy %u, repeats %u; engine=P2 full-rate bypass=%u",
	         st_vis, st_new, st_shown, st_forced, st_late, st_short, st_busy, st_repeat, st_short);
	itp_note_stat(line);
	if (Ahead::st_held_n)
	{
		snprintf(line, sizeof(line), "interp: waited for a replay %u times, %.2f ms each", Ahead::st_held_n, Ahead::st_held_us / 1e3 / Ahead::st_held_n);
		itp_note_stat(line);
		Ahead::st_held_us = Ahead::st_held_n = 0;
	}
	if (TexPack::enabled)
	{
		snprintf(line, sizeof(line), "interp: texture pack: replacements as the real picture's %u (%u from another place), as the one's before %u, not known %u; pictures refused %u",
		         ItpPack::st_found.exchange(0), ItpPack::st_moved.exchange(0), ItpPack::st_older.exchange(0), ItpPack::st_missing.exchange(0), ItpPack::st_refused.exchange(0));
		itp_note_stat(line);
	}
	st_vis = st_new = st_shown = st_forced = st_late = st_short = st_busy = st_repeat = 0;
}

// No-hold display (N64_INTERP_NOHOLD=1). A game finishes a picture before it swaps to it, so the pictures between the one
// on screen and the next are shown before that swap, and the real one goes out on its own VI, never later than without
// interpolation. A batch belongs here only when its real task directly follows the one on screen.
namespace Ahead
{
static uint32_t shown_addr;                    // the buffer on screen, and the real task that drew it
static uint64_t shown_seq;
static uint32_t displays[4];                   // buffers that have been on screen: which of a task's targets is the picture
static unsigned next_display;
static int last_point = -1;                    // of the batch now on the second processor
static uint64_t loaded_seq;
static ReplayBatch active;
static uint32_t active_addr;
static unsigned slots;                         // refreshes from the picture on screen to the next, as the last interval held
// One bit per picture for the last eight intervals. Only adjust predictions
// while both one-VI and two-VI pictures occur at twice the VI rate.
static uint8_t recent_short, recent_double;
static bool mixed_cadence()
{
	return double_refresh && recent_short && recent_double;
}
static bool moved;                             // the VI's origin moved this refresh, by a line for the next field when interlaced
static CpuDrawing cpu;                         // into the picture on screen, since it was shown
static unsigned st_pic, st_ahead, st_none, st_locked, st_unready, st_wait_n;
static uint64_t st_wait;

// Interlaced: a scanout draws one field's lines and takes the others from the scanout before it, which can lend a line only
// once (vi_blend_fields.frag). Pictures between the game's own come at other times than the fields do: the same field twice
// in a row left every second line black (South Park at 120), and one field each of two pictures is a comb. So a picture is
// scanned out twice, the other field first. Each field's registers as the game last set them. Dev N64_P2_FIELDS=0: once.
struct Field { bool known; uint32_t offset, line, v_start, y_scale; };
static Field fields[2];
static uint64_t vi_n, real_vi;                 // refreshes so far; the last one the game's own picture was scanned out on
static int real_field = -1;
static bool both_fields(const ScanoutOptions &opts)
{
	static const bool on = !getenv("N64_P2_FIELDS") || *getenv("N64_P2_FIELDS") != '0';
	return on && opts.blend_previous_frame && (*GET_GFX_INFO(VI_STATUS_REG) & 0x40) &&
	       fields[!(*GET_GFX_INFO(VI_V_CURRENT_LINE_REG) & 1)].known;
}
static void set_field(CommandProcessor &to, const Field &f, uint32_t addr)
{
	to.set_vi_register(VIRegister::Origin, addr + f.offset);
	to.set_vi_register(VIRegister::VCurrentLine, f.line);
	to.set_vi_register(VIRegister::VStart, f.v_start);
	to.set_vi_register(VIRegister::YScale, f.y_scale);
}

static bool load()                             // mtx held
{
	// A picture can span several tasks. Follow the exact pair the worker blended.
	if (loaded_seq && active.points[0].previous == shown_seq) return true;
	for (auto &b : batches)
	{
		if (!b.count || b.points[0].previous != shown_seq) continue;
		uint32_t addr = 0;
		for (unsigned c = 0; c < b.ncimg; c++)
			for (uint32_t d : displays)
				if (d && d == b.cimgs[c] && d != shown_addr) addr = d;
		if (!addr) return false;
		const auto t0 = std::chrono::steady_clock::now();
		if (last_tl) cp->wait_for_timeline(last_tl);
		st_wait += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
		st_wait_n++;
		for (unsigned i = 0; i < b.block_count; ++i)
			memcpy(mem + size_t(b.blocks[i].index) * 64, b.blocks[i].bytes, 64);
		for (unsigned i = 0; i < 5; i++) std::swap(active.points[i], b.points[i]);
		active.count = b.count;
		active.ready = b.ready;
		b.count = 0;
		active_addr = addr;
		loaded_seq = b.seq;
		last_point = -1;
		++st_taken;
		return true;
	}
	return false;
}

// The picture for refresh `slot` after the one on screen, or none when there is nothing newer to show.
static Vulkan::ImageHandle point(unsigned slot, const ScanoutOptions &opts)
{
	if (!shown_seq || !slot || !cp) return {};
	std::unique_lock<std::mutex> lk(mtx, std::defer_lock);
	int wait_us = wait_budget();
	if (!lock_in_time(lk, wait_us)) { st_locked++; return {}; }
	ThreadIndex2 ti;
	// With a 60 fps code the next VI normally brings a real picture. If the
	// previous replay still owns its memory, waiting to reuse it for the spare
	// refresh can stall that real picture. Leave the batch for a longer interval.
	static const bool paired = getenv("N64_INTERP_ONLY120") && *getenv("N64_INTERP_ONLY120") == '1' &&
	                           getenv("N64_P2_THREAD") && *getenv("N64_P2_THREAD") == '1';
	if (paired && double_refresh && slots == 2 && slot == 1)
	{
		// Spend the remaining audio on the real picture if the ring is already low.
		if (audio_low.exchange(false, std::memory_order_relaxed) ||
		    (last_tl && !cp->timeline_reached(last_tl)))
			return {};
	}
	const bool pair_wait = slot == 2 && wait_us > 0 && mixed_cadence();
	std::chrono::steady_clock::time_point deadline;
	if (pair_wait) deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(wait_us);
	bool have = load();
	// Dev, N64_P2_WAIT_US=<us>: a game that finishes its picture just before a refresh (Mario Kart 64: 0-4 ms) has its first
	// generated one a moment too late for the slot after it. Wait that long at most, only while its replay is in work.
	if (!have && wait_us > 0 && itp_next_in_work(shown_seq))
	{
		const auto t0 = std::chrono::steady_clock::now();
		queued_cv.wait_for(lk, std::chrono::microseconds(wait_us), [&] { return have = load(); });
		st_held_us += unsigned(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
		st_held_n++;
	}
	if (!have)
	{
		// One spare refresh is already gone. If the next replay hasn't started, request
		// the three points of a two-VI interval, respecting the existing GPU cap.
		if (slot == 1 && slots == 2 && mixed_cadence() && !itp_in_work(shown_seq + 1))
			itp_set_points(std::min(3u, busy_cap));
		st_none++;
		return {};
	}
	// At a transition from two VIs to one, the next midpoint is already here.
	// Waiting two refreshes for it would lose it at the upcoming real swap.
	if (slot == 1 && slots == 4 && active.count == 1 && mixed_cadence())
		slots = 2;
	const unsigned per = double_refresh ? 2 : 1;
	if (last_point < 0 && slots) slots = std::max(slots, (slot / per + 1) * per); // up longer than the one before it
	// The first replay point wakes load(). If this VI can use both remaining
	// points, spend only the unused part of this same wait on their arrival.
	if (pair_wait && slots == 4 && active.count == 3 && active.ready < 3 && itp_in_work(loaded_seq))
	{
		const auto seq = loaded_seq;
		queued_cv.wait_until(lk, deadline, [&] {
			return loaded_seq != seq || active.ready == 3 || !itp_in_work(seq);
		});
		if (loaded_seq != seq || !active.count) return {};
	}
	const int due = itp_slot_point(slot, slots, active.count), i = std::min(due, int(active.ready) - 1); // the newest one replayed
	if (i < due) st_unready++;
	if (i <= last_point || itp_real_seq_for(active_addr) != loaded_seq) return {};
	if (!enqueue_point(active.points[i])) return {};
	last_point = i;
	static const VIRegister regs[] = { VIRegister::Control, VIRegister::Origin, VIRegister::Width, VIRegister::Intr,
	                                   VIRegister::VCurrentLine, VIRegister::Timing, VIRegister::VSync, VIRegister::HSync,
	                                   VIRegister::Leap, VIRegister::HStart, VIRegister::VStart, VIRegister::VBurst,
	                                   VIRegister::XScale, VIRegister::YScale };
	const uint32_t origin = (*GET_GFX_INFO(VI_ORIGIN_REG) & 0xffffff) - shown_addr + active_addr;
	const uint32_t vals[] = { *GET_GFX_INFO(VI_STATUS_REG), origin, *GET_GFX_INFO(VI_WIDTH_REG),
	                          *GET_GFX_INFO(VI_INTR_REG), *GET_GFX_INFO(VI_V_CURRENT_LINE_REG), *GET_GFX_INFO(VI_V_BURST_REG),
	                          *GET_GFX_INFO(VI_V_SYNC_REG), *GET_GFX_INFO(VI_H_SYNC_REG), *GET_GFX_INFO(VI_LEAP_REG),
	                          *GET_GFX_INFO(VI_H_START_REG), *GET_GFX_INFO(VI_V_START_REG), *GET_GFX_INFO(VI_V_BURST_REG),
	                          *GET_GFX_INFO(VI_X_SCALE_REG), *GET_GFX_INFO(VI_Y_SCALE_REG) };
	for (unsigned k = 0; k < sizeof(vals) / sizeof(vals[0]); k++)
		cp->set_vi_register(regs[k], vals[k]);
	if (both_fields(opts))
	{
		const unsigned field = *GET_GFX_INFO(VI_V_CURRENT_LINE_REG) & 1;
		set_field(*cp, fields[!field], active_addr);
		cp->scanout(opts);
		set_field(*cp, fields[field], active_addr);
	}
	auto image = cp->scanout(opts);
	last_tl = cp->signal_timeline();
	if (image) { st_shown++; st_ahead++; }
	return image;
}

// Each VI: a new real picture restarts the slots. True: a picture is due from the game itself.
static bool tick()
{
	const uint32_t origin = *GET_GFX_INFO(VI_ORIGIN_REG) & 0xffffff;
	uint32_t addr = 0;
	const uint64_t seq = itp_real_at(origin, &addr);
	bool fresh = seq != shown_seq || (seq && addr != shown_addr) || (!seq && origin != last_origin);
	if (vi_dp_held && origin == last_origin) fresh = false; // a later picture went into the buffer on screen early
	moved = origin != last_origin;
	last_origin = origin;
	++st_vis;
	if (fresh)
	{
		run_prev = run_now;
		plan_interval(run_prev);
		run_now = 1;
		recent_short = uint8_t((recent_short << 1) | (run_prev == 1));
		recent_double = uint8_t((recent_double << 1) | (run_prev == 2));
		slots = run_prev <= 3 ? run_prev * (double_refresh ? 2 : 1) : 0;
		shown_addr = addr;
		shown_seq = seq;
		last_point = -1;
		st_new++; st_pic++;
		bool known = false;
		for (uint32_t d : displays) known |= d == addr;
		if (addr && !known) displays[next_display++ % 4] = addr;
	}
	else
		run_now++;
	++vi_n;
	if (*GET_GFX_INFO(VI_STATUS_REG) & 0x40)
	{
		const uint32_t line = *GET_GFX_INFO(VI_V_CURRENT_LINE_REG);
		// No picture of ours at this address: nothing to count the offset from.
		fields[line & 1] = { addr != 0, origin - addr, line, *GET_GFX_INFO(VI_V_START_REG), *GET_GFX_INFO(VI_Y_SCALE_REG) };
	}
	else
		fields[0].known = fields[1].known = false;
	if (st_vis >= 600)
	{
		char line[320];
		snprintf(line, sizeof(line), "interp: nohold, last %u VIs: %u new images, %u generated ahead, no batch %u, locked %u, not replayed yet %u, waited %.2f ms x%u, "
		         "GPU wait %.2f ms x%u, slots %u", st_vis, st_pic, st_ahead, st_none, st_locked, st_unready, st_held_n ? st_held_us / 1e3 / st_held_n : 0.0, st_held_n,
		         st_wait_n ? st_wait / 1e6 / st_wait_n : 0.0, st_wait_n, slots);
		itp_note_stat(line);
		st_pic = st_ahead = st_none = st_locked = st_unready = st_wait_n = st_held_us = st_held_n = 0;
		st_wait = 0;
		log_stats();
	}
	return fresh;
}

// The game's own picture. Both fields unless the other one was scanned out on the refresh before.
static Vulkan::ImageHandle real(const ScanoutOptions &opts)
{
	const int field = *GET_GFX_INFO(VI_V_CURRENT_LINE_REG) & 1;
	if (shown_addr && both_fields(opts) && (real_field == field || real_vi + 1 != vi_n))
	{
		set_field(*frontend, fields[!field], shown_addr);
		frontend->scanout(opts);
		set_field(*frontend, fields[field], shown_addr);
	}
	real_field = field;
	real_vi = vi_n;
	cpu.shown();
	return frontend->scanout(opts);
}

// The replays made for the renderer before, at another resolution or with another texture pack, or with the pack on or off. The
// picture on screen stays the one on screen: forgotten, it counted as a new one, and was scanned out as the renderer has it,
// at native size or with the old textures.
static void drop_replays()
{
	active.release();
	loaded_seq = 0;
	active_addr = 0;
	last_point = -1;
}

static void drop()
{
	active.release();
	fields[0].known = fields[1].known = false;
	loaded_seq = shown_seq = 0;
	recent_short = recent_double = 0;
	shown_addr = active_addr = 0;
	last_point = -1;
	cpu.shown();
	next_display = 0;
	memset(displays, 0, sizeof(displays));
}
}

static bool ensure_processor()
{
	if (unavailable() || rebuild.running) return false;
	if (cp && cp_upscale == active_upscaling) return true;
	std::lock_guard<std::mutex> lk(mtx);
	ThreadIndex2 ti;
	const bool replacing = bool(cp);
	retire_spare();
	cp.reset();
	Ahead::drop_replays();
	create(replacing);
	if (rebuild.running)
		Ahead::drop();
	return bool(cp);
}

// Emulation thread, before a texture pack ends: the second processor goes with it, its GPU work done first. The next refresh
// makes a new one, for the next pack or for none. any: also one made with no pack, whose first pack comes now.
static void pack_ends(bool any)
{
	std::lock_guard<std::mutex> lk(mtx);
	if (!cp || !(cp_pack.pack || any))
		return;
	// The real picture still to be shown after a generated one was drawn by the renderer that goes: the next renderer only has it
	// at native size, with the old textures, and a paused game's redraw took it for the first one with the new pack.
	force_next = next_point = false;
	ThreadIndex2 ti;
	retire_spare();
	cp.reset();
	ItpPack::forget();
	Ahead::drop_replays();
	for (auto &b : batches) b.release();
	pending_count = pending_index = pending_due = pending_total = 0;
	pending_seq = 0;
	cp_pack = {};
	log_cb(RETRO_LOG_INFO, "interp: second parallel-RDP ended with the texture pack.\n");
}

// On every refresh, before the repeat check: 0 as usual, 1 show the generated frame, 2 scan out the real image (repeat or not)
static int decide()
{
	uint32_t origin = *GET_GFX_INFO(VI_ORIGIN_REG) & 0xffffff;
	bool newimg = origin != last_origin;
	int mode = 0;
	if (++st_vis >= 600)
		log_stats();
	if (newimg)
	{
		run_prev = run_now;
		plan_interval(run_prev);
		run_now = 1;
		last_origin = origin;
		st_new++;
	}
	else
		run_now++;
	next_point = false;
	// Real first. Select the forecast only on an actual spare VI, after
	// observing a two-VI source interval. Never hold the next real picture.
	static const bool forecast = getenv("N64_INTERP_CONTROL") && getenv("N64_P2_PREDICT60") &&
	    getenv("N64_INTERP_TARGET") && !strcmp(getenv("N64_INTERP_TARGET"), "60") &&
	    !getenv("N64_INTERP_IDENT");
	if (forecast)
	{
		force_next = false;
		if (newimg || run_now != 2 || run_prev != 2) return 0;
	}
	if (force_next)
	{
		force_next = false;
		if (!newimg)
		{
			std::unique_lock<std::mutex> lk(mtx, std::try_to_lock);
			if (lk.owns_lock() && selected_seq == pending_seq && pending_due < pending_total &&
			    itp_real_seq_for(selected_addr) == selected_seq && itp_spare_vi(run_now, run_prev, double_refresh))
			{
				next_point = true;
				hold_wait_us = wait_budget();
				return 1;
			}
			st_forced++;
			return 2;
		}
	}
	if (!newimg && !forecast)
	{
		st_repeat++;
		return 0;
	}
	if (run_prev < (double_refresh ? 1u : 2u))
	{
		st_short++;
		return 0;
	}
	// The worker publishes Drawn and the replay batch together. Recheck after
	// acquiring the scanout lock as another task can finish in between.
	std::unique_lock<std::mutex> lk(mtx, std::defer_lock);
	int wait_us = wait_budget();
	if (!lock_in_time(lk, wait_us))
	{
		st_busy++;
		return 0;
	}
	// Private 320-wide pilots. A 480-row range can overlap the next
	// framebuffer. Do not fall back to an older image when its neighbor
	// has no finished replay, and require the exact single-point sequence.
	static const bool near_origin = getenv("N64_INTERP_CONTROL") && getenv("N64_P2_NEAR_ORIGIN");
	unsigned skipped = 0;
	const auto pick = [&] {
	// The buffer the origin is in: the nearest one below it. 240-line buffers lie back to back, so the next ones are inside 480
	// rows of the first too, and its replay was made while the screen's own buffer was scanned out: a picture from its last use.
	uint32_t shown = 0;
	itp_real_at(origin, &shown);
	for (auto &d : drawn)
	{
		if (d.addr != shown) continue;
		uint32_t bytes = (d.width << d.siz) >> 1;
		if (d.seq && origin >= d.addr && origin < d.addr + bytes * 480)
		{
			if (near_origin && (origin - d.addr >= bytes * 2 || (!d.batched && d.seq != pending_seq)))
			{
				++skipped;
				continue;
			}
			if (d.seq != itp_real_seq_for(d.addr)) continue;
			bool queued = false;
			for (auto &b : batches)
				if (b.count && b.seq == d.seq) queued = true;
			if (forecast && d.batched) continue;
			if (d.batched ? queued : pending_count == 1)
			{
				selected_seq = d.seq;
				selected_addr = d.addr;
				selected_batch = d.batched;
				mode = 1;
				break;
			}
		}
	}
	return mode != 0;
	};
	pick();
	// Dev, N64_P2_WAIT_US=<us>: a game that finishes its picture just before the refresh (Pokemon Snap: under 2 ms) has its replay
	// still in work here. Wait that long at most: without it such a game never gets a generated picture.
	if (!mode && wait_us > 0 && !forecast)
	{
		uint32_t addr = 0;
		const uint64_t seq = itp_real_at(origin, &addr);
		if (seq && itp_in_work(seq))
		{
			const auto t0 = std::chrono::steady_clock::now();
			Ahead::queued_cv.wait_for(lk, std::chrono::microseconds(wait_us), [&] { return pick() || !itp_in_work(seq); });
			Ahead::st_held_us += unsigned(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
			Ahead::st_held_n++;
			wait_us -= int(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
		}
	}
	hold_wait_us = std::max(wait_us, 0);
	if (near_origin)
	{
		static unsigned checks, bypassed, replaced;
		bypassed += skipped && !mode;
		replaced += skipped && mode;
		if (++checks % 100 == 0)
			log_cb(RETRO_LOG_INFO, "interp: near origin checks=%u rejected=%u redirected=%u\n",
			       checks, bypassed, replaced);
	}
	static const bool misses = getenv("N64_INTERP_CONTROL") && getenv("N64_P2_MISS_TRACE");
	if (!mode && misses)
	{
		static unsigned n;
		if (n++ % 60 < 2)
		{
			uint32_t addr = 0;
			const uint64_t seq = itp_real_at(origin, &addr);
			char line[400];
			int k = snprintf(line, sizeof(line), "interp: miss: origin %06x is %06x of task %llu%s; pending %u of task %llu; drawn", origin, addr,
			                 (unsigned long long)seq, itp_in_work(seq) ? " (in work)" : "", pending_count, (unsigned long long)pending_seq);
			for (auto &d : drawn)
				if (d.seq && k < 340)
					k += snprintf(line + k, sizeof(line) - k, " %06x:%llu%s(%llu)", d.addr, (unsigned long long)d.seq, d.batched ? "b" : "",
					              (unsigned long long)itp_real_seq_for(d.addr));
			itp_note_stat(line);
		}
	}
	if (!mode)
		st_late++;
	return mode;
}

// The main processor started a new frame context: the second VI's image pool counts frames by it (without this it
// never reused an image and made one a generated scanout until the driver ran out: Turnip at about 12,000 frames).
// It also gets the options for textures as the first one does then, so a change of theirs reaches both.
static void follow_frame_context()
{
	std::lock_guard<std::mutex> lk(mtx);
	if (cp)
	{
		ThreadIndex2 ti;
		send_quirks(*cp);
		ItpPack::adopt(*cp, cp_pack);
		cp->follow_frame_context();
	}
}

static Vulkan::ImageHandle scanout(const ScanoutOptions &opts, bool *more = nullptr)
{
	std::unique_lock<std::mutex> lk(mtx, std::defer_lock);
	int wait_us = wait_budget() / 4;
	if (!lock_in_time(lk, wait_us) || !cp)
	{
		st_busy++;
		return {};
	}
	ThreadIndex2 ti;
	if (itp_real_seq_for(selected_addr) != selected_seq ||
	    (next_point && selected_seq != pending_seq))
		return {};
	if (!next_point)
	{
		for (auto &b : batches)
		{
			if (!b.count || b.seq != selected_seq) continue;
			if (last_tl) cp->wait_for_timeline(last_tl);
			for (unsigned i = 0; i < b.block_count; ++i)
				memcpy(mem + size_t(b.blocks[i].index) * 64, b.blocks[i].bytes, 64);
			pending_count = pending_index = pending_due = pending_total = 0;
			if (!enqueue_point(b.points[0])) return {};
			for (unsigned i = 1; i < b.ready; ++i)
				std::swap(pending[i], b.points[i]);
			pending_count = b.ready;
			pending_total = b.count;
			pending_index = pending_due = 1;
			pending_seq = b.seq;
			b.count = 0;
			++st_taken;
			break;
		}
		if (getenv("N64_INTERP_CONTROL") && getenv("N64_P2_NEAR_ORIGIN") && pending_seq != selected_seq)
			return {};
		if (selected_batch ? (pending_total <= 1 || pending_seq != selected_seq) : pending_count != 1)
			return {};
	}
	if (next_point)
	{
		// The points come one by one: the one this slot is for, or the newest replayed that has not been shown.
		const unsigned due = pending_due++;
		if (due >= pending_count && hold_wait_us > 0 && itp_in_work(selected_seq))
		{
			const auto t0 = std::chrono::steady_clock::now();
			Ahead::queued_cv.wait_for(lk, std::chrono::microseconds(hold_wait_us), [&] { return due < pending_count || pending_seq != selected_seq || !itp_in_work(selected_seq); });
			hold_wait_us -= int(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
		}
		if (pending_seq != selected_seq || !pending_count) return {};
		const unsigned i = std::min(due, pending_count - 1);
		if (i < pending_index || !enqueue_point(pending[i]))
			return {};
		pending_index = i + 1;
	}
	static const VIRegister regs[] = { VIRegister::Control, VIRegister::Origin, VIRegister::Width, VIRegister::Intr,
	                                   VIRegister::VCurrentLine, VIRegister::Timing, VIRegister::VSync, VIRegister::HSync,
	                                   VIRegister::Leap, VIRegister::HStart, VIRegister::VStart, VIRegister::VBurst,
	                                   VIRegister::XScale, VIRegister::YScale };
	const uint32_t vals[] = { *GET_GFX_INFO(VI_STATUS_REG), *GET_GFX_INFO(VI_ORIGIN_REG), *GET_GFX_INFO(VI_WIDTH_REG),
	                          *GET_GFX_INFO(VI_INTR_REG), *GET_GFX_INFO(VI_V_CURRENT_LINE_REG), *GET_GFX_INFO(VI_V_BURST_REG),
	                          *GET_GFX_INFO(VI_V_SYNC_REG), *GET_GFX_INFO(VI_H_SYNC_REG), *GET_GFX_INFO(VI_LEAP_REG),
	                          *GET_GFX_INFO(VI_H_START_REG), *GET_GFX_INFO(VI_V_START_REG), *GET_GFX_INFO(VI_V_BURST_REG),
	                          *GET_GFX_INFO(VI_X_SCALE_REG), *GET_GFX_INFO(VI_Y_SCALE_REG) };
	for (unsigned i = 0; i < sizeof(vals) / sizeof(vals[0]); i++)
		cp->set_vi_register(regs[i], vals[i]);
	auto image = cp->scanout(opts);
	last_tl = cp->signal_timeline();
	if (image)
	{
		st_shown++;
		if (getenv("N64_P2_LINK_TRACE") && getenv("N64_INTERP_CONTROL") && getenv("N64_LS_VIDEO"))
			log_cb(RETRO_LOG_INFO, "interp: link scan seq=%llu point=%u\n",
			       (unsigned long long)selected_seq, next_point ? unsigned(pending_index - 1) : 0u);
		force_next = true;
		if (more) *more = pending_due < pending_total;
	}
	return image;
}
}

// the worker thread: one generated frame's RDP stream (big-endian bytes) and the texture blocks it reads
static bool Itp::enqueue_point(const itp_stream &point)
{
	static ItpPack::Use pack; // under mtx, as cp
	pack.on = false;
	if (!pack.open(point.first, point.last, *cp, cp_pack, cp_tiles))
		return false;
	const bool whole = itp_replay(point, cmd_len_lut, [](unsigned n, const uint32_t *words) {
		if (pack.on)
			pack.command(*cp, cp_tiles, words);
		cp->enqueue_command(n, words);
	});
	last_tl = cp->signal_timeline();
	pack.close(last_tl);
	return whole;
}

// interp_gen.c, as a real task begins (emulation thread)
extern "C" uint64_t itp_scissor(void) { return scissor_now; }

extern "C" int itp_gpu_submit(itp_stream *points, unsigned count, const uint8_t *src,
                              const uint32_t *blocks, unsigned nblocks, uint64_t seq,
                              const uint32_t *cimgs, unsigned ncimg, int early)
{
	using namespace Itp;
	std::unique_lock<std::mutex> lk(mtx);
	if (!cp || !count || count > 5)
		return 0;
	constexpr unsigned limit = 32768;
	const bool nohold = early != 0;
	const bool stage = nohold || (count > 1 && getenv("N64_INTERP_CONTROL") && getenv("N64_P2_STAGE_BLOCKS"));
	std::unique_ptr<ReplayBatch::Block[]> lease;
	if (stage)
	{
		if (nblocks > limit) return 0;
		const uint64_t epoch = copy_epoch;
		lease.swap(copy_spare);
		lk.unlock();
		// Only the active worker slot and private memory are touched here.
		if (!lease) lease.reset(new (std::nothrow) ReplayBatch::Block[limit]);
		if (!lease) return 0;
		for (unsigned i = 0; i < nblocks; ++i)
		{
			if (blocks[i] >= (8u << 20) / 64) return 0;
			lease[i].index = blocks[i];
			memcpy(lease[i].bytes, src + size_t(blocks[i]) * 64, 64);
		}
		lk.lock();
		if (epoch != copy_epoch || !cp) return 0;
		bool live = false;
		for (unsigned c = 0; c < ncimg; ++c)
			live |= itp_real_seq_for(cimgs[2 * c]) == seq;
		if (!live) return 0;
	}
	ThreadIndex2 ti;
	if (count > 1 || nohold)
	{
		if (!stage)
		{
			if (nblocks > limit) return 0;
			for (unsigned i = 0; i < nblocks; ++i)
				if (blocks[i] >= (8u << 20) / 64) return 0;
		}
		auto &b = batches[next_batch++ % 4];
		if (stage)
		{
			b.blocks.swap(lease);
			copy_spare.swap(lease);
			if (getenv("N64_P2_LINK_TRACE") && seq % 100 == 0)
				log_cb(RETRO_LOG_INFO, "interp: staged seq=%llu blocks=%u\n",
				       (unsigned long long)seq, nblocks);
		}
		else
		{
			if (!b.blocks) b.blocks.reset(new (std::nothrow) ReplayBatch::Block[limit]);
			if (!b.blocks) return 0;
			for (unsigned i = 0; i < nblocks; ++i)
			{
				b.blocks[i].index = blocks[i];
				memcpy(b.blocks[i].bytes, src + size_t(blocks[i]) * 64, 64);
			}
		}
		if (b.count) ++st_missed;
		b.ready = nohold ? 1 : count;
		for (unsigned i = 0; i < b.ready; ++i) std::swap(b.points[i], points[i]);
		b.seq = seq;
		b.block_count = nblocks;
		b.count = count;
		b.ncimg = std::min(ncimg, 8u);
		for (unsigned c = 0; c < b.ncimg; c++) b.cimgs[c] = cimgs[2 * c];
		Ahead::queued_cv.notify_all();
		++st_queued;
	}
	else
	{
	if (last_tl)
		cp->wait_for_timeline(last_tl);
	for (unsigned i = 0; i < nblocks; i++)
		memcpy(mem + size_t(blocks[i]) * 64, src + size_t(blocks[i]) * 64, 64);
	pending_count = pending_index = pending_due = pending_total = 0;
	if (!enqueue_point(points[0]))
		return 0;
	for (unsigned i = 1; i < count; ++i)
		std::swap(pending[i], points[i]);
	pending_count = pending_total = count;
	pending_index = pending_due = 1;
	pending_seq = seq;
	}
	for (unsigned c = 0; c < ncimg; c++)
	{
		uint32_t addr = cimgs[2 * c], fmt = cimgs[2 * c + 1];
		unsigned slot = 8;
		for (unsigned j = 0; j < 8; j++)
			if (drawn[j].addr == addr || (slot == 8 && !drawn[j].seq))
			{
				slot = j;
				if (drawn[j].addr == addr)
					break;
			}
		if (slot == 8)
			slot = unsigned(seq % 8);
		drawn[slot].addr = addr;
		drawn[slot].seq = seq;
		drawn[slot].batched = count > 1 || nohold;
		drawn[slot].width = (fmt & 0xfff) + 1;
		drawn[slot].siz = (fmt >> 19) & 3;
	}
	Ahead::queued_cv.notify_all();
	return 1;
}

extern "C" void itp_gpu_append(itp_stream *point, unsigned index, uint64_t seq)
{
	using namespace Itp;
	std::lock_guard<std::mutex> lk(mtx);
	ReplayBatch *to = Ahead::loaded_seq == seq && Ahead::active.count ? &Ahead::active : nullptr;
	for (auto &b : batches)
		if (b.count && b.seq == seq) to = &b;
	if (!to && pending_seq == seq && index < pending_total && index == pending_count) // on screen already, the real one waiting
	{
		std::swap(pending[index], *point);
		pending_count = index + 1;
		Ahead::queued_cv.notify_all();
		return;
	}
	if (!to || index >= to->count || index != to->ready) return;
	std::swap(to->points[index], *point);
	to->ready = index + 1;
	if (to == &Ahead::active && index == 2 && to->count == 3) Ahead::queued_cv.notify_all();
}

extern "C" int itr_on;
extern "C" void itr_rdp_cmd(const uint32_t *words, unsigned n);
#endif
#ifdef JOEY64_INTERP_TRACE
// Developer only, N64_GAP_TRACE=1, any game: how long before its swap a picture is finished. A buffer counts as finished at
// the SyncFull after its last draw. lead: VIs from there to the VI that shows it. ready: ms from there to the VI before that.
// Measures only, changes nothing.
namespace Gap
{
struct Buf { uint32_t addr, bytes; bool drawn, open, scratch; unsigned fulls, resumed; uint64_t vi; int64_t ns; };
static bool sub16;
static Buf bufs[16];
static unsigned count, cursor;
static Buf *cur;
static uint64_t vi;
static int64_t vi_ns[8];
static uint32_t last_addr, last_origin;
static uint64_t last_new;
static int64_t shown_ns;                       // when the picture on screen was finished
static unsigned passes;                        // how many tasks it took
static bool track;                             // the picture engine wants the next finished buffer (Next, below)
static bool trace()
{
	static const bool v = getenv("N64_GAP_TRACE") && *getenv("N64_GAP_TRACE") == '1';
	return v;
}
static unsigned lead[6], hold[8], margin[6], early2[6], pics, stale, unknown, resumed, origins;
// Dev N64_INTERP_AUTOHOLD=1 (with N64_INTERP_NOHOLD=1): a game that never finishes a picture two refreshes before its swap
// gets the hold instead, so its generated pictures have a refresh to go to.
static FramegenHold choice;
static bool choose()
{
	static const bool v = getenv("N64_INTERP_AUTOHOLD") && *getenv("N64_INTERP_AUTOHOLD") == '1' &&
	                      getenv("N64_INTERP_NOHOLD") && *getenv("N64_INTERP_NOHOLD") == '1';
	return v && itp_on;
}
static unsigned new_lead, new_up;              // the picture that came on screen this VI: its lead, how long the one before was up
static bool on()
{
	return trace() || track || choose();
}
static int64_t now()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void command(unsigned op, const uint32_t *w)
{
	if (op == 0x3f)
	{
		const uint32_t addr = w[1] & 0xffffff;
		const uint32_t bytes = (((w[0] & 0x3ff) + 1) << ((w[0] >> 19) & 3)) >> 1;
		cur = nullptr;
		for (unsigned i = 0; i < count; i++)
			if (bufs[i].addr == addr) cur = &bufs[i];
		if (!cur)
		{
			cur = &bufs[count < 16 ? count++ : cursor++ % 16];
			*cur = {};
			cur->addr = addr;
		}
		cur->bytes = bytes;
		sub16 = ((w[0] >> 19) & 3) < 2;
	}
	else if (cur && ((op >= 8 && op <= 15) || op == 0x24 || op == 0x25 || op == 0x36))
	{
		if (cur->fulls && !cur->open) cur->resumed++;
		// VI can only scan out 16/32-bit pixels. Latch actual scratch draws:
		// rebinding the address as RGBA before full sync doesn't restore it.
		if (sub16) cur->scratch = true;
		cur->drawn = cur->open = true;
	}
	else if (op == 0x29)
	{
		const int64_t t = now();
		for (unsigned i = 0; i < count; i++)
			if (bufs[i].open)
			{
				bufs[i].open = false;
				bufs[i].fulls++;
				bufs[i].vi = vi;
				bufs[i].ns = t;
			}
	}
}
static unsigned bucket(int64_t ns)
{
	const double ms = ns / 1e6;
	return ms < 2 ? 0 : ms < 5 ? 1 : ms < 10 ? 2 : ms < 16 ? 3 : ms < 25 ? 4 : 5;
}
static void tick()
{
	const uint32_t origin = *GET_GFX_INFO(VI_ORIGIN_REG) & 0xffffff;
	Buf *b = nullptr;
	for (unsigned i = 0; i < count; i++)
		if (origin >= bufs[i].addr && origin - bufs[i].addr < bufs[i].bytes * 480 && (!b || bufs[i].addr > b->addr))
			b = &bufs[i];
	origins += origin != last_origin;
	last_origin = origin;
	vi_ns[vi % 8] = now();
	new_up = new_lead = 0;
	if (!b) unknown++;
	else if (b->addr != last_addr)
	{
		pics++;
		hold[std::min<uint64_t>(vi - last_new, 7)]++;
		new_up = unsigned(std::min<uint64_t>(vi - last_new, 60));
		last_new = vi;
		last_addr = b->addr;
		if (!b->drawn || b->open || !b->fulls) stale++;
		else
		{
			const uint64_t n = vi - b->vi;
			new_lead = unsigned(std::min<uint64_t>(n, 60));
			lead[std::min<uint64_t>(n, 5)]++;
			if (n >= 1) margin[bucket(vi_ns[(vi - 1) % 8] - b->ns)]++;
			if (n >= 2) early2[bucket(vi_ns[(vi - 2) % 8] - b->ns)]++;
			resumed += b->resumed != 0;
		}
		if (b->drawn && b->fulls)
		{
			shown_ns = b->ns;
			passes = b->fulls;
		}
		b->drawn = false;
		b->scratch = false;
		b->fulls = b->resumed = 0;
	}
	if (++vi % 300 == 0)
		log_cb(RETRO_LOG_INFO, "gap: vis=%llu pics=%u origins=%u unknown=%u stale=%u resumed=%u hold1-7=%u,%u,%u,%u,%u,%u,%u "
		       "lead0-5=%u,%u,%u,%u,%u,%u ready1=%u,%u,%u,%u,%u,%u ready2=%u,%u,%u,%u,%u,%u\n",
		       (unsigned long long)vi, pics, origins, unknown, stale, resumed, hold[1], hold[2], hold[3], hold[4], hold[5], hold[6], hold[7],
		       lead[0], lead[1], lead[2], lead[3], lead[4], lead[5], margin[0], margin[1], margin[2], margin[3], margin[4], margin[5],
		       early2[0], early2[1], early2[2], early2[3], early2[4], early2[5]);
}
}

namespace Itp
{
// Nothing made before comes on screen after. What the GPU still has in work goes on, and keeps its replacements (ItpPack).
// [keep_shown]: and what is on screen stays the last picture, not one to show again.
static void drop_points(bool keep_shown)
{
	std::lock_guard<std::mutex> lk(mtx);
	ThreadIndex2 ti;
	if (keep_shown)
		Ahead::drop_replays();
	else
		Ahead::drop();
	for (auto &b : batches) b.count = 0;
	memset(drawn, 0, sizeof(drawn));
	pending_count = pending_index = pending_due = pending_total = 0;
	pending_seq = 0;
	force_next = next_point = false;
}
static void drop_made()
{
	Gap::choice.reset();
	itp_choose_hold(0);
	drop_points();
}
}

// The next finished picture, before the game swaps to it, for an engine that works on finished pictures (any game, any microcode).
// Every VI: state 0 the same picture is on screen, 1 a new one that was handed over before, 2 a new one that was not.
namespace Next
{
using Offer = void (*)(const retro_vulkan_image *, unsigned state);
static Offer offer;
static uint32_t shown, handed;                 // buffer addresses
static uint32_t displays[4];
static unsigned next_display, cursor;
static Vulkan::ImageHandle images[8];
static unsigned st_vis, st_new, st_known, st_offered;
extern "C" __attribute__((visibility("default"))) void joey64_next_picture(Offer fn)
{
	if (bool(fn) != bool(offer))
	{
		shown = handed = 0;
		memset(displays, 0, sizeof(displays));
	}
	offer = fn;
	Gap::track = fn != nullptr;
}
static unsigned tick()
{
	const uint32_t addr = Gap::last_addr;
	st_vis++;
	unsigned state = 0;
	if (addr != shown)
	{
		state = addr && addr == handed ? 1 : 2;
		st_new++;
		st_known += state == 1;
		shown = addr;
		handed = 0;
		bool known = false;
		for (uint32_t d : displays) known |= d == addr;
		if (addr && !known) displays[next_display++ % 4] = addr;
	}
	if (st_vis >= 600)
	{
		log_cb(RETRO_LOG_INFO, "next: last %u VIs: %u new images, %u offered, %u of them shown next\n", st_vis, st_new, st_offered, st_known);
		st_vis = st_new = st_offered = st_known = 0;
	}
	return state;
}
// The buffer finished first among those not shown yet, or 0.
static uint32_t find()
{
	const Gap::Buf *best = nullptr;
	if (!shown || handed) return 0;
	// Not one finished before the picture on screen: the game left that one out.
	const int64_t since = Gap::shown_ns;
	for (unsigned i = 0; i < Gap::count; i++)
	{
		const Gap::Buf &b = Gap::bufs[i];
		if (b.addr == shown || !b.drawn || b.open || !b.fulls) continue;
		bool display = false;
		for (uint32_t d : displays) display |= d && d == b.addr;
		if (display && b.fulls >= Gap::passes && b.ns > since && (!best || b.ns < best->ns)) best = &b;
	}
	// Wait for the actual swap. Offering a later buffer instead would
	// reorder pictures if the game finishes this one first.
	if (best && best->scratch) return 0;
	return best ? best->addr : 0;
}
}
#endif
static const uint32_t *feed_words;
static unsigned feed_pairs;
void feed_commands(const uint32_t *words, unsigned pairs)
{
	feed_words = words;
	feed_pairs = pairs;
	process_commands();
	feed_words = nullptr;
}

void process_commands()
{
	const uint32_t DP_CURRENT = *GET_GFX_INFO(DPC_CURRENT_REG) & 0x00FFFFF8;
	const uint32_t DP_END = *GET_GFX_INFO(DPC_END_REG) & 0x00FFFFF8;
	// This works in parallel-n64, but not this repo for some reason.
	// Angrylion does not clear this bit here.
	//*GET_GFX_INFO(DPC_STATUS_REG) &= ~DP_STATUS_FREEZE;

	int length = feed_words ? int(feed_pairs << 3) : int(DP_END - DP_CURRENT);
	if (length <= 0)
		return;

	joey_emulation_thread = true;
	length = unsigned(length) >> 3;
	if ((cmd_ptr + length) & ~(0x0003FFFF >> 3))
		return;

	uint32_t offset = DP_CURRENT;
	if (feed_words)
	{
		memcpy(&cmd_data[2 * cmd_ptr], feed_words, size_t(length) * 8);
		cmd_ptr += length;
	}
	else if (*GET_GFX_INFO(DPC_STATUS_REG) & DP_STATUS_XBUS_DMA)
	{
		do
		{
			offset &= 0xFF8;
			cmd_data[2 * cmd_ptr + 0] = *reinterpret_cast<const uint32_t *>(SP_DMEM + offset);
			cmd_data[2 * cmd_ptr + 1] = *reinterpret_cast<const uint32_t *>(SP_DMEM + offset + 4);
			offset += sizeof(uint64_t);
			cmd_ptr++;
		} while (--length > 0);
	}
	else
	{
		if (DP_END > 0x7ffffff || DP_CURRENT > 0x7ffffff)
		{
			return;
		}
		else
		{
			do
			{
				offset &= 0xFFFFF8;
				cmd_data[2 * cmd_ptr + 0] = *reinterpret_cast<const uint32_t *>(DRAM + offset);
				cmd_data[2 * cmd_ptr + 1] = *reinterpret_cast<const uint32_t *>(DRAM + offset + 4);
				offset += sizeof(uint64_t);
				cmd_ptr++;
			} while (--length > 0);
		}
	}

	while (cmd_cur - cmd_ptr < 0)
	{
		uint32_t w1 = cmd_data[2 * cmd_cur];
		uint32_t command = (w1 >> 24) & 63;
		int cmd_length = cmd_len_lut[command];

		if (cmd_ptr - cmd_cur - cmd_length < 0)
		{
			*GET_GFX_INFO(DPC_START_REG) = *GET_GFX_INFO(DPC_CURRENT_REG) = *GET_GFX_INFO(DPC_END_REG);
			return;
		}

		if (RDP::Op(command) == RDP::Op::SetScissor)
		{
			scissor_cmd[0] = w1;
			scissor_cmd[1] = cmd_data[2 * cmd_cur + 1];
			scissor_sent = true;
			scissor_stand_in = false;
			note_scissor(scissor_cmd);
		}

#ifdef JOEY64_INTERP_TRACE
		if (itr_on)
			itr_rdp_cmd(&cmd_data[2 * cmd_cur], cmd_length * 2);
		if (Gap::on())
			Gap::command(command, &cmd_data[2 * cmd_cur]);
		if (itp_on)
			itp_rdp_words(&cmd_data[2 * cmd_cur], cmd_length * 2);
#endif
		// before the command is queued: texture packs queue the draw's replacements ahead of it
		if (TexKeys::enabled)
			TexKeys::track(RDP::Op(command), &cmd_data[2 * cmd_cur]);
#ifdef JOEY64_INTERP_TRACE
		if (TexPack::enabled && itp_started())
			ItpPack::command(command, &cmd_data[2 * cmd_cur]); // after track: what this draw got
#endif
		// N64_DBG_NO_ZCLEAR=1 (measurement only, wrong pictures): fill rectangles into the depth image drawn as the colour
		// image (every game's depth clear) are left out, so an A/B gives the most a depth-clear fast path could save.
		static const bool no_zclear = getenv("N64_DBG_NO_ZCLEAR") && *getenv("N64_DBG_NO_ZCLEAR") == '1';
		static uint32_t nz_color, nz_depth;
		static unsigned nz_dropped, nz_cmds;
		bool nz_drop = false;
		if (no_zclear)
		{
			if (command == 0x3f)
				nz_color = cmd_data[2 * cmd_cur + 1] & 0xffffff;
			else if (command == 0x3e)
				nz_depth = cmd_data[2 * cmd_cur + 1] & 0xffffff;
			else if (command == 0x36 && nz_color && nz_color == nz_depth)
			{
				nz_drop = true;
				nz_dropped++;
			}
			if (++nz_cmds % 2000000 == 0)
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: no z clear: %u depth clears left out\n", nz_dropped);
		}
		if (command >= 8 && frontend && !nz_drop && !(FSkip::enabled && FSkip::drop(command, cmd_data[2 * cmd_cur], cmd_data[2 * cmd_cur + 1])))
		{
			if (!AGuard::fwd_pending.empty())
				AGuard::flush_forwards();
			frontend->enqueue_command(cmd_length * 2, &cmd_data[2 * cmd_cur]);
			words_since_frame_context += cmd_length * 2;
			if (Smart::enabled && synchronous)
				cpucopy_command(&cmd_data[2 * cmd_cur], frontend->current_timeline()); // N64_RDP_CPUCOPY: foir gets the same commands, in order
		}
		if (Smart::enabled && synchronous)
			Smart::track(RDP::Op(command), w1, cmd_data[2 * cmd_cur + 1]);
		else if (AGuard::enabled && !synchronous)
			AGuard::track(RDP::Op(command), w1, cmd_data[2 * cmd_cur + 1]);
		if (Dup::enabled)
			Dup::track(RDP::Op(command), w1, cmd_data[2 * cmd_cur + 1]);

		if (scissor_stand_in && RDP::Op(command) == RDP::Op::SetColorImage)
			send_stand_in_scissor(w1);

		if (RDP::Op(command) == RDP::Op::SyncFull)
		{
			// For synchronous RDP (smart sync waits only when the CPU touches what was drawn):
			if (Smart::enabled && synchronous && frontend)
			{
				Smart::on_sync_full();
				synced_draws = frontend->draws_enqueued();
			}
			else if (synchronous && frontend)
				frontend->wait_for_timeline(frontend->signal_timeline());
			else if (AGuard::enabled)
				AGuard::on_sync_full();
			*gfx_info.MI_INTR_REG |= DP_INTERRUPT;
			gfx_info.CheckInterrupts();
			syncs_since_frame_context++;
		}

		if (frontend && (syncs_since_frame_context >= EARLY_CONTEXT_SYNCS || words_since_frame_context >= EARLY_CONTEXT_WORDS))
		{
			if (log_cb && (early_frame_contexts < 3 || (early_frame_contexts & 1023) == 0))
				log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: %u full syncs and %llu command words without a finished frame: new frame context early (%u so far).\n",
				       syncs_since_frame_context, (unsigned long long)words_since_frame_context, early_frame_contexts + 1);
			early_frame_contexts++;
			frontend->begin_frame_context();
#ifdef JOEY64_INTERP_TRACE
			Itp::follow_frame_context();
#endif
			syncs_since_frame_context = 0;
			words_since_frame_context = 0;
		}

		cmd_cur += cmd_length;
	}

	cmd_ptr = 0;
	cmd_cur = 0;
	*GET_GFX_INFO(DPC_START_REG) = *GET_GFX_INFO(DPC_CURRENT_REG) = *GET_GFX_INFO(DPC_END_REG);
}

static QueryPoolHandle refresh_begin_ts;

void profile_refresh_begin()
{
	if (device)
		refresh_begin_ts = device->write_calibrated_timestamp();
}

void profile_refresh_end()
{
	if (device)
	{
		device->register_time_interval("Emulation", refresh_begin_ts, device->write_calibrated_timestamp(), "refresh");
		refresh_begin_ts.reset();
	}
}

// One aggregate line per five seconds, including repeated VIs. Independent of
// the host's window start. A long pause appears in the measured duration.
static struct
{
	std::chrono::steady_clock::time_point start;
	unsigned vi, scanned, triangles, smart;

	void reset()
	{
		start = std::chrono::steady_clock::now();
		vi = scanned = triangles = 0;
		smart = Smart::faults_total.load(std::memory_order_relaxed);
		draw_window().take();
	}

	void finish()
	{
		++vi;
		if (frontend)
			triangles += frontend->take_triangles();
		const auto now = std::chrono::steady_clock::now();
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
		if (ms < 5000)
			return;
		const unsigned waits = Smart::faults_total.load(std::memory_order_relaxed);
		char line[768];
		draw_window().take().format(line, sizeof(line), unsigned(ms), vi, scanned, triangles, waits - smart);
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: %s\n", line);
		start = now;
		vi = scanned = triangles = 0;
		smart = waits;
	}
} work_window;

void begin_frame()
{
	unsigned mask = vulkan->get_sync_index_mask(vulkan->handle);
	unsigned num_frames = 0;
	for (unsigned i = 0; i < 32; i++)
		if (mask & (1u << i))
			num_frames = i + 1;

	if (num_frames != retro_images.size())
	{
		retro_images.resize(num_frames);
		retro_image_handles.resize(num_frames);
	}

	vulkan->wait_sync_index(vulkan->handle);
	if (!begin_ts)
		begin_ts = device->write_calibrated_timestamp();

	//frontend->wait_for_timeline(pending_timeline_value);
	//pending_timeline_value = timeline_value;
}

// Whether the GPU works in the game's own RDRAM (VK_EXT_external_memory_host) rather than in a copy. Set in init.
static bool host_import;

static bool host_import_wanted()
{
	if (!device->get_device_features().supports_external_memory_host)
		return false;
	if (const char *env = getenv("PARALLEL_RDP_ALLOW_EXTERNAL_HOST"))
		return strtol(env, nullptr, 0) > 0;
	// Gauntlet Legends (NGX, Japan NGD) writes over a texture while the RDP still has to load it. With smart sync the
	// CPU runs on after a SyncFull, so a GPU reading the game's own RDRAM gets the new bytes: a wrong floor glow in the
	// opening on the Adreno 613, 650 and 740 with a Turnip that imports. The copy is taken when the work is submitted.
	const unsigned char *code = reinterpret_cast<const unsigned char *>(&ROM_HEADER) + 0x3b;
	if (memcmp(code, "NGX", 3) == 0 || memcmp(code, "NGD", 3) == 0)
	{
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: RDRAM is copied, not imported, for this game.\n");
		return false;
	}
	return true;
}

bool init()
{
	// a pipeline cache save still running holds the old Device (audit 3 L5): deinit joins it, but an init without a
	// deinit before it would free the Device under that thread
	wait_pipeline_cache_saver();
	apply_synchronous(); // the ROM is known now
	for (auto &t : joey_vi_trim) t.store(0);
	memset(joey_vi_seen, 0, sizeof(joey_vi_seen));
	joey_vi_held = 0;
	joey_vi_published = false;
	joey_vi_last_h = joey_vi_last_v = 0;
	memset(joey_vi_anchor, 0, sizeof(joey_vi_anchor));
	joey_vi_anchors = 0;
	{
		const char *s = getenv("N64_VI_TRIM_STEADY");
		joey_vi_steady = s && *s == '1';
	}
	if (!context || !vulkan)
		return false;

	unsigned mask = vulkan->get_sync_index_mask(vulkan->handle);
	unsigned num_frames = 0;
	unsigned num_sync_frames = 0;
	for (unsigned i = 0; i < 32; i++)
	{
		if (mask & (1u << i))
		{
			num_frames = i + 1;
			num_sync_frames++;
		}
	}

	retro_images.resize(num_frames);
	retro_image_handles.resize(num_frames);

	device.reset(new Device);
	// The queue lock goes in before the device first waits for the queue (init_frame_contexts' vkDeviceWaitIdle): the
	// queue is the frontend's too, and a wait is a use of it (parallel-n64 02053d9de, watch list 2026-12-05). It was set
	// after, so a renderer rebuilt mid-game (fast-forward's step-down, an upscale change) waited without it.
	device->set_queue_lock(
			[]() { vulkan->lock_queue(vulkan->handle); },
			[]() { vulkan->unlock_queue(vulkan->handle); });
	device->set_context(*context);
	load_pipeline_cache();
	device->init_frame_contexts(num_sync_frames);
	log_cb(RETRO_LOG_INFO, "Using %u sync frames for parallel-RDP.\n", num_sync_frames);

	uintptr_t aligned_rdram = reinterpret_cast<uintptr_t>(gfx_info.RDRAM);
	uintptr_t offset = 0;

	host_import = host_import_wanted();
	// Smart sync without host import: paraLLEl-RDP's copies go through the second RDRAM mapping.
	if (Smart::requested() && g_rdram_alias && !host_import)
		aligned_rdram = reinterpret_cast<uintptr_t>(g_rdram_alias);

	if (host_import)
	{
		size_t align = device->get_device_features().host_memory_properties.minImportedHostPointerAlignment;
		offset = aligned_rdram & (align - 1);

		// Mupen64Plus allocates RDRAM on the heap, so this can be guaranteed to be 0.
		if (offset)
		{
			log_cb(RETRO_LOG_ERROR, "Host RDRAM is not aligned properly! Make sure to use align RDRAM to 64 KiB!\n");
			return false;
		}
		aligned_rdram -= offset;
	}
	else
		log_cb(RETRO_LOG_WARN, "VK_EXT_external_memory_host is not supported by this device. Application might run slower because of this.\n");

	unsigned rdram_size = 8 * 1024 * 1024;
	if (gfx_info.version >= 2 && gfx_info.RDRAM_SIZE)
		rdram_size = *gfx_info.RDRAM_SIZE;

	if (rdram_size == 0)
	{
		log_cb(RETRO_LOG_ERROR, "RDRAM size is 0, was graphics initialized too early?\n");
		return false;
	}

	frontend_rdram = aligned_rdram;
	frontend_offset = offset;
	frontend_rdram_size = rdram_size;
	if (!create_frontend())
		return false;
	refresh_pipeline_lists();
	build_pipelines_ahead();

	timeline_value = 0;
	pending_timeline_value = 0;
	width = 0;
	height = 0;
	Smart::init(gfx_info.RDRAM, rdram_size, host_import);
	work_window.reset();
	AGuard::init();
	// Repeat-frame skipping hashes RDRAM, which smart sync may have protected: only with its alias, or without it.
	const char *dup = getenv("N64_RDP_SKIP_DUP");
	Dup::enabled = !(dup && *dup == '0') && (!Smart::enabled || g_rdram_alias);
	FSkip::init();
	RaNative::init();
	if (scissor_sent)
		send_scissor(scissor_cmd); // a new context mid-game: the trackers and the CPU copy started over too
	return true;
}

// The biggest upscale that got its GPU buffers in this process (create_frontend steps down when one doesn't): a later
// option change asking for more isn't tried again.
static unsigned upscale_fit_cap = MaxUpscale;

// Renderers made so far (joey64_rdp_renderers): each brings threads of its own, made on the emulation thread.
static std::atomic<uint32_t> renderers_made{0};
// Changes of resolution in play so far (joey64_rdp_switches): the RDP states kept before one went with its renderer.
static std::atomic<uint32_t> switches_made{0};

// The one the game is drawn at, which a change in play reaches later than the option (SwitchWait).
unsigned drawn_upscaling()
{
	return frontend ? active_upscaling : upscaling;
}

static CommandProcessorFlags frontend_flags()
{
	CommandProcessorFlags flags = upscale_flags(upscaling);
	if (upscaling > 1 && super_sampled_read_back)
		flags |= COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_READ_BACK_BIT;
	if (super_sampled_dither)
		flags |= COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_DITHER_BIT;
	if (!host_import)
		flags |= COMMAND_PROCESSOR_FLAG_NO_HOST_IMPORT_BIT;
	return flags;
}

static bool create_frontend()
{
	if (upscale_samples(upscaling) > upscale_samples(upscale_fit_cap))
	{
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: %s upscaling didn't fit earlier, using %ux.\n", upscale_name(upscaling).c_str(), upscale_fit_cap);
		upscaling = upscale_fit_cap;
	}
	const CommandProcessorFlags flags = frontend_flags();
	if (upscaling > 1)
		log_cb(RETRO_LOG_INFO, "Using %s upscaling!\n", upscale_name(upscaling).c_str());

	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: Using RDRAM size of %u bytes.\n", frontend_rdram_size);
	frontend.reset(new CommandProcessor(*device, reinterpret_cast<void *>(frontend_rdram),
				frontend_offset, frontend_rdram_size, frontend_rdram_size / 2, flags));
	renderers_made.fetch_add(1, std::memory_order_relaxed);
	depth_frames = 0;
	depth_saved = {};
	if (!pipeline_game_path.empty() && frontend->device_is_supported())
		frontend->configure_depth_maps();
	active_upscaling = upscaling;
	TexKeys::init(DRAM, frontend_rdram_size);

	if (!frontend->device_is_supported())
	{
		TexPack::stop();
		frontend.reset();
		// Joey64 (2026-12-12): a renderer that couldn't get its buffers at this upscale (out of GPU memory: malisx2 at
		// 8x on a 2 GB RG353P) tries the next smaller one rather than failing the start.
		if (upscaling > 1)
		{
			// The failed renderer's buffers go back to the driver only once the device is idle: before that a
			// borderline smaller upscale could fail too (rc4 audit).
			device->wait_idle();
			const unsigned smaller = upscale_samples(upscaling) > 16 ? 4 : upscale_samples(upscaling) > 4 ? 2 : 1;
			log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: %s upscaling didn't fit in GPU memory, trying %ux.\n", upscale_name(upscaling).c_str(), smaller);
			upscaling = smaller;
			upscale_fit_cap = upscaling;
			return create_frontend();
		}
		log_cb(RETRO_LOG_ERROR, "This device probably does not support 8/16-bit storage. Make sure you're using up-to-date drivers!\n");
		return false;
	}

    // Only switch paths after a successful frontend build. Scale changes drain first.
    rg353p_native_active = joey_rg353p_native(active_upscaling);
    Smart::stamp_high = 0;
    Smart::marked_end[1] = Smart::marked_end[2] = 0;
    AGuard::prefix_limit[0] = AGuard::prefix_limit[1] = 0;
	send_quirks(*frontend);
	if (scissor_sent)
		frontend->enqueue_command(2, scissor_cmd); // the trackers keep theirs
	return true;
}

// A resolution changed in play compiled its shaders as the first frame needed them: 0.2 to 1.2 s with the picture still, the
// first time a play went there. A texture pack turned on in a game started without one did the same (2.9 s, Adreno 610). With the app's joey64_rdp_switch_wait on, the game goes on at the resolution it has while a
// shaders-only CommandProcessor builds them on its own thread, and changes over once those the game draws with are there.
// N64_SWITCH_WAIT_MS (8000, 45000 with a pack): after that long it changes anyway, and whatever is missing is built as before. 0: never wait.
// 8 s: a Mali-G52 takes 3.9 s for one general rasterizer; at 3 s the change still stopped the picture for 1 to 1.4 s.
// Everything here runs on the emulation thread, at the end of a frame. A pause just makes the wait longer, a state saved or
// loaded meanwhile is the running renderer's, and deinit drops it all. The order of things is joey/switch_wait.h's: one
// builder at a time, and the change itself never in a frame run ahead or one that shows the last picture again.
namespace SwitchWait
{
struct Shaders
{
	unique_ptr<CommandProcessor> proc;
	bool ready() const { return proc->shaders_ready(); }
	bool enough() const { return proc->shaders_enough(); }
	bool done() const { return proc->shaders_done(); }
	unsigned failed() const { return proc->shaders_failed(); }
	void stop() { proc->drop_shaders(); }
};
static std::atomic<bool> wanted{false};
// A hidden pack can still own a bank, but the replacement renderer
// parks it. A visibility change must invalidate even an already-ready choice.
using Target = std::pair<CommandProcessorFlags, bool>;
static RDP::SwitchWaiter<Shaders, Target> waiter;
static RDP::SwitchPoint point;
static uint32_t blends = 0; // the depth blends this play has drawn, over every renderer

static double now_ms()
{
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void note(RDP::SwitchNote what, double ms, unsigned failed)
{
	if (what == RDP::SwitchNote::Dropped)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: shaders for the next resolution dropped after %.0f ms.\n", ms);
	else
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: the next resolution's shaders %s after %.0f ms.\n",
		       RDP::switch_note_words(what, failed), ms);
	if (failed)
		log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: %u of them couldn't be built.\n", failed);
}

static void clear()
{
	waiter.clear();
	point.reset();
	blends = 0;
	seen_shaders.clear();
}

static unique_ptr<Shaders> make(Target target)
{
	const double start = now_ms();
	unique_ptr<Shaders> s(new Shaders);
	s->proc.reset(new CommandProcessor(*frontend, target.first));
	renderers_made.fetch_add(1, std::memory_order_relaxed);
	// Width is fixed until the next pack init. Growth on the command
	// thread swaps the image handle and changes height, never width.
	const bool in_image = frontend->has_texpack() ? TexPack::image.width != 0 : target.second && frontend->texpack_takes_image();
	if (target.second && !s->proc->match_pack_programs(in_image))
		return {};
	blends |= frontend->used_blends();
	unsigned needed, rest;
	const bool queued = s->proc->queue_shaders(blends, needed, rest);
	log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: %s -> %s%s: %u shaders to build first, %u more after them (listed in %.1f ms).\n",
	       upscale_name(active_upscaling).c_str(), upscale_name(upscaling).c_str(),
	       target.second && !frontend->has_texpack() ? " with a texture pack" : "", needed, rest, now_ms() - start);
	if (!queued)
		s.reset();
	return s;
}

// Is the resolution another one than the game is drawn at, or a pack to come in, and may its renderer be made now? Asked at the end of every frame
// the game keeps, also one that shows the last picture again: a choice taken back, the time limit and the end of the builds
// count then too.
static bool ready()
{
	// A pack's general rasterizer alone took 11.7 s on Mali-G52, the set up to 22.2 s.
	// Keep the old size playing during preparation. An explicit dev limit still wins.
	static const bool override_limit = getenv("N64_SWITCH_WAIT_MS") && *getenv("N64_SWITCH_WAIT_MS");
	static const long limit = [] { const char *e = getenv("N64_SWITCH_WAIT_MS"); return e && *e ? strtol(e, nullptr, 0) : 8000L; }();
	if (upscale_samples(upscaling) > upscale_samples(upscale_fit_cap))
		upscaling = upscale_fit_cap;
	// A GPU that stopped answering gets no new renderer: the frontend sees it (joey64_rdp_gpu_lost) and ends the game.
	const bool brings = frontend && TexPack::pick_brings();
	if (!frontend || (upscaling == active_upscaling && !brings) || Vulkan::joey_gpu_lost().load(std::memory_order_relaxed))
	{
		waiter.cancel(now_ms(), note);
		if (frontend)
			frontend->pause_shaders(false);
		return false;
	}
	// N64_SWITCH_WAIT_PACK=0 restores the immediate pack switch.
	// The app can still bypass all waits (e.g. fast-forward).
	static const bool wait_pack = [] {
		const char *e = getenv("N64_SWITCH_WAIT_PACK");
		return !e || strcmp(e, "0") != 0;
	}();
	if (limit <= 0 || !wanted.load(std::memory_order_relaxed) || (!wait_pack && (brings || frontend->has_texpack())))
	{
		waiter.cancel(now_ms(), note);
		frontend->pause_shaders(false);
		return true;
	}
	const Target target(frontend_flags(), brings || (frontend->has_texpack() && TexPack::pick.shown));
	const double budget = target.second && !override_limit ? 45000.0 : double(limit);
	const bool built = waiter.poll(target, now_ms(), budget, make, note);
	// Destroying the old renderer joins its worker. Finish its current compile
	// while the game still draws, and resume the queue on a change of mind.
	static const bool park = !getenv("N64_SWITCH_PARK") || *getenv("N64_SWITCH_PARK") != '0';
	const bool idle = frontend->pause_shaders(park && built && target.second && frontend->has_texpack());
	return built && idle && !Vulkan::joey_gpu_lost().load(std::memory_order_relaxed);
}
}

// The upscaling option changed while running (fast-forward drops to 1x): finish all GPU work so RDRAM holds the
// latest results, then rebuild the CommandProcessor between frames. The first upscaled frames after a rebuild
// may show the previous picture until the game draws again.
// [new_picture]: this refresh showed one. True when there is another renderer (or, when none could be made, none) now.
static bool apply_upscaling_change(bool new_picture)
{
#ifdef JOEY64_INTERP_TRACE
	// Keep drawing at the current size. A later request is still pending
	// and will use the latest target once both processors are ready.
	if (Itp::rebuild.running)
		return false;
#endif
	// Bit 3: a frame run ahead of the game's own, which is taken back (set_hidden_frame's [av]).
	const bool taken_back = (RaNative::cur_av & 8) != 0;
	const bool here = SwitchWait::point.at(taken_back, new_picture);
	if (taken_back)
		return false;
	if (!here || !frontend || Vulkan::joey_gpu_lost().load(std::memory_order_relaxed))
	{
		SwitchWait::ready(); // keep polling, including cancellation on repeat frames
		return false;
	}
	bool other = false, pack = false;
	uint32_t asked = 0;
	if (TexPack::pick_brings() && !SwitchWait::ready())
		return false;
	if (TexPack::pick_waits())
	{
		pack = TexPack::pick_take(other, asked);
		if (!pack)
		{
			TexKeys::pack_shown();
#ifdef JOEY64_INTERP_TRACE
			// The pictures made with the textures from before, and the real one still to be shown after one: a paused game's redraw
			// took it for the first one after the change. After pack_shown: a replay handed over from now on finds no textures.
			if (TexPack::enabled)
				Itp::drop_points(true);
#endif
		}
	}
	// Poll after taking the pick, so the target is the bank init() will
	// use. A new pack already requires a rebuild and takes the scale along.
	const bool scale = !pack && SwitchWait::ready();
	if (!scale && !pack)
	{
		if (asked)
			TexPack::pick_finished(asked);
		return false;
	}
	SwitchWait::blends |= frontend->used_blends();
	if (!AGuard::fwd_pending.empty())
		AGuard::flush_forwards();
	frontend->wait_for_timeline(frontend->signal_timeline());
	if (Vulkan::joey_gpu_lost().load(std::memory_order_relaxed))
		return false;
	if (!scale) // the pack's renderer takes a resolution still being got ready along
		SwitchWait::waiter.cancel(SwitchWait::now_ms(), SwitchWait::note);
	SwitchWait::waiter.switched();
	switches_made.fetch_add(1, std::memory_order_relaxed);
	Smart::reset_after_drain();
	unsigned from = active_upscaling;
#ifdef JOEY64_INTERP_TRACE
	if (pack)
		Itp::pack_ends(true);
#endif
	TexPack::stop();
	if (other)
		texpack_ghq_shutdown(); // the worker is gone; another pack, or this one's files as they are now
	frontend->disable_forwarding();
	frontend.reset();
	// The old renderer's memory goes back to the driver before the new one takes its own. Without this its buffers and the pack's
	// image waited for the frame contexts to come round, and blocks of up to 48 MB stayed in the allocator for a next one of the
	// same size, which a different resolution never asks for: up from 1x step by step on a 2 GB device, Android ended the game
	// at 3.5x. N64_SWITCH_KEEP_MEM=1 (dev): as before.
	{
		const char *keep = getenv("N64_SWITCH_KEEP_MEM");
		const double t0 = SwitchWait::now_ms();
		if (!(keep && keep[0] == '1'))
			device->wait_idle();
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: the old renderer's memory %s, %.1f ms.\n",
		       keep && keep[0] == '1' ? "kept" : "given back", SwitchWait::now_ms() - t0);
	}
	const bool made = create_frontend();
	if (asked)
	{
		if (!made)
			TexPack::now_state = 3;
		TexPack::pick_finished(asked);
	}
	if (!made)
	{
		log_cb(RETRO_LOG_ERROR, "paraLLEl-RDP: switching upscaling %s -> %s failed.\n", upscale_name(from).c_str(), upscale_name(upscaling).c_str());
		return true;
	}
	AGuard::reset_after_drain();
	timeline_value = 0;
	pending_timeline_value = 0;
	Dup::new_renderer();
	RaNative::skip_set = RaNative::prewarmed = false; // the new renderer was told neither
	RaNative::prewarm_frames = 0;
	if (pack)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: texture packs: a new renderer for the pack picked while running.\n");
	if (scale || from != active_upscaling)
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: upscaling %s -> %s while running.\n", upscale_name(from).c_str(), upscale_name(upscaling).c_str());
	return true;
}

// The end of a refresh that shows the last picture again.
static void end_repeat()
{
	if (!apply_upscaling_change(false) || !frontend)
		return;
	frontend->begin_frame_context();
#ifdef JOEY64_INTERP_TRACE
	Itp::follow_frame_context();
#endif
	syncs_since_frame_context = 0;
	words_since_frame_context = 0;
}

// Drain while we still own the entire allocation graph. Returning from a C++ destructor
// would still destroy every member, including pools with potentially pending commands.
static bool close_device()
{
	if (device && !device->prepare_shutdown())
	{
		// Leave reclamation to process exit on this exceptional path.
		device.release();
		context.release();
		return false;
	}
	device.reset();
	context.reset();
	return true;
}

void deinit()
{
#ifdef JOEY64_INTERP_TRACE
	Itp::finish_rebuild(true);
#endif
	AGuard::release_all(); // N64_AGUARD_READ=1's shut pages
	Smart::deinit();
	depth_list_tick(true);
	save_pipeline_cache(); // waits for a periodic save still running, then the last one here, before the device goes
	begin_ts.reset();
	end_ts.reset();
	retro_image_handles.clear();
	retro_images.clear();
	TexPack::stop();
	texpack_ghq_shutdown(); // the worker is gone; the next ROM opens its own pack
	TexPack::pick_forget();
	SwitchWait::clear();
#ifdef JOEY64_INTERP_TRACE
	{
		std::lock_guard<std::mutex> lk(Itp::mtx);
		Itp::ThreadIndex2 ti;
		Itp::retire_spare();
		Itp::cp.reset();
		ItpPack::forget();
		Itp::Ahead::drop();
		for (auto &batch : Itp::batches) batch.release();
		for (auto &img : Itp::second_images) img.reset();
		for (auto &img : Next::images) img.reset();
		for (auto &p : Itp::pending)
		{
			free(p.data);
			p = {};
		}
		Itp::pending_count = Itp::pending_index = Itp::pending_due = Itp::pending_total = 0;
		Itp::pending_seq = Itp::selected_seq = 0;
		Itp::gpu_base = Itp::gpu_samples = 0;
		Itp::busy_cap = 5;
		Itp::gpu_full = false;
		itp_set_points(1);
		Gap::choice.reset();
		itp_choose_hold(0);
		Itp::next_point = Itp::force_next = false;
		for (auto &d : Itp::drawn) d = {};
	}
#endif
	frontend.reset();
	close_device();
	timeline_trace_file.reset();
}

static void complete_frame_error()
{
	static const char error_tex[] =
		"ooooooooooooooooooooooooo"
		"ooXXXXXoooXXXXXoooXXXXXoo"
		"ooXXooooooXoooXoooXoooXoo"
		"ooXXXXXoooXXXXXoooXXXXXoo"
		"ooXXXXXoooXoXoooooXoXoooo"
		"ooXXooooooXooXooooXooXooo"
		"ooXXXXXoooXoooXoooXoooXoo"
		"ooooooooooooooooooooooooo";

	auto info = Vulkan::ImageCreateInfo::immutable_2d_image(50, 16, VK_FORMAT_R8G8B8A8_UNORM, false);
	info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	info.misc = IMAGE_MISC_MUTABLE_SRGB_BIT;

	Vulkan::ImageInitialData data = {};

	uint32_t tex_data[16][50];
	for (unsigned y = 0; y < 16; y++)
		for (unsigned x = 0; x < 50; x++)
			tex_data[y][x] = error_tex[25 * (y >> 1) + (x >> 1)] != 'o' ? 0xffffffffu : 0u;
	data.data = tex_data;
	auto image = device->create_image(info, &data);

	unsigned index = vulkan->get_sync_index(vulkan->handle);
	assert(index < retro_images.size());

	retro_images[index].image_view = image->get_view().get_view();
	retro_images[index].image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	retro_images[index].create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	retro_images[index].create_info.image = image->get_image();
	retro_images[index].create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
	retro_images[index].create_info.format = VK_FORMAT_R8G8B8A8_UNORM;
	retro_images[index].create_info.subresourceRange.baseMipLevel = 0;
	retro_images[index].create_info.subresourceRange.baseArrayLayer = 0;
	retro_images[index].create_info.subresourceRange.levelCount = 1;
	retro_images[index].create_info.subresourceRange.layerCount = 1;
	retro_images[index].create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	retro_images[index].create_info.components.r = VK_COMPONENT_SWIZZLE_R;
	retro_images[index].create_info.components.g = VK_COMPONENT_SWIZZLE_G;
	retro_images[index].create_info.components.b = VK_COMPONENT_SWIZZLE_B;
	retro_images[index].create_info.components.a = VK_COMPONENT_SWIZZLE_A;

	vulkan->set_image(vulkan->handle, &retro_images[index], 0, nullptr, VK_QUEUE_FAMILY_IGNORED);
	width = image->get_width();
	height = image->get_height();
	retro_image_handles[index] = image;

	device->flush_frame();
}

bool take_frame_valid()
{
	bool v = frame_valid;
	if (Dup::enabled)
		frame_valid = false;
	return v;
}

// Joey64: the part of the N64's picture the game draws in (its VI H_START/V_START), so the app can trim the
// black border a game leaves around it (Banjo-Kazooie) without cutting any of the game's own pixels. In ten
// thousandths of the full picture: left, top, right, bottom. A new area counts once it held for 20 pictures.

static void joey_note_vi_area(uint32_t h_start_reg, uint32_t v_start_reg, uint32_t v_sync_reg)
{
	const bool pal = (v_sync_reg & 0x3ff) > VI_V_SYNC_NTSC + 25;
	const int full_w = VI_SCANOUT_WIDTH, full_h = pal ? VI_V_RES_PAL : VI_V_RES_NTSC;
	int hs = int((h_start_reg >> 16) & 0x3ff) - int(pal ? VI_H_OFFSET_PAL : VI_H_OFFSET_NTSC);
	int he = int(h_start_reg & 0x3ff) - int(pal ? VI_H_OFFSET_PAL : VI_H_OFFSET_NTSC);
	// Inside the full width the VI also leaves its guard band black: 8 pixels at the start, 7 at the end
	// (video_interface.cpp analyze_line's h_start_clamp / h_end_clamp).
	hs = hs < 0 ? 0 : hs + 8;
	he = he > full_w ? full_w : he - 7;
	// Lines as decode_vi_registers counts them (the picture has full_h / 2 per field): the first is
	// (VStart - offset) / 2 rounded towards zero, the count (VEnd - VStart) / 2.
	const int lines = full_h / 2, v_end_max = int(pal ? VI_V_END_PAL : VI_V_END_NTSC);
	int v0 = std::min(int((v_start_reg >> 16) & 0x3ff), v_end_max);
	int v1 = std::min(int(v_start_reg & 0x3ff), v_end_max);
	// An interlaced game moves V_START by 2 (one line) every other field, so its area changed every picture: it
	// never held for 20 and the trim stayed at whatever came first (South Park, the Turoks: the boot screen's;
	// compat logs 2026-12-01). The two fields count as one area: both of them, the first line of either to the
	// last line of either.
	{
		const int lv0 = int((joey_vi_last_v >> 16) & 0x3ff), lv1 = int(joey_vi_last_v & 0x3ff);
		const int d0 = int((v_start_reg >> 16) & 0x3ff) - lv0, d1 = int(v_start_reg & 0x3ff) - lv1;
		const bool field_pair = h_start_reg == joey_vi_last_h && d0 == d1 && (d0 == 2 || d0 == -2);
		joey_vi_last_h = h_start_reg;
		joey_vi_last_v = v_start_reg;
		if (field_pair)
		{
			v0 = std::min(v0, std::min(lv0, v_end_max));
			v1 = std::max(v1, std::min(lv1, v_end_max));
		}
	}
	int vs = (v0 - int(pal ? VI_V_OFFSET_PAL : VI_V_OFFSET_NTSC)) / 2;
	int vn = (v1 - v0) >> 1;
	vs = std::max(vs, 0);
	int ve = std::min(vs + vn, lines);
	int t[4] = { 0, 0, 0, 0 };
	// Nothing drawn or under half the picture either way (a blank or odd frame): no trim.
	if (he - hs >= full_w / 2 && ve - vs >= lines / 2)
	{
		t[0] = hs * 10000 / full_w;
		t[1] = vs * 10000 / lines;
		t[2] = (full_w - he) * 10000 / full_w;
		t[3] = (lines - ve) * 10000 / lines;
	}
	if (memcmp(t, joey_vi_seen, sizeof(t)) != 0)
	{
		memcpy(joey_vi_seen, t, sizeof(t));
		joey_vi_held = 0;
		if (log_cb)
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: VI area H %u..%u V %u..%u (sync %u): trim %d %d %d %d\n",
			       (h_start_reg >> 16) & 0x3ff, h_start_reg & 0x3ff, (v_start_reg >> 16) & 0x3ff, v_start_reg & 0x3ff,
			       v_sync_reg & 0x3ff, t[0], t[1], t[2], t[3]);
	}
	// The game's first area counts at once (2026-11-17: the picture "starts smaller then expands" at boot: it
	// showed with its border for the 20 pictures, 1.2 s in Mario Kart 64's logo); nothing was shown before it.
	const bool first = !joey_vi_published && (t[0] | t[1] | t[2] | t[3]) != 0;
	if (first || (joey_vi_held < 20 && ++joey_vi_held == 20))
	{
		int out[4] = { t[0], t[1], t[2], t[3] };
		const int nw = 10000 - t[0] - t[2], nh = 10000 - t[1] - t[3];
		// The nearest held size within the tolerance either way.
		int aw = 0, ah = 0, best = -1;
		for (int k = 0; joey_vi_steady && joey_vi_published && (t[0] | t[1] | t[2] | t[3]) != 0 && k < joey_vi_anchors; k++)
		{
			const int *a = joey_vi_anchor[k];
			const int w = 10000 - a[0] - a[2], h = 10000 - a[1] - a[3];
			const int dw = std::abs(nw - w), dh = std::abs(nh - h);
			if (dw <= kJoeyViSteadyTol && dh <= kJoeyViSteadyTol && (best < 0 || dw + dh < best))
			{
				best = dw + dh;
				aw = w;
				ah = h;
			}
		}
		if (best >= 0)
		{
			// The held size, centred on the new area: at most 1.5% of picture or border at an edge.
			out[0] = std::max(0, t[0] + (nw - aw) / 2);
			out[2] = std::max(0, 10000 - out[0] - aw);
			out[1] = std::max(0, t[1] + (nh - ah) / 2);
			out[3] = std::max(0, 10000 - out[1] - ah);
			if (log_cb)
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: VI area moved: trim %d %d %d %d kept at the shown size\n",
				       out[0], out[1], out[2], out[3]);
		}
		else if (joey_vi_steady && (t[0] | t[1] | t[2] | t[3]) != 0)
		{
			if (joey_vi_anchors == 4)
			{
				memmove(joey_vi_anchor[0], joey_vi_anchor[1], 3 * sizeof(joey_vi_anchor[0]));
				joey_vi_anchors = 3;
			}
			memcpy(joey_vi_anchor[joey_vi_anchors++], t, sizeof(t));
		}
		for (int i = 0; i < 4; i++)
			joey_vi_trim[i].store(out[i]);
		joey_vi_published = true;
		joey_vi_held = 20;
	}
}

#ifdef JOEY64_INTERP_TRACE
// The VI's own picture with another buffer in place of the shown one.
static Vulkan::ImageHandle scan_next(uint32_t shown, uint32_t next)
{
	frontend->set_vi_register(VIRegister::Control, *GET_GFX_INFO(VI_STATUS_REG));
	frontend->set_vi_register(VIRegister::Origin, (*GET_GFX_INFO(VI_ORIGIN_REG) & 0xffffff) - shown + next);
	frontend->set_vi_register(VIRegister::Width, *GET_GFX_INFO(VI_WIDTH_REG));
	frontend->set_vi_register(VIRegister::Intr, *GET_GFX_INFO(VI_INTR_REG));
	frontend->set_vi_register(VIRegister::VCurrentLine, *GET_GFX_INFO(VI_V_CURRENT_LINE_REG));
	frontend->set_vi_register(VIRegister::Timing, *GET_GFX_INFO(VI_V_BURST_REG));
	frontend->set_vi_register(VIRegister::VSync, *GET_GFX_INFO(VI_V_SYNC_REG));
	frontend->set_vi_register(VIRegister::HSync, *GET_GFX_INFO(VI_H_SYNC_REG));
	frontend->set_vi_register(VIRegister::Leap, *GET_GFX_INFO(VI_LEAP_REG));
	frontend->set_vi_register(VIRegister::HStart, *GET_GFX_INFO(VI_H_START_REG));
	frontend->set_vi_register(VIRegister::VStart, *GET_GFX_INFO(VI_V_START_REG));
	frontend->set_vi_register(VIRegister::VBurst, *GET_GFX_INFO(VI_V_BURST_REG));
	frontend->set_vi_register(VIRegister::XScale, *GET_GFX_INFO(VI_X_SCALE_REG));
	frontend->set_vi_register(VIRegister::YScale, *GET_GFX_INFO(VI_Y_SCALE_REG));
	ScanoutOptions opts;
	opts.persist_frame_on_invalid_input = true;
	opts.vi.aa = vi_aa;
	opts.vi.scale = vi_scale;
	opts.vi.dither_filter = dither_filter;
	opts.vi.divot_filter = divot_filter;
	opts.vi.gamma_dither = gamma_dither;
	opts.upscale_deinterlacing = true;
	opts.downscale_steps = downscaling_steps;
	opts.crop_overscan_pixels = overscan;
	auto image = frontend->scanout(opts);
	return image && image->get_width() == width && image->get_height() == height ? image : Vulkan::ImageHandle{};
}
#endif

void complete_frame()
{
	if (!frontend)
	{
		complete_frame_error();
		device->next_frame_context();
		return;
	}

	struct FinishWork { ~FinishWork() { work_window.finish(); } } finish_work;
	if (!AGuard::fwd_pending.empty())
		AGuard::flush_forwards(); // before the scanout reads RDRAM on the GPU
	AGuard::on_frame();
	timeline_value = frontend->signal_timeline();
	if (TexKeys::enabled)
		TexKeys::on_frame();
#ifdef JOEY64_INTERP_TRACE
	Itp::finish_rebuild(false);
	ItpPack::release(Itp::cp.get());
#endif

	depth_list_tick(false);
	// New pipelines show up as the game reaches new effects; save only when there are new ones.
	// Joey64 (2026-12-07, low-end plan 1): by time, not frames: the first save comes 2 s after the first new pipeline,
	// then the gap doubles per save up to 32 s. It was every 600 frames (10 s at 60, 25 s at the RG353P's 24 fps cold)
	// doubling to 80 s, and a play closed before that (Android swipe, force-stop) lost every compile: the RG353P's cold
	// Conker start saved nothing in 31 s, so the next start compiled the 6.2 s rasterizer again (lecs1-353 c1/w1).
	// N64_RDP_CACHE_FRAMES=1 checks by frames as before.
	static const bool by_frames = getenv("N64_RDP_CACHE_FRAMES") && *getenv("N64_RDP_CACHE_FRAMES") == '1';
	if (!by_frames)
	{
		static auto last_save = std::chrono::steady_clock::now();
		static std::chrono::milliseconds gap{2000};
		if (frames_since_cache_check == 0 && pipelines_at_last_save == 0)
		{
			// A new game (load_pipeline_cache cleared both): start the gap again.
			last_save = std::chrono::steady_clock::now();
			gap = std::chrono::milliseconds(2000);
			frames_since_cache_check = 1;
		}
		size_t built = device->get_pipelines_built();
		// Joey64 (2026-12-21): the pipeline lists (a few KB) are written within 2 s of a new pipeline, apart from the
		// cache file's doubling gap: a play killed between cache saves (force-stop, Android ending the process, a crash)
		// lost every pipeline built since the last one, up to 32 s of them, from the list the next start pre-builds and
		// the per-game lists are recorded from (the lab's 45 s plays saved at 30 s and lost the rest).
		// N64_RDP_LIST_EVERY=0 saves the lists with the cache only, as before.
		static const bool list_every = !(getenv("N64_RDP_LIST_EVERY") && *getenv("N64_RDP_LIST_EVERY") == '0');
		static auto last_list_save = std::chrono::steady_clock::now();
		if (list_every && built != pipelines_at_list_save)
		{
			auto now = std::chrono::steady_clock::now();
			if (now - last_list_save >= std::chrono::milliseconds(2000) && save_pipeline_list(true))
			{
				pipelines_at_list_save = built;
				last_list_save = now;
			}
		}
		if (built != pipelines_at_last_save)
		{
			auto now = std::chrono::steady_clock::now();
			if (now - last_save >= gap && save_pipeline_cache(true))
			{
				pipelines_at_last_save = built;
				last_save = now;
				if (gap < std::chrono::milliseconds(32000))
					gap *= 2;
			}
		}
	}
	else if (++frames_since_cache_check >= cache_check_interval)
	{
		frames_since_cache_check = 0;
		static const bool every = getenv("N64_RDP_CACHE_EVERY") && *getenv("N64_RDP_CACHE_EVERY") == '1';
		size_t built = device->get_pipelines_built();
		if ((every || built != pipelines_at_last_save) && save_pipeline_cache(true))
		{
			pipelines_at_last_save = built;
			if (!every && cache_check_interval < 4800)
				cache_check_interval *= 2;
		}
	}

	// PARALLEL_RDP_BENCH=1|2: GPU/CPU time per frame for each timestamp tag, every 300 frames
	static const bool bench = getenv("PARALLEL_RDP_BENCH") != nullptr;
	static unsigned bench_frames;
	if (bench && ++bench_frames >= 300)
	{
		bench_frames = 0;
		std::string line;
		device->timestamp_log([&](const std::string &tag, const Vulkan::TimestampIntervalReport &r) {
			char buf[96];
			snprintf(buf, sizeof(buf), " %s %.3f ms (x%.1f)", tag.c_str(),
			         1000.0 * r.time_per_frame_context, r.accumulations_per_frame_context);
			line += buf;
		});
		device->timestamp_log_reset();
		log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: bench per frame:%s\n", line.c_str());
	}

	// Before the repeat check, so a skipped frame never becomes its baseline.
	if (FSkip::enabled && FSkip::skip_scanout(*GET_GFX_INFO(VI_ORIGIN_REG) & 0xffffff))
	{
		frame_valid = false; // the picture before it stays
		end_repeat();
		return;
	}
#ifdef JOEY64_INTERP_TRACE
	if (Gap::on())
		Gap::tick();
	// Early: finished by the middle of the time the one before it is up. GoldenEye mixes pictures of one and two refreshes and finishes all
	// one before their swap: asking two of the longer ones turned the hold on and off, for one of their three generated pictures at 120.
	if (Gap::choose() && Gap::new_up &&
	    Gap::choice.picture(Gap::new_up * (Itp::double_refresh ? 2 : 1), Gap::new_lead && Gap::new_lead * 2 >= Gap::new_up))
	{
		log_cb(RETRO_LOG_INFO, "interp: real pictures %s\n", Gap::choice.hold ? "wait for the generated ones (none is ready before its swap)"
		                                                                       : "on their own refresh again");
		itp_choose_hold(Gap::choice.hold);
		Itp::drop_points();
	}
	if (Gap::choose() && Gap::new_up)
	{
		static uint32_t up2;    // of the last 32 pictures, those up two refreshes or more
		up2 = up2 << 1 | (Gap::new_up >= 2);
		Itp::waiting = Itp::double_refresh && Gap::choice.hold && __builtin_popcount(up2) >= 16 ? Itp::waiting + 1 : 0;
	}
	const bool itp_can = itp_on && Itp::ensure_processor(); // fall back to real pictures until the second processor is ready
	const bool nohold = itp_can && itp_nohold();
	bool ahead_fresh = true;
	if (nohold)
	{
		ahead_fresh = Itp::Ahead::tick();
	}
	const int itp_mode = nohold ? 4 : itp_can ? Itp::decide() : 0;
	const bool next_on = Next::offer && !itp_on;
	const unsigned next_state = next_on ? Next::tick() : 0;
	if (next_on && !(*GET_GFX_INFO(VI_STATUS_REG) & 0x40))      // (not interlaced: the fields share a picture)
	{
		retro_vulkan_image early{};
		const uint32_t next_addr = Next::find();
		Vulkan::ImageHandle picture;
		if (next_addr)
			picture = scan_next(Next::shown, next_addr);
		if (picture)
		{
			early.image_view = picture->get_view().get_view();
			early.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			early.create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			early.create_info.image = picture->get_image();
			early.create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
			early.create_info.format = VK_FORMAT_R8G8B8A8_UNORM;
			early.create_info.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			Next::images[Next::cursor++ % 8] = picture;
			Next::handed = next_addr;
			Next::st_offered++;
			// The app reads it on this refresh. One with nothing new for the screen returns below without a submit, and an
			// image not drawn yet still holds an old picture (World Driver, Jet Force Gemini).
			device->flush_frame();
		}
		Next::offer(picture ? &early : nullptr, next_state);
	}
	else if (next_on)
		Next::offer(nullptr, next_state ? 2 : 0);
	{
		static uint32_t scanned;
		const uint32_t origin = *GET_GFX_INFO(VI_ORIGIN_REG) & 0xffffff;
		if (vi_dp_held && origin == scanned && !nohold)
		{
			frame_valid = false;
			end_repeat();
			return;
		}
		scanned = origin;
	}
#else
	const int itp_mode = 0;
	const bool itp_can = false;
#endif
	bool repeated = false; // the game's own picture is the last one again (a generated one may go out)
	if (Dup::enabled)
	{
		bool same = Dup::same_as_last();
		// Run-ahead's automatic native draws: did the shown extra frame show rows it drew itself?
		// N64_RA_NATIVE_DEBUG=1: count shown extra frames that drew what they showed, per 600, without turning off.
		static const bool ra_dbg = getenv("N64_RA_NATIVE_DEBUG") && getenv("N64_RA_NATIVE_DEBUG")[0] == '1';
		if (ra_dbg && (RaNative::cur_av & 9) == 9)
		{
			static unsigned shown, drew, first = ~0u;
			if (Dup::last_drew && first == ~0u)
				first = shown;
			drew += Dup::last_drew;
			if (++shown % 600 == 0)
			{
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: run-ahead debug: %u of the last 600 shown frames drew what they showed (first at shown frame %u)\n", drew, first);
				drew = 0;
			}
		}
		else if (RaNative::mode == 3 && (RaNative::cur_av & 9) == 9 && !RaNative::off && active_upscaling > 1)
		{
			if (RaNative::warm < 60)
				RaNative::warm++;
			else if (Dup::last_drew)
			{
				RaNative::off = true;
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: run-ahead: a shown frame drew what it showed (after %u that didn't): extra frames upscaled from now on%s\n",
				       RaNative::clean, RaNative::native_now ? "; it was drawn at native size, so the last picture is held for it" : "");
				if (RaNative::native_now)
				{
					same = true;              // not scanned out: the last picture stays
					Dup::seen.have_last = false;   // and the next refresh is scanned out whatever it holds
				}
			}
			else if (RaNative::clean < 600 && ++RaNative::clean == 600)
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: run-ahead: 600 shown frames showed what the frame before drew: extra frames at native size from now on\n");
		}
		else if (RaNative::mode == 3 && (RaNative::cur_av & 9) == 9 && RaNative::off && !RaNative::real_off && active_upscaling > 1)
		{
			static const bool real_on = !(getenv("N64_RA_NATIVE_REAL") && getenv("N64_RA_NATIVE_REAL")[0] == '0');
			if (!real_on)
				RaNative::real_off = true;
			else if (Dup::last_drew)
			{
				if (RaNative::drew_run < 600 && ++RaNative::drew_run == 600)
				{
					RaNative::real_native = true;
					log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: run-ahead: 600 shown frames drew what they showed: hidden real frames at native size from now on\n");
				}
			}
			else if (!same)
			{
				// The picture changed without this frame drawing it: what it shows came from the frame before.
				if (RaNative::real_native)
				{
					RaNative::real_off = true;
					same = true;              // not scanned out: the last picture stays
					Dup::seen.have_last = false;   // and the next refresh is scanned out whatever it holds
					log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: run-ahead: a shown frame showed the hidden frame's drawing (after %u that drew their own): hidden frames upscaled from now on; the last picture is held for it\n",
					       RaNative::drew_run);
				}
				else
					RaNative::drew_run = 0;
			}
		}
		// N64_WIDE: a repeat whose shape has just been settled is shown once more
		if (same && armlet_wide_repeat && armlet_wide_repeat())
			same = false;
		if (++(same ? Dup::skipped : Dup::scanned), Dup::skipped + Dup::scanned >= 600)
		{
			log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: %u of the last 600 refreshes were repeats (not scanned out); new because: VI %u, drew %u (overflow %u), hash %u\n",
			       Dup::skipped, Dup::why_vi, Dup::why_drew, Dup::why_overflow, Dup::why_hash);
			Dup::skipped = Dup::scanned = Dup::why_vi = Dup::why_drew = Dup::why_overflow = Dup::why_hash = 0;
		}
		repeated = same;
#ifdef JOEY64_INTERP_TRACE
		if (itp_mode == 4 && !same && Dup::seen.cpu_drew)
			Itp::Ahead::cpu.drew();
#endif
		if (same && !itp_mode)
		{
			end_repeat();
			return;
		}
	}
	frame_valid = true;
	// N64_WIDE: is the picture in this image a wide one or a 4:3 one (arMLEt's wide_shape.h)
	if (armlet_wide_scanout)
		armlet_wide_scanout(*GET_GFX_INFO(VI_ORIGIN_REG) & 0xffffff, *GET_GFX_INFO(VI_WIDTH_REG) & 0xfff,
		                    *GET_GFX_INFO(VI_H_START_REG), *GET_GFX_INFO(VI_V_START_REG), *GET_GFX_INFO(VI_Y_SCALE_REG), *GET_GFX_INFO(VI_V_SYNC_REG), gfx_info.RDRAM, gfx_info.DMEM);

	frontend->set_vi_register(VIRegister::Control, *GET_GFX_INFO(VI_STATUS_REG));
	frontend->set_vi_register(VIRegister::Origin, *GET_GFX_INFO(VI_ORIGIN_REG));
	frontend->set_vi_register(VIRegister::Width, *GET_GFX_INFO(VI_WIDTH_REG));
	frontend->set_vi_register(VIRegister::Intr, *GET_GFX_INFO(VI_INTR_REG));
	frontend->set_vi_register(VIRegister::VCurrentLine, *GET_GFX_INFO(VI_V_CURRENT_LINE_REG));
	frontend->set_vi_register(VIRegister::Timing, *GET_GFX_INFO(VI_V_BURST_REG));
	frontend->set_vi_register(VIRegister::VSync, *GET_GFX_INFO(VI_V_SYNC_REG));
	frontend->set_vi_register(VIRegister::HSync, *GET_GFX_INFO(VI_H_SYNC_REG));
	frontend->set_vi_register(VIRegister::Leap, *GET_GFX_INFO(VI_LEAP_REG));
	frontend->set_vi_register(VIRegister::HStart, *GET_GFX_INFO(VI_H_START_REG));
	frontend->set_vi_register(VIRegister::VStart, *GET_GFX_INFO(VI_V_START_REG));
	frontend->set_vi_register(VIRegister::VBurst, *GET_GFX_INFO(VI_V_BURST_REG));
	frontend->set_vi_register(VIRegister::XScale, *GET_GFX_INFO(VI_X_SCALE_REG));
	frontend->set_vi_register(VIRegister::YScale, *GET_GFX_INFO(VI_Y_SCALE_REG));

	joey_note_vi_area(*GET_GFX_INFO(VI_H_START_REG), *GET_GFX_INFO(VI_V_START_REG), *GET_GFX_INFO(VI_V_SYNC_REG));

	ScanoutOptions opts;
	opts.persist_frame_on_invalid_input = true;
	opts.vi.aa = vi_aa;
	opts.vi.scale = vi_scale;
	opts.vi.dither_filter = dither_filter;
	opts.vi.divot_filter = divot_filter;
	opts.vi.gamma_dither = gamma_dither;
	opts.blend_previous_frame = interlacing;
	opts.upscale_deinterlacing = !interlacing;
	opts.downscale_steps = downscaling_steps;
	opts.crop_overscan_pixels = overscan;
	const bool joey_ws = RDP::joey_waitstats_on();
	const auto joey_t0 = std::chrono::steady_clock::now();
	Vulkan::ImageHandle image;
#ifdef JOEY64_INTERP_TRACE
	Vulkan::ImageHandle second;
	bool more = false, second_generated = false;
	if (itp_mode == 1)
		image = Itp::scanout(opts, &more);
	bool generated = bool(image);
	if (itp_mode == 4 && !Itp::unavailable())
	{
		const unsigned m = Itp::double_refresh ? 2 : 1, slot = (Itp::run_now - 1) * m;
		if (ahead_fresh)
			image = Itp::Ahead::real(opts);
		else
		{
			image = Itp::Ahead::point(slot, opts);
			generated = bool(image);
		}
		if (m == 2 && (image || !ahead_fresh))
		{
			second = Itp::Ahead::point(slot + 1, opts);
			second_generated = bool(second);
			if (!image && second)
			{
				image = second;
				second = {};
				generated = true;
				second_generated = false;
			}
		}
		// The other field of the picture on screen (480i: THPS2 lost half its fields here), no generated one shown since.
		if (!image && Itp::Ahead::moved && Itp::Ahead::last_point < 0)
			image = Itp::Ahead::real(opts);
		// The CPU drew into the picture on screen (joey/same_picture.h).
		if (!image && Itp::Ahead::cpu.show(Itp::Ahead::last_point >= 0, vi_dp_held))
			image = Itp::Ahead::real(opts);
		// Nothing newer: what is on screen stays. Scanning the game's buffer again would step back behind a generated one.
		if (!image)
		{
			frame_valid = false;
			end_repeat();
			return;
		}
	}
	else if (generated && Itp::double_refresh)
	{
		if (more)
		{
			Itp::next_point = true;
			second = Itp::scanout(opts);
			second_generated = bool(second);
		}
		// One not replayed yet, with others to come: the first stays up. The real picture now would be followed by an older one.
		if (!second && !(more && Itp::pending_due < Itp::pending_total))
		{
			second = frontend->scanout(opts);
			Itp::force_next = false;
		}
	}
	if (!image)
#endif
		image = frontend->scanout(opts);
	++work_window.scanned;
	if (joey_ws)
	{
		static uint64_t scan_ns = 0;
		static unsigned scans = 0;
		scan_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - joey_t0).count());
		if (++scans == 300)
		{
			const uint64_t drain = RDP::joey_drain_ns.exchange(0), tl = RDP::joey_timeline_ns.exchange(0);
			const unsigned waits = RDP::joey_timeline_waits.exchange(0);
			log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: wait stats per scanout (300): scanout %.3f ms (drain %.3f ms), GPU timeline waits %.3f ms (%.2f waits).\n",
			       scan_ns / 300e6, drain / 300e6, tl / 300e6, waits / 300.0);
			// Ten ideas #1 and #3 (2026-12-05): per scanout, drawn passes and what flushed them early (triangles, state
			// caches, span setups, shaded tiles; the rest end at a framebuffer change or a sync), and submits and the rule
			// that made each (passes, primitives, GPU idle, time).
			uint32_t f[5], s[5];
			for (int i = 0; i < 5; i++)
			{
				f[i] = RDP::joey_flush_why[i].exchange(0, std::memory_order_relaxed);
				s[i] = RDP::joey_submit_why[i].exchange(0, std::memory_order_relaxed);
			}
			log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: passes per scanout %.2f (full: triangles %.2f, states %.2f, spans %.2f, tiles %.2f); "
			       "submits %.2f (rule: passes %.2f, primitives %.2f, GPU idle %.2f, time %.2f).\n",
			       f[0] / 300.0, f[1] / 300.0, f[2] / 300.0, f[3] / 300.0, f[4] / 300.0,
			       s[0] / 300.0, s[1] / 300.0, s[2] / 300.0, s[3] / 300.0, s[4] / 300.0);
			scan_ns = 0;
			scans = 0;
		}
	}
	RDP::joey_gpu_spin();
	unsigned index = vulkan->get_sync_index(vulkan->handle);

	if (!image)
	{
		auto info = Vulkan::ImageCreateInfo::immutable_2d_image(1, 1, VK_FORMAT_R8G8B8A8_UNORM);
		info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
			VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		info.misc = IMAGE_MISC_MUTABLE_SRGB_BIT;
		info.initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
		image = device->create_image(info);

		auto cmd = device->request_command_buffer();
		cmd->image_barrier(*image,
				VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
				VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
		cmd->clear_image(*image, {});
		cmd->image_barrier(*image,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
				VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
		device->submit(cmd);
	}

	assert(index < retro_images.size());

	retro_images[index].image_view = image->get_view().get_view();
	retro_images[index].image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	retro_images[index].create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	retro_images[index].create_info.image = image->get_image();
	retro_images[index].create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
	retro_images[index].create_info.format = VK_FORMAT_R8G8B8A8_UNORM;
	retro_images[index].create_info.subresourceRange.baseMipLevel = 0;
	retro_images[index].create_info.subresourceRange.baseArrayLayer = 0;
	retro_images[index].create_info.subresourceRange.levelCount = 1;
	retro_images[index].create_info.subresourceRange.layerCount = 1;
	retro_images[index].create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	retro_images[index].create_info.components.r = VK_COMPONENT_SWIZZLE_R;
	retro_images[index].create_info.components.g = VK_COMPONENT_SWIZZLE_G;
	retro_images[index].create_info.components.b = VK_COMPONENT_SWIZZLE_B;
	retro_images[index].create_info.components.a = VK_COMPONENT_SWIZZLE_A;

	vulkan->set_image(vulkan->handle, &retro_images[index], 0, nullptr, VK_QUEUE_FAMILY_IGNORED);
	width = image->get_width();
	height = image->get_height();
	retro_image_handles[index] = image;

#ifdef JOEY64_INTERP_TRACE
	const unsigned held = itp_can && !itp_nohold() ? 4u : 0u; // the real pictures wait for the generated ones: the app's delay count needs it
	if (Itp::stage_pair && itp_on)
	{
		if (second && second->get_width() == width && second->get_height() == height)
		{
			auto extra = retro_images[index];
			extra.create_info.image = second->get_image();
			extra.image_view = second->get_view().get_view();
			Itp::second_images[Itp::second_cursor++ % 8] = second;
			Itp::stage_pair(&extra, (generated ? 1u : 0u) | (second_generated ? 2u : 0u) | held);
		}
		else Itp::stage_pair(nullptr, (generated ? 1u : 0u) | held);
	}
#endif
	end_ts = device->write_calibrated_timestamp();
	device->register_time_interval("Emulation", begin_ts, end_ts, "frame");
	begin_ts.reset();
	end_ts.reset();

	send_quirks(*frontend);

	apply_upscaling_change(!repeated);
	if (frontend)
		frontend->begin_frame_context();
#ifdef JOEY64_INTERP_TRACE
		Itp::follow_frame_context();
#endif
	syncs_since_frame_context = 0;
	words_since_frame_context = 0;
}
}

bool parallel_create_device(struct retro_vulkan_context *frontend_context, VkInstance instance, VkPhysicalDevice gpu,
                            VkSurfaceKHR surface, PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                            const char **required_device_extensions, unsigned num_required_device_extensions,
                            const char **required_device_layers, unsigned num_required_device_layers,
                            const VkPhysicalDeviceFeatures *required_features)
{
	if (!Vulkan::Context::init_loader(get_instance_proc_addr))
		return false;

	::RDP::context.reset(new Vulkan::Context);
#ifdef JOEY64_INTERP_TRACE
	// interpolation P2: 0 the emulation thread and the main ring, 1 the second processor's ring, 2 the emulation thread
	// while it drives the second processor
	::RDP::context->set_num_thread_indices(3);
#endif

	::Vulkan::Context::SystemHandles handles;

	if (const char *env = getenv("PARALLEL_RDP_TIMELINE_TRACE"))
	{
		::RDP::timeline_trace_file.reset(new Util::TimelineTraceFile(env));
		handles.timeline_trace_file = ::RDP::timeline_trace_file.get();
	}

	::RDP::context->set_system_handles(handles);
	// The frontend made the instance with our application info: tell Granite which version it asked for, but never above
	// what the loader supports. A Vulkan 1.1 loader accepts a 1.2 apiVersion and gives a 1.1 instance, while Granite then
	// refuses ("Vulkan loader does not support required Vulkan version"): every game failed to start on the Flip's
	// stock Mali-G52 (loader 1.1) with the 1.2 request (2026-11-09).
	VkApplicationInfo app_info = *parallel_get_application_info();
	uint32_t loader_version = volkGetInstanceVersion();
	if (loader_version < app_info.apiVersion)
		app_info.apiVersion = loader_version > VK_API_VERSION_1_1 ? loader_version : VK_API_VERSION_1_1;
	::RDP::context->set_application_info(&app_info);

	if (!::RDP::context->init_device_from_instance(
				instance, gpu, surface, required_device_extensions, num_required_device_extensions,
				required_features, 0))
	{
		::RDP::context.reset();
		return false;
	}

	frontend_context->gpu = ::RDP::context->get_gpu();
	frontend_context->device = ::RDP::context->get_device();
	frontend_context->queue = ::RDP::context->get_queue_info().queues[Vulkan::QUEUE_INDEX_GRAPHICS];
	frontend_context->queue_family_index = ::RDP::context->get_queue_info().family_indices[Vulkan::QUEUE_INDEX_GRAPHICS];
	frontend_context->presentation_queue = ::RDP::context->get_queue_info().queues[Vulkan::QUEUE_INDEX_GRAPHICS];
	frontend_context->presentation_queue_family_index = ::RDP::context->get_queue_info().family_indices[Vulkan::QUEUE_INDEX_GRAPHICS];

	// Frontend owns the device.
	::RDP::context->release_device();
	return true;
}

// Joey64: ask for a Vulkan 1.2 instance. Some drivers offer the 8-bit storage parallel-RDP needs only as a Vulkan 1.2
// core feature, without VK_KHR_8bit_storage (PurpleVK on the Adreno 650, Snapdragon 865); a 1.1 instance cannot
// use it. Granite still uses only what each GPU's own version allows. N64_VK11=1 asks for 1.1 as before.
static VkApplicationInfo parallel_app_info = {
	VK_STRUCTURE_TYPE_APPLICATION_INFO,
	nullptr,
	"paraLLEl-RDP",
	0,
	"Granite",
	0,
	VK_API_VERSION_1_2,
};

const VkApplicationInfo *parallel_get_application_info(void)
{
	const char *v11 = getenv("N64_VK11");
	parallel_app_info.apiVersion = (v11 && *v11 == '1') ? VK_API_VERSION_1_1 : VK_API_VERSION_1_2;
	// Joey64: ask for 1.3, so Granite chains the 1.3 features (pipelineCreationCacheControl:
	// a variant the VkPipelineCache already has is used at once instead of the ubershader). rdp.cpp's own
	// loader check still lowers it where the loader is older.
	// Default since vk13-1208: 1.3 (N64_VK12=1 keeps 1.2, N64_VK11=1 keeps 1.1). Short list 23/23 on the RG477M (Mali),
	// Odin 3 Portal (Adreno 830, system driver) and RP5 (Turnip) on 2026-12-08.
	const char *v12 = getenv("N64_VK12");
	if (!(v11 && *v11 == '1') && !(v12 && *v12 == '1'))
		parallel_app_info.apiVersion = VK_API_VERSION_1_3;
	return &parallel_app_info;
}

// Joey64: smart sync's CPU waits on the GPU so far (read-backs such as Paper Mario's), for the app's GPU clock hold
// while a game waits (N64_GPU_TURBO=3).
extern "C" __attribute__((visibility("default"))) unsigned joey64_rdp_waits()
{
	return RDP::Smart::faults_total.load(std::memory_order_relaxed);
}

// Nanoseconds the core has waited for the GPU since start (every timeline wait: smart sync's faults, SyncFull in
// synchronous mode, scanout, run-ahead), for the app's stats line (report idea 2, 2026-11-16).
extern "C" __attribute__((visibility("default"))) uint64_t joey64_rdp_wait_ns()
{
	return RDP::joey_wait_total_ns.load(std::memory_order_relaxed);
}

// Joey64: 1 while a state taken now would wait for the GPU (smart sync: its drawing isn't in RDRAM yet), so a frontend that
// records one every few frames can take it a frame later instead.
extern "C" __attribute__((visibility("default"))) int joey64_rdp_drawing()
{
	return RDP::smart_drawing() ? 1 : 0;
}

// The part of joey64_rdp_wait_ns the emulation thread waited for a free render pass slot, since the core was loaded.
extern "C" __attribute__((visibility("default"))) uint64_t joey64_rdp_slot_wait_ns()
{
	return RDP::joey_slot_wait_total_ns.load(std::memory_order_relaxed);
}

// Joey64 (2026-12-25): 0 while the GPU answers, else why the core gave up on it (vulkan/wait_retry.hpp): 1 a submit was
// refused, 2 a wait ran out. It draws nothing from then on, so the frontend should save and end the game.
extern "C" __attribute__((visibility("default"))) int joey64_rdp_gpu_lost()
{
	return Vulkan::joey_gpu_lost().load(std::memory_order_relaxed);
}

// Joey64 (2026-12-25), for the log when the GPU was lost (vulkan/joey_gpu_note.hpp). The frontend gives the number of the
// frame it runs and tells of its own submits on the same queue ('p' a picture to the screen, 's' a frame that isn't shown,
// 'i' in-between pictures); after a loss it asks for the block of text. Returns its length.
extern "C" __attribute__((visibility("default"))) void joey64_gpu_note_frame(uint32_t frame)
{
	Vulkan::JoeyGpuNote::ring().frame.store(frame, std::memory_order_relaxed);
}

extern "C" __attribute__((visibility("default"))) void joey64_gpu_note_submit(char kind, int result)
{
	Vulkan::JoeyGpuNote::submitted(kind, 1, VK_NULL_HANDLE, 0, result);
}

// device_lost: Vulkan itself said VK_ERROR_DEVICE_LOST, the only case the driver may be asked for its fault report in.
extern "C" __attribute__((visibility("default"))) int joey64_gpu_note_write(char *out, int size, int device_lost)
{
	int length = Vulkan::JoeyGpuNote::write(out, size, [](VkSemaphore semaphore, uint64_t *value) {
		if (!RDP::device)
			return false;
		const VkResult r = RDP::device->get_device_table().vkGetSemaphoreCounterValue(RDP::device->get_device(), semaphore, value);
		return r == VK_SUCCESS;
	});
	if (!RDP::device || length >= size - 1)
		return length;
	Vulkan::JoeyGpuNote::Text text{out, size, length};
	if (!RDP::device->get_device_features().fault_features.deviceFault)
	{
		text.put("driver's fault report: not offered\n");
		return text.length;
	}
	if (!device_lost || getenv("N64_GPU_LOST_TEST"))
	{
		text.put("driver's fault report: offered, not asked (the driver didn't say the device was lost)\n");
		return text.length;
	}
	VkDeviceFaultCountsEXT counts = { VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT };
	VkDeviceFaultInfoEXT info = { VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT };
	VkDeviceFaultAddressInfoEXT addresses[4] = {};
	VkDeviceFaultVendorInfoEXT vendor[4] = {};
	counts.addressInfoCount = counts.vendorInfoCount = 4;
	info.pAddressInfos = addresses;
	info.pVendorInfos = vendor;
	const VkResult r = RDP::device->get_device_table().vkGetDeviceFaultInfoEXT(RDP::device->get_device(), &counts, &info);
	text.put("driver's fault report (%d): %.200s\n", int(r), info.description);
	if (r >= 0)
	{
		for (uint32_t i = 0; i < counts.addressInfoCount && i < 4; i++)
			text.put("fault address: type %d, 0x%llx, precision 0x%llx\n", int(addresses[i].addressType),
			    (unsigned long long)addresses[i].reportedAddress, (unsigned long long)addresses[i].addressPrecision);
		for (uint32_t i = 0; i < counts.vendorInfoCount && i < 4; i++)
			text.put("fault detail: %.120s, code 0x%llx, data 0x%llx\n", vendor[i].description,
			    (unsigned long long)vendor[i].vendorFaultCode, (unsigned long long)vendor[i].vendorFaultData);
	}
	return text.length;
}

// Joey64 DEV N64_GPU_TIME=1 (2026-12-05): nanoseconds the GPU has spent on the RDP's render passes since start, read
// from timestamps 2-3 frames late; 0 while the switch is off (azahar-rf deep dive idea 2: the app's performance hint).
extern "C" __attribute__((visibility("default"))) uint64_t joey64_rdp_gpu_ns()
{
	return RDP::joey_gpu_total_ns.load(std::memory_order_relaxed);
}

// Joey64 (2026-12-01): pipeline compiles running now (low 16 bits) and finished so far (the rest), for the app's GPU
// trial: no picture while the driver is still compiling isn't a failed driver (a first start with an empty cache).
extern "C" __attribute__((visibility("default"))) uint64_t joey64_rdp_compiling()
{
	uint64_t running = uint64_t(Vulkan::joey_compiles_running.load(std::memory_order_relaxed)) & 0xffff;
	return (Vulkan::joey_compiles_done.load(std::memory_order_relaxed) << 16) | running;
}

// Joey64: renderers made so far. A change of resolution in play makes one, and its threads start on the emulation thread's
// own core until the app moves them: seeing this go up, it does so at once.
extern "C" __attribute__((visibility("default"))) uint32_t joey64_rdp_renderers()
{
	return ::RDP::renderers_made.load(std::memory_order_relaxed);
}

// Joey64: changes of resolution in play so far. The states the frontend keeps for run-ahead have the RDP's own part in the
// renderer (parallel_ra_state_slot), so those from before one are of no use.
extern "C" __attribute__((visibility("default"))) uint32_t joey64_rdp_switches()
{
	return ::RDP::switches_made.load(std::memory_order_relaxed);
}

// Joey64: the scale the picture just handed over (set_image) was drawn at, across | down << 4. Right inside set_image only: the
// option may already be another one (SwitchWait), and the change comes right after the last picture at the one before.
extern "C" __attribute__((visibility("default"))) uint32_t joey64_rdp_picture_scale()
{
	const RDP::Upscale s(::RDP::drawn_upscaling());
	return s.x | s.y << 4;
}

// Joey64: 1 while the game is still drawn at another resolution than the option's, as last read: what goes with the resolution
// (the VI filters) changes when this ends. Emulation thread, between frames.
extern "C" __attribute__((visibility("default"))) int joey64_rdp_switch_pending()
{
	return ::RDP::upscaling != ::RDP::drawn_upscaling();
}

// Joey64: 1: a new resolution waits for its shaders, with the picture going on at the one before (SwitchWait). 0: at once, for
// fast-forward's own steps, which judge the speed right after. Off until the app says so.
extern "C" __attribute__((visibility("default"))) void joey64_rdp_switch_wait(int on)
{
	::RDP::SwitchWait::wanted.store(on != 0, std::memory_order_relaxed);
	::RDP::seen_shaders.on.store(on != 0, std::memory_order_relaxed);
}

// Joey64: the texture pack of the running game, taken in between two frames. dir, warm and mb as N64_RDP_TEXPACK, _WARM and
// _MB; the same dir again reads its files again. The caller has checked that the pack loads. Returns the ask's number.
extern "C" __attribute__((visibility("default"))) uint32_t joey64_rdp_texpack_set(const char *dir, const char *warm, unsigned mb)
{
	using namespace RDP::TexPack;
	std::lock_guard<std::mutex> l(pick_lock);
	pick_next.given = true;
	pick_next.dir = dir ? dir : "";
	pick_next.warm = warm ? warm : "";
	pick_next.mb = mb;
	pick_next.shown = true;
	pick_other = true;
	return pick_asked.fetch_add(1, std::memory_order_release) + 1;
}

// Joey64: 0: the game's own textures, with the pack kept in memory. 1: the pack again. Returns the ask's number.
extern "C" __attribute__((visibility("default"))) uint32_t joey64_rdp_texpack_show(int on)
{
	using namespace RDP::TexPack;
	std::lock_guard<std::mutex> l(pick_lock);
	pick_next.shown = on != 0;
	return pick_asked.fetch_add(1, std::memory_order_release) + 1;
}

// Joey64: out[0]: 0 no pack loaded, 1 its index is being read, 2 it is in, 3 it couldn't be read; [1] the last ask taken in;
// [2] of the [3] textures drawn in the last half second came from the pack; [4] draws of the last frame still waiting for
// theirs.
extern "C" __attribute__((visibility("default"))) void joey64_rdp_texpack_state(uint32_t *out)
{
	using namespace RDP::TexPack;
	out[1] = pick_done.load(std::memory_order_acquire); // first: the state read after it is that ask's or a later one's
	out[0] = uint32_t(now_state.load());
	const uint64_t counts = now_counts.load(std::memory_order_relaxed);
	out[2] = uint32_t(counts >> 32);
	out[3] = uint32_t(counts);
	out[4] = now_waiting.load(std::memory_order_relaxed);
}

// Joey64: the black border the game leaves around its picture (VI H_START/V_START), for the app to trim:
// left, top, right, bottom in ten thousandths of the full picture. All 0 when there is none (or on GLideN64).
extern "C" __attribute__((visibility("default"))) void joey64_vi_trim(int *out)
{
	for (int i = 0; i < 4; i++)
		out[i] = RDP::joey_vi_trim[i].load();
}
void parallel_audio_buffer_status(bool active, unsigned occupancy, bool underrun_likely)
{
	// Held until the next frame start takes it: a game that draws every second refresh can have its audio run dry
	// only in the refresh before the one its frames start in (MK64).
	const bool low = active && (occupancy <= 33 || underrun_likely);
#ifdef JOEY64_INTERP_TRACE
	RDP::Itp::Ahead::audio_low.store(low, std::memory_order_relaxed);
#endif
	if (low)
		RDP::FSkip::behind.store(true, std::memory_order_relaxed);
	RDP::FSkip::d_cb_calls++;
	if (active) RDP::FSkip::d_cb_active++;
	if (occupancy <= 33) RDP::FSkip::d_cb_low++;
	if (underrun_likely) RDP::FSkip::d_cb_dry++;
	if (occupancy < RDP::FSkip::d_cb_min.load()) RDP::FSkip::d_cb_min = occupancy;
}


#if defined(ANDROID)
#include <android/log.h>
static void joey_warm_log(enum retro_log_level level, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	__android_log_vprint(level >= RETRO_LOG_ERROR ? ANDROID_LOG_ERROR : level == RETRO_LOG_WARN ? ANDROID_LOG_WARN : ANDROID_LOG_INFO,
	                     "core", fmt, ap);
	va_end(ap);
}
#endif

// Joey64 (2026-12-17, pipeline warm-up, a part of the ROM import): with no game loaded,
// makes the Vulkan instance and device the way a game start does (the host's instance extensions, the core's
// application info and create_device, so the driver keys its cache entries the same), builds parallel-RDP's known
// pipelines and the records in [list_path] (a PRDPPIPE list, as parallel-rdp-pipelines-*.bin) at [scale] into the
// driver's pipeline cache, and writes it as <folder>/parallel-rdp-pipeline-cache-<uuid>.bin, the file a game start
// loads. A pipeline cache only skips compiles, so a game's output can't change. The caller sets the same GPU switches
// (environment) a game start would. Returns 0 built, 1 that driver's cache file was there already (nothing done unless
// [force]), negative on failure; [out] gets "uuid=<hex> ...".
extern "C" __attribute__((visibility("default"))) int joey64_rdp_warmup(PFN_vkGetInstanceProcAddr gipa, const char *folder,
                                                                         const char *list_path, unsigned scale, unsigned helpers,
                                                                         int force, char *out, unsigned out_len)
{
	using namespace RDP;
	auto t0 = std::chrono::steady_clock::now();
#define say(...) do { if (out && out_len) snprintf(out, out_len, __VA_ARGS__); } while (0)
#if defined(ANDROID)
	if (!log_cb)
		log_cb = joey_warm_log;
#endif
	if (!gipa || !folder)
		return -1;
	if (!Vulkan::Context::init_loader(gipa))
	{
		say("no loader");
		return -2;
	}
	auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
	if (!createInstance)
		return -2;
	// As VkContext::init: the core's application info, surface extensions.
	const char *inst_exts[] = { VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_android_surface" };
	VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
	ici.pApplicationInfo = parallel_get_application_info();
	ici.enabledExtensionCount = 2;
	ici.ppEnabledExtensionNames = inst_exts;
	VkInstance instance = VK_NULL_HANDLE;
	if (createInstance(&ici, nullptr, &instance) != VK_SUCCESS)
	{
		say("no instance");
		return -3;
	}
	auto destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
	auto enumGpus = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
	auto enumExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(gipa(instance, "vkEnumerateDeviceExtensionProperties"));
	auto destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(gipa(instance, "vkDestroyDevice"));
	bool display_timing = false;
	{
		uint32_t n = 1;
		VkPhysicalDevice first = VK_NULL_HANDLE;
		VkResult r = enumGpus ? enumGpus(instance, &n, &first) : VK_ERROR_INITIALIZATION_FAILED;
		if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && first && enumExts)
		{
			uint32_t en = 0;
			enumExts(first, nullptr, &en, nullptr);
			vector<VkExtensionProperties> avail(en);
			enumExts(first, nullptr, &en, avail.data());
			for (auto &e : avail)
				if (strcmp(e.extensionName, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME) == 0)
					display_timing = true;
		}
	}
	const char *dev_exts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME };
	VkPhysicalDeviceFeatures no_features = {};
	retro_vulkan_context ctx = {};
	if (!parallel_create_device(&ctx, instance, VK_NULL_HANDLE, VK_NULL_HANDLE, gipa, dev_exts, display_timing ? 2 : 1,
	                            nullptr, 0, &no_features))
	{
		destroyInstance(instance, nullptr);
		say("no device");
		return -4;
	}

	int result = 0;
	device.reset(new Device);
	device->set_context(*context);
	const auto &uuid = device->get_gpu_properties().pipelineCacheUUID;
	char hex[2 * VK_UUID_SIZE + 1];
	for (unsigned i = 0; i < VK_UUID_SIZE; ++i)
		snprintf(hex + 2 * i, 3, "%02x", uuid[i]);
	const string path = string(folder) + "/" + kPipelineCachePrefix + hex + ".bin";
	struct stat st;
	if (!device->can_persist_pipeline_cache())
	{
		say("uuid=%s cache-files-disabled", hex);
		result = 1;
	}
	else if (!force && stat(path.c_str(), &st) == 0 && st.st_size > 0)
	{
		say("uuid=%s there=%lld", hex, (long long)st.st_size);
		result = 1;
	}
	else
	{
		vector<uint8_t> data = force ? read_whole_file(path) : vector<uint8_t>();
		// A cache that can't be made stops the warm-up (rc -8): there is nothing to fill or save (scaling 02, poison).
		if (!device->init_pipeline_cache(data.empty() ? nullptr : data.data(), data.size()))
		{
			say("uuid=%s cache-init-failed", hex);
			result = -8;
		}
		else
		{
			device->init_frame_contexts(1);
			// 8 MB of RDRAM, aligned for host import as mupen64plus' own is (64 KiB).
			const unsigned rdram_size = 8 * 1024 * 1024;
			void *rdram = nullptr;
			// Joey64 (shader-prep 1221, idea 2): mapped, as mupen64plus' own is, not from the heap: Android 11+ tags heap
			// pointers, a tagged one doesn't import, and the warm-up then built the not-imported variants a game that does
			// import (our Turnip) never binds. N64_WARM_MMAP=0: from the heap, as before.
			static const bool warm_mmap = !(getenv("N64_WARM_MMAP") && getenv("N64_WARM_MMAP")[0] == '0');
			const size_t map_size = rdram_size + 64 * 1024;
			void *map = MAP_FAILED;
			if (warm_mmap)
			{
				map = mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				if (map != MAP_FAILED)
					rdram = reinterpret_cast<void *>((reinterpret_cast<uintptr_t>(map) + 0xffff) & ~uintptr_t(0xffff));
			}
			else if (posix_memalign(&rdram, 64 * 1024, rdram_size) != 0)
				rdram = nullptr;
			unsigned built = 0, urgent = 0, background = 0;
			bool no_pack = false; // asked for with the texture pack's programs, and they couldn't be made
			vector<PipelineRecord> records;
			// Joey64 (rf1-1217): list_path may name several lists joined by ':' (the shared common list, then the library's
			// per-game records); each is read and checked on its own, a damaged one is skipped, and a pipeline already listed
			// is not listed twice.
			{
				string all = list_path ? string(list_path) : string();
				std::unordered_map<uint64_t, bool> have;
				size_t at = 0, lists = 0;
				while (at <= all.size() && !all.empty())
				{
					size_t end = all.find(':', at);
					if (end == string::npos)
						end = all.size();
					vector<PipelineRecord> part;
					read_pipeline_list(all.substr(at, end - at), part);
					lists += part.empty() ? 0 : 1;
					for (auto &r : part)
						if (have.emplace(r.pipeline_hash, true).second)
							records.push_back(r);
					at = end + 1;
				}
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: warm-up list: %u records from %u lists.\n", unsigned(records.size()), unsigned(lists));
			}
			if (rdram)
			{
				memset(rdram, 0, rdram_size);
				CommandProcessorFlags flags = upscale_flags(scale);
				// Joey64 (rf1-1217): read back as Joey64 plays (the app sets super-sampled read back on for every game; this
				// process never gets the core options), and the read-back passes in the known set. N64_WARM_SSRB=0: as before.
				static const bool ssrb_as_app = !(getenv("N64_WARM_SSRB") && getenv("N64_WARM_SSRB")[0] == '0');
				if (scale > 1 && (super_sampled_read_back || ssrb_as_app))
					flags |= COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_READ_BACK_BIT;
				if (super_sampled_dither)
					flags |= COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_DITHER_BIT;
				RDP::joey_known_extended = ssrb_as_app;
				{
					unique_ptr<CommandProcessor> proc(new CommandProcessor(*device, rdram, 0, rdram_size, rdram_size / 2, flags));
					// Warning level: the Duo's log filter drops info lines.
					log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: warm-up RDRAM %s, %s.\n", warm_mmap ? "mapped" : "from the heap",
					       proc->forwarding_possible() ? "copied (not imported)" : "imported");
					if (proc->device_is_supported())
					{
						send_quirks(*proc);
						const char *with_pack = getenv("N64_WARM_TEXPACK");
						// 2 adds the pack's general rasterizers to the ordinary warm-up.
						// Keep the stock programs and the game's learned list in that case.
						if (with_pack && (with_pack[0] == '1' || with_pack[0] == '2') &&
						    !proc->enable_texpack_programs(with_pack[0] == '2'))
						{
							no_pack = with_pack[0] == '1';
							log_cb(RETRO_LOG_WARN, "paraLLEl-RDP: warm-up: no texture pack programs here.\n");
						}
						// Joey64 (2026-12-19, launch handoff): the stop ask's save, while builds may still run (the game's
						// own periodic save reads the cache the same way). The size can grow between the two calls: retried.
						RDP::joey_warm_checkpoint = [&]() {
							const auto c0 = std::chrono::steady_clock::now();
							for (int tries = 0; tries < 5; tries++)
							{
								size_t size = device->get_pipeline_cache_size();
								vector<uint8_t> blob(size);
								if (!size || !device->get_pipeline_cache_data(blob.data(), size))
									continue;
								string tmp = path + ".tmp";
								FILE *f = fopen(tmp.c_str(), "wb");
								bool ok = f && fwrite(blob.data(), 1, size, f) == size;
								if (f)
									ok = close_synced(f) && ok;
								if (ok && rename(tmp.c_str(), path.c_str()) == 0)
								{
									say("uuid=%s checkpoint=%u", hex, unsigned(size));
									log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: warm-up stopped early: cache saved, %u bytes, %.0f ms.\n", unsigned(size),
									       std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count());
									return true;
								}
								remove(tmp.c_str());
							}
							return false;
						};
						// Joey64 (2026-12-19, S1 checkpoint, CX-1219-029): the snap programs S1 added come after a save of
						// everything else, so a game start that kills this process during them (the RG477M's 4.3-6.3 s window)
						// still finds the cache the warm-up had before S1. N64_WARM_SNAP_CHECKPOINT=0: one phase, as S1.
						static const bool checkpoint = !(getenv("N64_WARM_SNAP_CHECKPOINT") && getenv("N64_WARM_SNAP_CHECKPOINT")[0] == '0');
						RDP::joey_snap_phase = checkpoint ? 0 : 1;
						proc->build_pipelines_ahead(records.data(), records.size(), urgent, background);
						built = proc->wait_all_pipelines(helpers);
						// Combined with the launch handoff: a warm-up stopped in phase 1 (its stop ask saved what was built) doesn't
						// go on to the snap programs.
						if (checkpoint && scale > 1 && !RDP::joey_warm_was_stopped())
						{
							const auto c0 = std::chrono::steady_clock::now();
							size_t size = device->get_pipeline_cache_size();
							vector<uint8_t> blob(size);
							string tmp = path + ".tmp";
							FILE *f = size && device->get_pipeline_cache_data(blob.data(), size) ? fopen(tmp.c_str(), "wb") : nullptr;
							bool ok = f && fwrite(blob.data(), 1, size, f) == size;
							if (f)
								ok = close_synced(f) && ok;
							const double ckms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
							if (ok && rename(tmp.c_str(), path.c_str()) == 0)
							{
								RDP::joey_warm_ckpt_ready.store(true, std::memory_order_release);
								log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: warm-up checkpoint before the snap programs: %u pipelines, %u bytes, %.0f ms.\n",
								       built, unsigned(size), ckms);
							}
							else
							{
								remove(tmp.c_str());
								log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: warm-up checkpoint before the snap programs failed (%.0f ms): a stop saves the cache itself.\n", ckms);
							}
							unsigned u2 = 0, b2 = 0;
							RDP::joey_snap_phase = 2;
							// A stop asked during the save above: no snap builds, the wait only takes the stop (saved, rc 3).
							if (!RDP::joey_warm_stop_was_asked())
								proc->build_pipelines_ahead(nullptr, 0, u2, b2);
							else
								RDP::joey_warm_more.store(0);
							built = proc->wait_all_pipelines(helpers);
							urgent += u2; background += b2;
						}
						RDP::joey_snap_phase = 1;
						RDP::joey_warm_checkpoint = nullptr;
						RDP::joey_warm_ckpt_ready.store(false, std::memory_order_release);
					}
					else
						result = -5;
				}
				device->wait_idle();
			}
			else
				result = -6;
			if (result == 0)
			{
				size_t size = device->get_pipeline_cache_size();
				vector<uint8_t> blob(size);
				string tmp = path + ".tmp";
				FILE *f = size && device->get_pipeline_cache_data(blob.data(), size) ? fopen(tmp.c_str(), "wb") : nullptr;
				bool ok = f && fwrite(blob.data(), 1, size, f) == size;
				if (f)
					ok = close_synced(f) && ok;
				if (ok && rename(tmp.c_str(), path.c_str()) == 0)
					prune_pipeline_caches(folder, path);
				else
				{
					remove(tmp.c_str());
					result = -7;
				}
				// Joey64 (2026-12-19, launch handoff): stopped early for a game start, what was built is saved: rc 3, so the
				// app doesn't count the run as done and the next library kick builds the rest.
				if (result == 0 && RDP::joey_warm_was_stopped())
					result = 3;
				// What was built is saved, but the setup asked for isn't: a failure, which the app tries again.
				if (result == 0 && no_pack)
					result = -9;
				double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
				say("uuid=%s built=%u list=%u queued=%u bytes=%u ms=%.0f%s", hex, built, unsigned(records.size()),
				    urgent + background, unsigned(size), ms, result == 3 ? " stopped" : "");
				log_cb(RETRO_LOG_INFO, "paraLLEl-RDP: warm-up %s: %u pipelines (%u listed), %u bytes, %.0f ms.\n", hex, built,
				       unsigned(records.size()), unsigned(size), ms);
			}
			if (map != MAP_FAILED)
				munmap(map, map_size);
			else
				free(rdram);
		}
	}
	if (!close_device())
		return -4;
	if (destroyDevice && ctx.device)
		destroyDevice(ctx.device, nullptr);
	destroyInstance(instance, nullptr);
	return result;
#undef say
}

std::atomic<bool> joey_rg353p_launch{false};
extern "C" __attribute__((visibility("default"))) void joey64_rg353p_launch(unsigned enabled)
{
    joey_rg353p_launch.store(enabled == 1, std::memory_order_release);
}
