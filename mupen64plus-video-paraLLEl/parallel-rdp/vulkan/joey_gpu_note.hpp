// Joey64 (2026-12-25): what the GPU was doing when it was lost. A small ring of plain counters per submit and per pipeline built,
// filled without a lock or a Vulkan call; read once, when the GPU counts as lost (wait_retry.hpp), to write one short block to
// the log: the last submits and the first that never finished, and the pipelines of the last seconds.
#pragma once

#include "vulkan_headers.hpp"
#include <atomic>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

namespace Vulkan
{
namespace JoeyGpuNote
{
enum { Submits = 64, Pipelines = 32, Timelines = 4 };

static inline uint64_t now_ns()
{
	timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
}

// Work recorded since the last submit. Reset by the submit that takes it along; a few counts may land in the next one.
struct Work
{
	std::atomic<uint32_t> passes{0}, passes_upscaled{0}, triangles{0}, tiles{0}, pictures{0}, textures{0}, kept{0};
};
inline Work &work() { static Work w; return w; }

struct Submit
{
	std::atomic<uint64_t> at{0};
	uint32_t number, frame;
	uint32_t passes, passes_upscaled, triangles, tiles, pictures, textures, kept, commands;
	VkSemaphore timeline;
	uint64_t value;
	std::atomic<VkFence> fence; // without timeline semaphores (Vulkan 1.1)
	int result;
	char owner; // 'c' the core, 'p' the frontend's picture, 's' its frame that isn't shown, 'i' in-between pictures
};
struct Pipeline
{
	std::atomic<uint64_t> done{0};
	uint32_t us;
	bool compute;
};
// The highest value a wait saw a timeline reach: a lost device may refuse to tell its counter.
struct Timeline
{
	std::atomic<VkSemaphore> semaphore{VK_NULL_HANDLE};
	std::atomic<uint64_t> value{0};
};
struct Ring
{
	Timeline timelines[Timelines];
	Submit submits[Submits];
	Pipeline pipelines[Pipelines];
	std::atomic<uint32_t> submitted{0}, built{0}, frame{0};
	std::atomic<uint32_t> fenced{0}; // the newest submit whose fence a wait saw signalled: it and all before it are done
	std::atomic<int> building{0};
	std::atomic<uint64_t> building_since{0};
};
inline Ring &ring() { static Ring r; return r; }

static inline void submitted(char owner, uint32_t commands, VkSemaphore timeline, uint64_t value, int result, VkFence fence = VK_NULL_HANDLE)
{
	Ring &r = ring();
	const uint32_t n = r.submitted.fetch_add(1, std::memory_order_relaxed);
	Submit &s = r.submits[n % Submits];
	s.number = n + 1;
	s.frame = r.frame.load(std::memory_order_relaxed);
	s.owner = owner;
	s.commands = commands;
	s.timeline = timeline;
	s.value = value;
	s.fence.store(fence, std::memory_order_relaxed);
	s.result = result;
	s.passes = s.passes_upscaled = s.triangles = s.tiles = s.pictures = s.textures = s.kept = 0;
	if (owner == 'c')
	{
		Work &w = work();
		s.passes = w.passes.exchange(0, std::memory_order_relaxed);
		s.passes_upscaled = w.passes_upscaled.exchange(0, std::memory_order_relaxed);
		s.triangles = w.triangles.exchange(0, std::memory_order_relaxed);
		s.tiles = w.tiles.exchange(0, std::memory_order_relaxed);
		s.pictures = w.pictures.exchange(0, std::memory_order_relaxed);
		s.textures = w.textures.exchange(0, std::memory_order_relaxed);
		s.kept = w.kept.exchange(0, std::memory_order_relaxed);
	}
	s.at.store(now_ns(), std::memory_order_release);
}

static inline void waited(VkFence fence)
{
	Ring &r = ring();
	const uint32_t total = r.submitted.load(std::memory_order_acquire);
	for (uint32_t i = total; i > 0 && i + Submits > total; i--)
	{
		if (r.submits[(i - 1) % Submits].fence.load(std::memory_order_relaxed) != fence)
			continue;
		if (r.fenced.load(std::memory_order_relaxed) < i)
			r.fenced.store(i, std::memory_order_relaxed);
		return;
	}
}

static inline void waited(VkSemaphore semaphore, uint64_t value)
{
	for (auto &t : ring().timelines)
	{
		VkSemaphore none = VK_NULL_HANDLE;
		if (t.semaphore.load(std::memory_order_relaxed) == semaphore ||
		    t.semaphore.compare_exchange_strong(none, semaphore, std::memory_order_relaxed) || none == semaphore)
		{
			if (t.value.load(std::memory_order_relaxed) < value)
				t.value.store(value, std::memory_order_relaxed);
			return;
		}
	}
}

struct Building
{
	explicit Building(bool compute_) : compute(compute_), start(now_ns())
	{
		if (ring().building.fetch_add(1, std::memory_order_relaxed) == 0)
			ring().building_since.store(start, std::memory_order_relaxed);
	}
	~Building()
	{
		Ring &r = ring();
		r.building.fetch_sub(1, std::memory_order_relaxed);
		const uint64_t end = now_ns();
		Pipeline &p = r.pipelines[r.built.fetch_add(1, std::memory_order_relaxed) % Pipelines];
		p.us = uint32_t((end - start) / 1000);
		p.compute = compute;
		p.done.store(end, std::memory_order_release);
	}
	bool compute;
	uint64_t start;
};

struct Text
{
	char *out;
	int size, length;
	__attribute__((format(printf, 2, 3))) void put(const char *format, ...)
	{
		if (length >= size - 1)
			return;
		va_list va;
		va_start(va, format);
		const int k = vsnprintf(out + length, size_t(size - length), format, va);
		va_end(va);
		length += k < 0 ? 0 : k;
		if (length > size - 1)
			length = size - 1;
	}
};

// 1 done, 0 not done, -1 refused, -2 not seen done (the driver didn't tell), -3 one of the frontend's own.
template <typename Query>
static inline int state(const Submit &s, const Query &query)
{
	if (s.result != 0)
		return -1;
	if (s.owner != 'c')
		return -3;
	if (s.number <= ring().fenced.load(std::memory_order_relaxed))
		return 1;
	if (s.timeline == VK_NULL_HANDLE)
		return -2;
	for (auto &t : ring().timelines)
		if (t.semaphore.load(std::memory_order_relaxed) == s.timeline && t.value.load(std::memory_order_relaxed) >= s.value)
			return 1;
	uint64_t value = 0;
	if (!query(s.timeline, &value))
		return -2;
	return value >= s.value ? 1 : 0;
}

// The block: the first submit that never finished with the two before it and the one after, then the last five; and the
// pipelines. query(semaphore, &value) reads a timeline's counter, false = the driver didn't tell. Returns the length written.
template <typename Query>
static inline int write(char *out, int size, const Query &query)
{
	Ring &r = ring();
	const uint64_t now = now_ns();
	Text text{out, size, 0};

	const uint32_t total = r.submitted.load(std::memory_order_relaxed);
	const uint32_t oldest = total > Submits ? total - Submits : 0;
	// a refused submit is the first cause: what went before may just not be finished yet
	uint32_t stuck = total;
	for (uint32_t i = oldest; i < total && stuck == total; i++)
		if (r.submits[i % Submits].number == i + 1 && r.submits[i % Submits].result != 0)
			stuck = i;
	for (uint32_t i = oldest; i < total && stuck == total; i++)
	{
		const Submit &s = r.submits[i % Submits];
		if (s.number == i + 1 && s.at.load(std::memory_order_acquire))
		{
			const int st = state(s, query);
			if (st <= 0 && st != -3)
				stuck = i;
		}
	}
	for (uint32_t i = oldest; i < total; i++)
	{
		const Submit &s = r.submits[i % Submits];
		const uint64_t at = s.at.load(std::memory_order_acquire);
		if (s.number != i + 1 || !at || !(i + 5 >= total || (i + 2 >= stuck && i <= stuck + 1)))
			continue;
		text.put("submit %u, frame %u, %.0f ms ago: ", s.number, s.frame, double(now - at) / 1e6);
		if (s.owner == 'c')
		{
			if (s.passes + s.passes_upscaled)
				text.put("%u passes (%u upscaled), %u triangles, %u tiles, ", s.passes + s.passes_upscaled, s.passes_upscaled, s.triangles, s.tiles);
			if (s.pictures)
				text.put("%u pictures, ", s.pictures);
			if (s.textures)
				text.put("%u texture pack copies, ", s.textures);
			if (s.kept)
				text.put("%u run-ahead copies, ", s.kept);
			text.put("%u command buffers", s.commands);
		}
		else
			text.put("%s", s.owner == 'p' ? "picture to the screen" : s.owner == 's' ? "frame not shown" : "in-between pictures");
		const int st = state(s, query);
		text.put("%s%s\n", st == 1 ? ": done" : st == 0 ? ": NOT DONE" : st == -1 ? ": REFUSED" : st == -2 ? ": not seen done" : "",
		         i == stuck ? " (the first)" : "");
	}

	uint32_t recent = 0, longest = 0;
	const uint32_t built = r.built.load(std::memory_order_relaxed);
	for (uint32_t i = built > Pipelines ? built - Pipelines : 0; i < built; i++)
	{
		const Pipeline &p = r.pipelines[i % Pipelines];
		const uint64_t done = p.done.load(std::memory_order_acquire);
		if (done && now - done < 10000000000ull)
		{
			recent++;
			longest = p.us > longest ? p.us : longest;
		}
	}
	text.put("pipelines: %u built, %s%u in the last 10 s (longest %.1f ms), ", built, recent == Pipelines ? "at least " : "", recent, longest / 1e3);
	const int building = r.building.load(std::memory_order_relaxed);
	if (building > 0)
		text.put("%d being built now, since %.0f ms\n", building, double(now - r.building_since.load(std::memory_order_relaxed)) / 1e6);
	else
		text.put("none being built now\n");
	return text.length;
}
}
}
