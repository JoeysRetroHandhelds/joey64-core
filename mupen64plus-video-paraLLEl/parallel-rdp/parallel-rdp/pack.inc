// Joey64 is GPL-3.0-or-later.
// Packed shading at 1x (joey/pack.py, dev N64_PACK=1, off otherwise): the binning's tile records of a raster state become
// a list of their covered 4x2 blocks, and a group of 64 lanes shades eight blocks from any tiles. Every result goes to the
// slot it went to before, and blocks no span touches are marked uncovered by the list step, so depth and blending don't
// change. The GPU packs a state only where that takes clearly fewer groups (N64_PACK_LIMIT, in percent) and only once
// both programs are built; the others are drawn as before.
void Renderer::init_pack(int module)
{
	pack_raster = nullptr;
	const char *e = getenv("N64_PACK"), *least = getenv("N64_PACK_MIN"), *every = getenv("N64_PACK_LOG"), *limit = getenv("N64_PACK_LIMIT");
	if (!e || e[0] != '1')
		return;
	if (module < 0 || caps.upscaling != 1 || caps.scale.any() || caps.ubershader || half_tiles() || debug_channel || !joey_work_packed ||
	    !tile_work_list || !indirect_dispatch_buffer || Limits::MaxPrimitives > 1024 ||
	    ImplementationConstants::TileWidth != 8 || ImplementationConstants::TileHeight != 8)
	{
		LOGI("packed shading: not used here\n");
		return;
	}
	pack_min = least ? unsigned(atoi(least)) : 0u;
	pack_limit = limit && atoi(limit) > 0 ? unsigned(atoi(limit)) : 85u;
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
	buffers(args, 0, 2);
	args.push_constant_size = 4;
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
	if (!pack_args || !pack_blocks || !program || !pack_groups || !pack_list)
	{
		LOGE("packed shading: failed, off\n");
		return;
	}
	device->tag_program(pack_args, "joey.pack_args");
	device->tag_program(pack_blocks, "joey.pack_blocks");
	device->tag_program(program, "joey.pack_rasterizer");
	pack_raster = program;
	LOGI("packed shading: on, module %d, list %.1f MB, from %u tiles\n", module, double(info.size) / (1024.0 * 1024.0), pack_min);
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
	cmd.set_specialization_constant(7, state.dither | (state.texture_size << 8u) | (state.texture_fmt << 16u));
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
	if (total >= pack_min)
		for (unsigned i = 0; i < states; i++)
		{
			// The strip and overlay shortcuts have a program of their own.
			if (int(i) == rg353_index || int(i) == overlay_index || (native_raster && (raster_states()[i].dither & 192u)))
				continue;
			set_raster_state_constants(cmd, raster_states()[i]);
			if (program_ready(cmd, shader_bank->rasterizer) && program_ready(cmd, pack_raster))
			{
				picked |= uint64_t(1) << i;
				count++;
			}
		}
	pack_seen[0]++;
	pack_seen[1] += count != 0;
	pack_seen[2] += states;
	pack_seen[3] += count;
	if (pack_seen[0] == pack_every)
	{
		LOGI("packed shading: %u of %u passes, %u of %u states\n", pack_seen[1], pack_seen[0], pack_seen[3], pack_seen[2]);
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
		cmd.push_constants(&limit, 0, sizeof(limit));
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
	cmd.set_program(pack_raster);
	set_raster_state_constants(cmd, raster_states()[i]);
	cmd.set_storage_buffer(1, 0, *pack_list, VkDeviceSize(joey_work_base[i]) * PackRecordBytes,
	                       VkDeviceSize(joey_work_base[i + 1] - joey_work_base[i]) * PackRecordBytes);
	cmd.set_storage_buffer(1, 1, *pack_groups);
	cmd.push_constants(&i, 0, sizeof(i));
	cmd.dispatch_indirect(*pack_groups, 16 * i);
	cmd.set_program(shader_bank->rasterizer);
	set_raster_state_constants(cmd, raster_states()[i]);
	cmd.set_storage_buffer(1, 0, *tile_work_list, VkDeviceSize(joey_work_base[i]) * sizeof(TileRasterWork),
	                       VkDeviceSize(joey_work_base[i + 1] - joey_work_base[i]) * sizeof(TileRasterWork));
	cmd.dispatch_indirect(*pack_groups, PackPlainArgs + 16 * i);
}
