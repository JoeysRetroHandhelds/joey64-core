// Joey64 is GPL-3.0-or-later.
// Packed shading at 1x (joey/pack.py): the binning's tile records of a raster state become
// a list of their covered 4x2 blocks, and a group of 64 lanes shades eight blocks from any tiles. Every result goes to the
// slot it went to before, and blocks no span touches are marked uncovered by the list step, so depth and blending don't
// change. The GPU packs a state only where that takes clearly fewer groups (N64_PACK_LIMIT, in percent) and only once
// both programs are built; the others are drawn as before.
// On by itself on the Adreno 610 and 613 with Turnip, where it was measured (23 games without a frame limit: median +3.9% and +5.6%). N64_PACK=0 or 1 decides for any GPU.
void Renderer::init_pack(int module)
{
	pack_raster = nullptr;
	const char *e = getenv("N64_PACK"), *least = getenv("N64_PACK_MIN"), *every = getenv("N64_PACK_LOG"), *limit = getenv("N64_PACK_LIMIT");
	if (e && *e)
	{
		if (e[0] != '1')
			return;
	}
	else
	{
		const auto &gpu = device->get_gpu_properties();
		const int model = gpu.vendorID == 0x5143 ? joey_adreno_model(gpu.deviceName) : 0;
		if ((model != 610 && model != 613) || device->get_device_features().driver_id != VK_DRIVER_ID_MESA_TURNIP)
			return;
	}
	if (module < 0 || caps.upscaling != 1 || caps.scale.any() || caps.ubershader || half_tiles() || debug_channel || !joey_work_packed ||
	    !tile_work_list || !indirect_dispatch_buffer || Limits::MaxPrimitives > 1024 ||
	    ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8)
	{
		LOGI("packed shading: not used here\n");
		return;
	}
	pack_min = least ? unsigned(atoi(least)) : 0u;
	pack_limit = limit && atoi(limit) > 0 ? unsigned(atoi(limit)) : 80u;
	pack_every = every && atoi(every) > 0 ? unsigned(atoi(every)) : 3000u;

	std::vector<uint32_t> code(pack_size / 4);
	if (ZSTD_decompress(code.data(), pack_size, pack_packed, pack_packed_size) != pack_size)
	{
		LOGE("The packed shading modules don't unpack.\n");
		return;
	}
	const auto request = [&](unsigned i, const Vulkan::ResourceLayout &layout) -> Vulkan::Program * {
		auto *p = device->request_program(code.data() + pack_modules[i].word, pack_modules[i].size, &layout);
		return p && p->get_shader(Vulkan::ShaderStage::Compute)->get_module() ? p : nullptr;
	};
	const auto buffers = [](Vulkan::ResourceLayout &layout, unsigned set, unsigned count) {
		layout.sets[set].storage_buffer_mask = (1u << count) - 1;
		for (unsigned b = 0; b < count; b++)
			layout.sets[set].array_size[b] = 1;
	};
	Vulkan::ResourceLayout args = {}, blocks = {};
	buffers(args, 0, 3);
	args.push_constant_size = 8;
	buffers(blocks, 0, 5);
	buffers(blocks, 1, 2);
	blocks.push_constant_size = 4;
	blocks.spec_constant_mask = 1;
	auto raster = shader_bank->rasterizer->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
	raster.sets[1].storage_buffer_mask |= 2;
	raster.sets[1].array_size[1] = 1;
	raster.push_constant_size = 4;
	pack_args = request(0, args);
	pack_blocks = request(1, blocks);
	auto *program = request(2 + unsigned(module), raster);

	Vulkan::BufferCreateInfo info = {};
	info.domain = Vulkan::BufferDomain::Device;
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
	info.size = 2 * PackPlainArgs;
	pack_groups = device->create_buffer(info);
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	info.size = tile_work_list->get_create_info().size / sizeof(TileRasterWork) * PackRecordBytes;
	pack_list = device->create_buffer(info);
	info.domain = Vulkan::BufferDomain::CachedCoherentHostPreferCached;
	info.size = sizeof(uint32_t) * PackReports * Limits::MaxStaticRasterizationStates;
	info.misc = Vulkan::BUFFER_MISC_ZERO_INITIALIZE_BIT;
	const VkDeviceSize list_size = pack_list ? pack_list->get_create_info().size : 0;
	pack_report = device->create_buffer(info);
	pack_skip.clear();
	memset(pack_asked, 0, sizeof(pack_asked));
	if (!pack_report || !pack_args || !pack_blocks || !program || !pack_groups || !pack_list)
	{
		LOGE("packed shading: failed, off\n");
		return;
	}
	device->tag_program(pack_args, "joey.pack_args");
	device->tag_program(pack_blocks, "joey.pack_blocks");
	device->tag_program(program, "joey.pack_rasterizer");
	pack_raster = program;
	LOGI("packed shading: on, module %d, list %.1f MB, from %u tiles\n", module, double(list_size) / (1024.0 * 1024.0), pack_min);
}

