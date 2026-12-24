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
#include "shaders/sample_major.inc"
#include "shaders/any_scale.inc"

struct BankDevice
{
	Vulkan::Device &dev;
	bool use_planes;
	bool use_any;

	template <size_t N>
	static void swap(const ModulePair (&modules)[N], const uint32_t *&code, size_t &size)
	{
		for (const auto &m : modules)
			if (code == m.current && size == m.current_size)
			{
				code = m.planes;
				size = m.plane_size;
				return;
			}
	}

	void select(const uint32_t *&code, size_t &size) const
	{
		if (use_any)
			swap(any_modules, code, size);
		else if (use_planes)
			swap(sample_modules, code, size);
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
};
}
}
