// Joey64 (2026-12-08): waits that don't give up early.
//
// A wait for a fence or timeline value with no timeout can still come back before the GPU is done: on the RK3566's
// Mali-G52 (and the Flip's Mali, 2026-11-17) a signal landing in the waiting thread, such as the stutter monitor's
// SIGPROF sample, makes the driver return VK_TIMEOUT at once. Device::PerFrame::begin didn't check, so it reset the
// frame's fences and command pools while the GPU still ran them; Donkey Kong 64 at 2x on the RG353P lost the GPU
// 14-32 s in (validation: "vkResetCommandPool(): VkCommandBuffer ... is in use" a few seconds before). These wait again
// until the work is done or about 10 s have gone by. Only VK_TIMEOUT is waited again; any other result (device lost,
// out of memory, a driver-specific code) goes back to the caller at once.
//
// 2026-12-25: a GPU that never answers. A refused submit leaves a fence nobody signals, and a stalled GPU (an old Mali-G72
// driver) one that stays unsignalled; a wait without an end then held the game for good, its saves and all. The waits now
// go in steps of a second at most, and after 5 s of them, or a submit refused with device lost, the GPU counts as lost:
// every later wait returns at once and the frontend is told (joey64_rdp_gpu_lost), which closes the game the way it does
// when its own work isn't answered. A step never counts for more than its second, so an app frozen in the background in
// the middle of a wait doesn't count as a lost GPU. A wait that fails with an error is only passed on: that driver went
// on drawing for minutes after some. Dev: N64_GPU_LOST=0 waits without an end, as before; N64_GPU_LOST_TEST=refuse:<n>
// or stall:<n> refuses or swallows every submit after the first n.
#pragma once

#include "vulkan_headers.hpp"
#include "logging.hpp"
#include "joey_gpu_note.hpp"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <atomic>

namespace Vulkan
{
static inline uint64_t joey_wait_retry_now_ns()
{
	timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

// first = what the driver's first wait returned, r = the last one (0 = done).
static inline void joey_wait_retry_note(const char *what, VkResult first, VkResult r, unsigned tries)
{
	static std::atomic<unsigned> noted{0};
	const unsigned k = noted.fetch_add(1, std::memory_order_relaxed);
	if (k < 5 || (k & 1023) == 0)
		LOGW("Joey64: %s came back early (%d) before the GPU was done; waited again: %d after %u tries (%u so far).\n",
		     what, int(first), int(r), tries, k + 1);
}

// 0 = fine, else why it counts as lost: 1 a submit was refused, 2 a wait ran out.
inline std::atomic<int> &joey_gpu_lost()
{
	static std::atomic<int> lost{0};
	return lost;
}

static inline bool joey_gpu_lost_on()
{
	static const bool on = []() {
		const char *e = getenv("N64_GPU_LOST");
		return !(e && e[0] == '0');
	}();
	return on;
}

static inline void joey_note_gpu_lost(int why, const char *what, VkResult r)
{
	if (joey_gpu_lost_on() && !joey_gpu_lost().exchange(why))
		LOGE("Joey64: the GPU is lost: %s (%d).\n", what, int(r));
}

// A wait or submit that failed: the first few and every 1024th in the log, with the code.
static inline bool joey_log_gpu_failure()
{
	static std::atomic<unsigned> seen{0};
	const unsigned k = seen.fetch_add(1, std::memory_order_relaxed);
	return k < 5 || (k & 1023) == 0;
}

// Dev N64_GPU_LOST_TEST: what this submit should do. 0 = as always, 1 = refused, 2 = swallowed.
static inline int joey_test_submit()
{
	static const char *mode = getenv("N64_GPU_LOST_TEST");
	if (!mode)
		return 0;
	static const char *colon = strchr(mode, ':');
	static const unsigned after = colon ? unsigned(atoi(colon + 1)) : 600;
	static std::atomic<unsigned> n{0};
	if (n.fetch_add(1, std::memory_order_relaxed) < after)
		return 0;
	return mode[0] == 's' ? 2 : 1;
}

// wait(timeout) until the driver says something else than VK_TIMEOUT, or the GPU counts as lost.
template <typename Wait>
static inline VkResult joey_wait_done(const char *what, const Wait &wait)
{
	constexpr uint64_t Step = 1000000000ull;
	const bool bounded = joey_gpu_lost_on();
	if (bounded && joey_gpu_lost().load(std::memory_order_relaxed))
		return VK_ERROR_DEVICE_LOST;

	const uint64_t start = joey_wait_retry_now_ns();
	uint64_t from = start, waited = 0;
	unsigned tries = 0, early = 0;
	VkResult first = VK_SUCCESS, r;
	for (;;)
	{
		r = wait(bounded ? Step : UINT64_MAX);
		if (tries++ == 0)
			first = r;
		if (r != VK_TIMEOUT)
			break;
		const uint64_t now = joey_wait_retry_now_ns();
		const uint64_t took = now - from;
		from = now;
		if (!bounded || took < Step * 9 / 10)
			early++;
		if (!bounded)
		{
			if (now - start > 10000000000ull)
				break;
			continue;
		}
		waited += took < Step ? took : Step;
		if (waited >= 5 * Step)
			joey_note_gpu_lost(2, "its work wasn't done in 5 s", r);
		if (joey_gpu_lost().load(std::memory_order_relaxed))
		{
			r = VK_ERROR_DEVICE_LOST;
			break;
		}
	}
	if (early)
		joey_wait_retry_note(what, first, r, tries);
	// The longest wait so far, from a quarter of a second: how close a healthy game comes to the 5 s.
	static std::atomic<uint64_t> longest{250000000ull};
	const uint64_t whole = joey_wait_retry_now_ns() - start;
	if (whole > longest.load(std::memory_order_relaxed))
	{
		longest.store(whole, std::memory_order_relaxed);
		LOGI("Joey64: longest wait for the GPU so far: %.0f ms (%s).\n", whole * 1e-6, what);
	}
	return r;
}

static inline VkResult joey_wait_fences(const VolkDeviceTable &table, VkDevice device, uint32_t count,
                                        const VkFence *fences)
{
	const VkResult r = joey_wait_done("vkWaitForFences", [&](uint64_t timeout) {
		return table.vkWaitForFences(device, count, fences, VK_TRUE, timeout);
	});
	if (r == VK_SUCCESS)
		for (uint32_t i = 0; i < count; i++)
			JoeyGpuNote::waited(fences[i]);
	return r;
}

static inline VkResult joey_wait_semaphores(const VolkDeviceTable &table, VkDevice device,
                                            const VkSemaphoreWaitInfo *info)
{
	const VkResult r = joey_wait_done("vkWaitSemaphores", [&](uint64_t timeout) {
		return table.vkWaitSemaphores(device, info, timeout);
	});
	if (r == VK_SUCCESS)
		for (uint32_t i = 0; i < info->semaphoreCount; i++)
			JoeyGpuNote::waited(info->pSemaphores[i], info->pValues[i]);
	return r;
}
}