// Extend the same typed reads and 4x2 block lists to replacement images.
// pack_raster and texel_data together require module 1 at 1x, with small
// arithmetic and the 32-bit storage layout. N64_PACK=0 keeps the stock bank.
void Renderer::init_pack_image(const TexpackShaderBank &bank)
{
	const auto &gpu = device->get_gpu_properties();
	if (gpu.vendorID != 0x5143 || joey_adreno_model(gpu.deviceName) != 613 ||
	    device->get_device_features().driver_id != VK_DRIVER_ID_MESA_TURNIP)
		return;

#include "../../joey/texpack_setup.inc"
	std::vector<uint32_t> code(texpack_setup_size / 4);
	if (ZSTD_decompress(code.data(), texpack_setup_size, texpack_setup_packed,
	                    texpack_setup_packed_size) != texpack_setup_size)
		return;

	auto layout = bank.rasterizer_img->get_shader(Vulkan::ShaderStage::Compute)->get_layout();
	layout.sets[0].storage_buffer_mask &= ~TexelDataMask;
	layout.sets[0].sampled_texel_buffer_mask |= TexelDataMask;
	const auto request = [&](unsigned i) {
		const auto &m = texpack_setup_modules[i];
		auto *p = device->request_program(code.data() + m.word, m.size, &layout);
		return p && p->get_shader(Vulkan::ShaderStage::Compute)->get_module() ? p : nullptr;
	};
	auto *image = request(0);
	layout.sets[1].storage_buffer_mask |= 2;
	layout.sets[1].array_size[1] = 1;
	layout.push_constant_size = 4;
	auto *blocks = request(1);
	if (!image || !blocks)
		return;
	device->tag_program(image, "texpack.typed_setup");
	device->tag_program(blocks, "texpack.typed_blocks");
	typed_pack_image = image;
	typed_pack_blocks = blocks;
	LOGI("texture packs: packed shading with typed setup\n");
}

void Renderer::set_raster_state_constants(Vulkan::CommandBuffer &cmd, const StaticRasterizationState &state)
{
	cmd.set_specialization_constant_mask(0xff);
	cmd.set_specialization_constant(0, ImplementationConstants::TileWidth);
	cmd.set_specialization_constant(1, ImplementationConstants::TileHeight);
	cmd.set_specialization_constant(2, state.flags | RASTERIZATION_USE_SPECIALIZATION_CONSTANT_BIT);
	cmd.set_specialization_constant(3, state.combiner[0].rgb);
	cmd.set_specialization_constant(4, state.combiner[0].alpha);
	cmd.set_specialization_constant(5, state.combiner[1].rgb);
	cmd.set_specialization_constant(6, state.combiner[1].alpha);
	cmd.set_specialization_constant(7, (state.dither & ~RASTERIZATION_DITHER_PACK_TILE_BIT) | (state.texture_size << 8u) | (state.texture_fmt << 16u));
}

static uint64_t pack_key(const StaticRasterizationState &state)
{
	uint64_t h = 0xcbf29ce484222325ull;
	uint32_t v[6] = { state.flags };
	static_assert(sizeof(state.combiner) == 16, "four words of combiner");
	memcpy(v + 1, &state.combiner, 16);
	v[5] = uint32_t(state.dither) | (uint32_t(state.texture_size) << 8u) | (uint32_t(state.texture_fmt) << 16u);
	for (uint32_t word : v)
		h = (h ^ word) * 0x100000001b3ull;
	return h | 1;
}

// Takes the oldest pass's choices and frees its place for this one. One that isn't in yet reads 0 and is left out; a wrong
// or late one only costs time, never the picture.
void Renderer::read_pack_report()
{
	pack_report_index = (pack_report_index + 1) % PackReports;
	auto *asked = pack_asked[pack_report_index];
	auto *report = static_cast<uint32_t *>(device->map_host_buffer(*pack_report, Vulkan::MEMORY_ACCESS_READ_WRITE_BIT)) +
	               pack_report_index * Limits::MaxStaticRasterizationStates;
	if (pack_skip.size() > 4096)
		pack_skip.clear();
	for (unsigned i = 0; i < Limits::MaxStaticRasterizationStates; i++)
	{
		if (asked[i] && report[i] == 2)
			pack_skip[asked[i]] = PackSkip;
		asked[i] = 0;
		report[i] = 0;
	}
	device->unmap_host_buffer(*pack_report, Vulkan::MEMORY_ACCESS_READ_WRITE_BIT);
}

