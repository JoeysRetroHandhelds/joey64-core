// Joey64 (2026-12-08): waits that don't give up early.
//
// A wait for a fence or timeline value with no timeout can still come back before the GPU is done: on the RK3566's
// Mali-G52 (and the Flip's Mali, 2026-11-17) a signal landing in the waiting thread, such as the stutter monitor's
// SIGPROF sample, makes the driver return VK_TIMEOUT at once. Device::PerFrame::begin didn't check, so it reset the
// frame's fences and command pools while the GPU still ran them; Donkey Kong 64 at 2x on the RG353P lost the GPU
// 14-32 s in (validation: "vkResetCommandPool(): VkCommandBuffer ... is in use" a few seconds before). These wait again
// until the work is done or about 10 s have gone by. Only VK_TIMEOUT is waited again; any other result (device lost,
// out of memory, a driver-specific code) goes back to the caller at once.
#pragma once

#include "vulkan_headers.hpp"
#include "logging.hpp"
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

static inline VkResult joey_wait_fences(const VolkDeviceTable &table, VkDevice device, uint32_t count,
                                        const VkFence *fences)
{
	const uint64_t start = joey_wait_retry_now_ns();
	unsigned tries = 0;
	VkResult first = VK_SUCCESS;
	for (;;)
	{
		VkResult r = table.vkWaitForFences(device, count, fences, VK_TRUE, UINT64_MAX);
		if (tries == 0)
			first = r;
		tries++;
		if (r != VK_TIMEOUT || joey_wait_retry_now_ns() - start > 10000000000ull)
		{
			if (tries > 1)
				joey_wait_retry_note("vkWaitForFences", first, r, tries);
			return r;
		}
	}
}

static inline VkResult joey_wait_semaphores(const VolkDeviceTable &table, VkDevice device,
                                            const VkSemaphoreWaitInfo *info)
{
	const uint64_t start = joey_wait_retry_now_ns();
	unsigned tries = 0;
	VkResult first = VK_SUCCESS;
	for (;;)
	{
		VkResult r = table.vkWaitSemaphores(device, info, UINT64_MAX);
		if (tries == 0)
			first = r;
		tries++;
		if (r != VK_TIMEOUT || joey_wait_retry_now_ns() - start > 10000000000ull)
		{
			if (tries > 1)
				joey_wait_retry_note("vkWaitSemaphores", first, r, tries);
			return r;
		}
	}
}
}
