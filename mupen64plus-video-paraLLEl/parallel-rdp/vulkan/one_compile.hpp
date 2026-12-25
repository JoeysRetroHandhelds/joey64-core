#pragma once

// Joey64: PowerVR's driver crashes, or draws garbage, when shader modules and pipelines are made on several threads at
// once (PPSSPP's PVR_SHADER_COMPILE_RACE: a lock over the pipelines alone changed nothing, one over both did). On that
// vendor every such call, and the pipeline cache's own, goes through one lock here. N64_VK_ONE_COMPILE=1 turns it on
// for any GPU (a test switch), =0 off.

#include "vulkan_headers.hpp"
#include "logging.hpp"
#include <stdint.h>
#include <stdlib.h>
#include <condition_variable>
#include <mutex>

namespace joey_one_compile
{
// First come, first served: with a plain mutex a thread that builds one pipeline after another can keep the emulation
// thread out. Nothing else is locked while it is held.
class Line
{
public:
	void lock()
	{
		std::unique_lock<std::mutex> holder{m};
		const uint64_t mine = next++;
		calls++;
		const bool busy = mine != now;
		if (busy)
			waits++;
		const uint64_t w = waits, c = calls;
		turn.wait(holder, [&] { return now == mine; });
		if (busy && (w == 1 || w == 10 || w == 100 || w == 1000))
			LOGI("one compile at a time: %llu of %llu calls waited for another.\n", (unsigned long long)w,
			     (unsigned long long)c);
	}
	bool try_lock()
	{
		std::lock_guard<std::mutex> holder{m};
		if (next != now)
			return false;
		next++;
		calls++;
		return true;
	}
	void unlock()
	{
		{
			std::lock_guard<std::mutex> holder{m};
			now++;
		}
		turn.notify_all();
	}

private:
	std::mutex m;
	std::condition_variable turn;
	uint64_t next = 0, now = 0, calls = 0, waits = 0;
};

inline Line &line()
{
	static Line l;
	return l;
}

inline bool wanted(uint32_t vendor)
{
	const char *e = getenv("N64_VK_ONE_COMPILE");
	return e && *e ? *e != '0' : vendor == 0x1010;
}

// Whether this GPU has it on (set when the device is made): more compile threads would only stand in line.
inline bool &on()
{
	static bool b = false;
	return b;
}

struct Calls
{
	PFN_vkCreateShaderModule module = nullptr;
	PFN_vkCreateComputePipelines compute = nullptr;
	PFN_vkCreateGraphicsPipelines graphics = nullptr;
	PFN_vkCreatePipelineCache cache = nullptr;
	PFN_vkGetPipelineCacheData cache_data = nullptr;
};

inline Calls &real()
{
	static Calls c;
	return c;
}

inline VKAPI_ATTR VkResult VKAPI_CALL create_module(VkDevice d, const VkShaderModuleCreateInfo *i,
                                                    const VkAllocationCallbacks *a, VkShaderModule *o)
{
	std::lock_guard<Line> holder{line()};
	return real().module(d, i, a, o);
}

// Asked only for what needs no compile (the caller goes on without it otherwise): "it would" rather than a wait.
template <typename Info>
inline bool no_wait(uint32_t n, const Info *infos)
{
	for (uint32_t i = 0; i < n; i++)
		if (!(infos[i].flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT))
			return false;
	return n != 0;
}

template <typename Info, typename Call>
inline VkResult create_pipelines(Call call, VkDevice d, VkPipelineCache c, uint32_t n, const Info *infos,
                                 const VkAllocationCallbacks *a, VkPipeline *o)
{
	if (no_wait(n, infos))
	{
		if (!line().try_lock())
		{
			for (uint32_t i = 0; i < n; i++)
				o[i] = VK_NULL_HANDLE;
			return VK_PIPELINE_COMPILE_REQUIRED;
		}
		std::lock_guard<Line> holder{line(), std::adopt_lock};
		return call(d, c, n, infos, a, o);
	}
	std::lock_guard<Line> holder{line()};
	return call(d, c, n, infos, a, o);
}

inline VKAPI_ATTR VkResult VKAPI_CALL create_compute(VkDevice d, VkPipelineCache c, uint32_t n,
                                                     const VkComputePipelineCreateInfo *i,
                                                     const VkAllocationCallbacks *a, VkPipeline *o)
{
	return create_pipelines(real().compute, d, c, n, i, a, o);
}

inline VKAPI_ATTR VkResult VKAPI_CALL create_graphics(VkDevice d, VkPipelineCache c, uint32_t n,
                                                      const VkGraphicsPipelineCreateInfo *i,
                                                      const VkAllocationCallbacks *a, VkPipeline *o)
{
	return create_pipelines(real().graphics, d, c, n, i, a, o);
}

inline VKAPI_ATTR VkResult VKAPI_CALL create_cache(VkDevice d, const VkPipelineCacheCreateInfo *i,
                                                   const VkAllocationCallbacks *a, VkPipelineCache *o)
{
	std::lock_guard<Line> holder{line()};
	return real().cache(d, i, a, o);
}

inline VKAPI_ATTR VkResult VKAPI_CALL cache_data(VkDevice d, VkPipelineCache c, size_t *size, void *data)
{
	std::lock_guard<Line> holder{line()};
	return real().cache_data(d, c, size, data);
}
}