// Picks the states and makes their block lists, before the rasterizer's own bindings. Returns the picked states.
uint64_t Renderer::prepare_pack(Vulkan::CommandBuffer &cmd)
{
	static_assert(Limits::MaxStaticRasterizationStates <= 64, "the picked states are 64 bits");
	uint32_t total = 0;
	const unsigned states = unsigned(num_raster_states());
	for (unsigned i = 0; i < states; i++)
		total += stream.state_tiles[i];
	uint64_t picked = 0;
	unsigned count = 0;
	read_pack_report();
	if (total >= pack_min)
		for (unsigned i = 0; i < states; i++)
		{
			if (texpack_bank && !(raster_states()[i].dither & RASTERIZATION_DITHER_PACK_TILE_BIT))
				continue;
			// The strip and overlay shortcuts have a program of their own.
			if (int(i) == rg353_index || int(i) == overlay_index || (native_raster && (raster_states()[i].dither & 192u)))
				continue;
			const uint64_t key = pack_key(raster_states()[i]);
			const auto skip = pack_skip.find(key);
			if (skip != pack_skip.end() && skip->second)
			{
				skip->second--;
				continue;
			}
			set_raster_state_constants(cmd, raster_states()[i]);
			if (program_ready(cmd, texpack_bank ? typed_pack_image : shader_bank->rasterizer) &&
			    program_ready(cmd, texpack_bank ? typed_pack_blocks : pack_raster))
			{
				picked |= uint64_t(1) << i;
				pack_asked[pack_report_index][i] = key;
				count++;
			}
		}
	pack_seen[0]++;
	pack_seen[1] += count != 0;
	pack_seen[2] += states;
	pack_seen[3] += count;
	if (pack_seen[0] == pack_every)
	{
		LOGI("packed shading: lists in %u of %u passes, %u of %u states\n", pack_seen[1], pack_seen[0], pack_seen[3], pack_seen[2]);
		memset(pack_seen, 0, sizeof(pack_seen));
	}
	if (!picked)
		return 0;

	auto &instance = buffer_instances[buffer_instance];
	const auto sizes = [&](uint32_t limit) {
		cmd.set_program(pack_args);
		cmd.set_specialization_constant_mask(0);
		cmd.set_storage_buffer(0, 0, *indirect_dispatch_buffer);
		cmd.set_storage_buffer(0, 1, *pack_groups);
		cmd.set_storage_buffer(0, 2, *pack_report);
		const uint32_t registers[2] = { limit, pack_report_index * uint32_t(Limits::MaxStaticRasterizationStates) };
		cmd.push_constants(registers, 0, sizeof(registers));
		cmd.dispatch(1, 1, 1);
		cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
		            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
	};
	// The groups are last pass's: its shading must be done before they change.
	cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0);
	sizes(0);
	cmd.set_program(pack_blocks);
	cmd.set_specialization_constant_mask(1);
	cmd.set_specialization_constant(0, caps.no_storage_16bit ? 4u : caps.no_storage_8bit ? 2u : 1u);
	cmd.set_storage_buffer(0, 2, *span_setups);
	cmd.set_storage_buffer(0, 3, *instance.gpu.span_info_offsets.buffer);
	cmd.set_storage_buffer(0, 4, *per_tile_shaded_coverage);
	for (unsigned i = 0; i < states; i++)
	{
		if (!(picked >> i & 1))
			continue;
		const VkDeviceSize from = joey_work_base[i], records = joey_work_base[i + 1] - joey_work_base[i];
		cmd.set_storage_buffer(1, 0, *tile_work_list, from * sizeof(TileRasterWork), records * sizeof(TileRasterWork));
		cmd.set_storage_buffer(1, 1, *pack_list, from * PackRecordBytes, records * PackRecordBytes);
		cmd.push_constants(&i, 0, sizeof(i));
		cmd.dispatch_indirect(*pack_groups, 16 * i);
	}
	cmd.barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
	            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
	sizes(pack_limit);
	return picked;
}

void Renderer::dispatch_pack(Vulkan::CommandBuffer &cmd, unsigned i)
{
	cmd.set_program(texpack_bank ? typed_pack_blocks : pack_raster);
	set_raster_state_constants(cmd, raster_states()[i]);
	cmd.set_storage_buffer(1, 0, *pack_list, VkDeviceSize(joey_work_base[i]) * PackRecordBytes,
	                       VkDeviceSize(joey_work_base[i + 1] - joey_work_base[i]) * PackRecordBytes);
	cmd.set_storage_buffer(1, 1, *pack_groups);
	cmd.push_constants(&i, 0, sizeof(i));
	cmd.dispatch_indirect(*pack_groups, 16 * i);
	cmd.set_program(texpack_bank ? typed_pack_image : shader_bank->rasterizer);
	set_raster_state_constants(cmd, raster_states()[i]);
	cmd.set_storage_buffer(1, 0, *tile_work_list, VkDeviceSize(joey_work_base[i]) * sizeof(TileRasterWork),
	                       VkDeviceSize(joey_work_base[i + 1] - joey_work_base[i]) * sizeof(TileRasterWork));
	cmd.dispatch_indirect(*pack_groups, PackPlainArgs + 16 * i);
}
