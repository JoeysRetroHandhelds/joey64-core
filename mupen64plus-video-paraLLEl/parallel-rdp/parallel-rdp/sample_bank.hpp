#pragma once
// Include only in rdp_device.cpp, beside both generated shader banks.
// Redirect module requests before Granite hashes the code. This also covers VI,
// texture packs, and the independent pipeline preparation device.
namespace RDP
{
namespace
{
struct ModulePair
{
	const uint32_t *current;
	size_t current_size;
	const uint32_t *planes;
	size_t plane_size;
};
struct AnyModule
{
	const uint32_t *current;
	size_t current_size;
	size_t word; // in the unpacked modules
	size_t size;
};
#include "shaders/sample_major.inc"
#include "shaders/any_scale.inc"
#include "../../joey/fine_dither.inc"
#include "../../joey/simple_blend.inc"
#include "../../joey/depth_skip.inc"
#include "../../joey/sign_source.inc"

// Which sign_source.inc module takes the 1x rasterizer's place, or -1. [group]: the rasterizer in use (any_scale.py's
// order): 1 small arithmetic with 16-bit storage, 6 small arithmetic reading texel buffers.
static int sign_source_module(uint32_t vendor, const char *name, int group)
{
	const char *e = getenv("N64_RDP_SIGN_SOURCE");
	if (e && e[0] == '0')
		return -1;
	if (group == 1 && vendor == 0x13b5 && !strncmp(name, "Mali-G52", 8) && (!name[8] || name[8] == ' '))
		return 0;
	const int adreno = vendor == 0x5143 ? joey_adreno_model(name) : 0;
	return group == 6 && (adreno == 610 || adreno == 613) ? 1 : -1;
}

static std::vector<uint32_t> sign_source_code(int module, size_t &size)
{
	std::vector<uint32_t> all(sign_source_size / 4);
	if (ZSTD_decompress(all.data(), sign_source_size, sign_source_packed, sign_source_packed_size) != sign_source_size)
	{
		LOGE("The sign extension modules don't unpack.\n");
		return {};
	}
	const auto &m = sign_source_modules[module];
	size = m.size;
	return std::vector<uint32_t>(all.begin() + m.word, all.begin() + m.word + m.size / 4);
}

static const uint32_t *any_code()
{
	static const std::vector<uint32_t> code = [] {
		std::vector<uint32_t> c(any_size / 4);
		if (ZSTD_decompress(c.data(), any_size, any_packed, any_packed_size) != any_size)
		{
			LOGE("The any-scale shader modules don't unpack.\n");
			abort();
		}
		return c;
	}();
	return code.data();
}

struct BankDevice
{
	Vulkan::Device &dev;
	bool use_planes;
	bool use_any;

	void select(const uint32_t *&code, size_t &size) const
	{
		if (use_any)
		{
			for (const auto &m : any_modules)
				if (code == m.current && size == m.current_size)
				{
					code = any_code() + m.word;
					size = m.size;
					return;
				}
		}
		else if (use_planes)
		{
			for (const auto &m : sample_modules)
				if (code == m.current && size == m.current_size)
				{
					code = m.planes;
					size = m.plane_size;
					return;
				}
		}
	}

	Vulkan::Shader *request_shader(const uint32_t *code, size_t size, const Vulkan::ResourceLayout *layout)
	{
		select(code, size);
		return dev.request_shader(code, size, layout);
	}
	Vulkan::Program *request_program(const uint32_t *code, size_t size, const Vulkan::ResourceLayout *layout)
	{
		select(code, size);
		return dev.request_program(code, size, layout);
	}
	// A program that takes a bank program's place.
	Vulkan::Program *request_extra(AnyExtra extra, const uint32_t *code, size_t size, const Vulkan::ResourceLayout *layout)
	{
		if (use_any)
		{
			code = any_code() + any_extra[int(extra)].word;
			size = any_extra[int(extra)].size;
		}
		return dev.request_program(code, size, layout);
	}
};
}

const uint32_t *any_hide_binning(bool subgroup, bool no_small_storage, size_t &size)
{
	const auto &m = any_extra[int(AnyExtra::HideBinning00) + (subgroup ? 2 : 0) + (no_small_storage ? 1 : 0)];
	size = m.size;
	return any_code() + m.word;
}

// The upscaled passes' depth blend at 2x, 4x and 8x (joey/fine_dither.py). Kind 0 the bank's memory layout, 1 the
// sample-major one, 2 for passes the grouped rasterizer shaded.
const uint32_t *fine_dither_code(unsigned kind, unsigned storage, bool subgroup, size_t &size)
{
	static const std::vector<uint32_t> code = [] {
		std::vector<uint32_t> c(fine_size / 4);
		if (ZSTD_decompress(c.data(), fine_size, fine_packed, fine_packed_size) != fine_size)
		{
			LOGE("The upscaled depth blend modules don't unpack.\n");
			abort();
		}
		return c;
	}();
	const auto &m = fine_modules[kind][storage][subgroup ? 1 : 0];
	size = m.size;
	return code.data() + m.word;
}

// The same with the simple blends' own path (shaders/simple_blend.h).
const uint32_t *simple_blend_code(unsigned kind, unsigned storage, bool subgroup, size_t &size)
{
	static const std::vector<uint32_t> code = [] {
		std::vector<uint32_t> c(simple_size / 4);
		if (ZSTD_decompress(c.data(), simple_size, simple_packed, simple_packed_size) != simple_size)
		{
			LOGE("The simple blend modules don't unpack.\n");
			abort();
		}
		return c;
	}();
	const auto &m = simple_modules[kind][storage][subgroup ? 1 : 0];
	size = m.size;
	return code.data() + m.word;
}

// The same and the 1x programs, for passes that compare no depth (N64_RDP_DEPTH_SKIP_AT).
const uint32_t *depth_skip_code(unsigned kind, unsigned storage, bool subgroup, size_t &size)
{
	static const std::vector<uint32_t> code = [] {
		std::vector<uint32_t> c(depth_skip_size / 4);
		if (ZSTD_decompress(c.data(), depth_skip_size, depth_skip_packed, depth_skip_packed_size) != depth_skip_size)
		{
			LOGE("The depth skip modules don't unpack.\n");
			abort();
		}
		return c;
	}();
	const auto &m = depth_skip_modules[kind][storage][subgroup ? 1 : 0];
	size = m.size;
	return code.data() + m.word;
}

const uint32_t *any_lean_binning(bool hide, bool subgroup, bool no_small_storage, size_t &size)
{
	const auto &m = any_extra[int(AnyExtra::LeanBinning000) + (hide ? 4 : 0) + (subgroup ? 2 : 0) + (no_small_storage ? 1 : 0)];
	size = m.size;
	return any_code() + m.word;
}

const uint32_t *any_cover_binning(bool subgroup, bool no_small_storage, size_t &size)
{
	const auto &m = any_extra[int(AnyExtra::CoverBinning00) + (subgroup ? 2 : 0) + (no_small_storage ? 1 : 0)];
	size = m.size;
	return any_code() + m.word;
}

const uint32_t *any_vi_scale_one(size_t &size)
{
	const auto &m = any_extra[int(AnyExtra::ViScaleOne)];
	size = m.size;
	return any_code() + m.word;
}
}
