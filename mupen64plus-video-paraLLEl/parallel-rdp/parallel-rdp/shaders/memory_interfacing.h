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

#ifndef MEMORY_INTERFACING_H_
#define MEMORY_INTERFACING_H_

#include "dither.h"
#include "z_encode.h"
#if !FINE_DITHER && !SCALE_ANY
#include "fine_dither.h"
#include "blender.h"
#endif
#include "depth_test.h"
#include "coverage.h"
#include "fb_formats.h"

layout(constant_id = 0) const uint RDRAM_SIZE = 0;

layout(constant_id = 7) const int RDRAM_INCOHERENT_SCALING = 0;
const bool RDRAM_INCOHERENT = (RDRAM_INCOHERENT_SCALING & 1) != 0;
// Bits 1-7 the upscale's log2; bit 8 (Joey64) the flat upscaled RDRAM layout (joey_upscale_pages.h).
// SCALE_ANY: bits 9-12 the factor across, 13-16 down, instead of the log2.
#if SCALE_ANY
const int SCALE_X = (RDRAM_INCOHERENT_SCALING >> 9) & 15;
const int SCALE_Y = (RDRAM_INCOHERENT_SCALING >> 13) & 15;
#else
const int SCALING_LOG2 = (RDRAM_INCOHERENT_SCALING >> 1) & 0x7f;
#endif
const bool JOEY_UP_FLAT = (RDRAM_INCOHERENT_SCALING & 0x100) != 0;
#if !SCALE_ANY
const int SCALING_FACTOR = 1 << SCALING_LOG2;
#endif
#include "scale_math.h"
#if FINE_DITHER || SCALE_ANY
#include "fine_dither.h"
#include "blender.h"
#endif
const bool RDRAM_UNSCALED_WRITE_MASK = RDRAM_INCOHERENT && SCALE_NATIVE;
const bool RDRAM_SCALED_WRITE_MASK = RDRAM_INCOHERENT && SCALE_UP;

const uint RDRAM_MASK_8 = RDRAM_SIZE - 1u;
const uint RDRAM_MASK_16 = RDRAM_MASK_8 >> 1u;
const uint RDRAM_MASK_32 = RDRAM_MASK_8 >> 2u;

// Joey64 (2026-12-13): upscaled RDRAM is paged (joey_upscale_pages.h); native RDRAM (SCALING_LOG2 0) is not.
#define JOEY_UP_WORD(i) vram32.data[i]
#define JOEY_LAYOUT_SAMPLES SCALE_SAMPLES
#include "joey_upscale_pages.h"
uint joey_up(uint e, uint k, uint slice)
{
	return SCALE_NATIVE ? e : joey_paged(e, k, slice);
}

layout(constant_id = 1) const int FB_FMT = 0;
layout(constant_id = 2) const bool FB_COLOR_DEPTH_ALIAS = false;

#if NO_STORAGE_8BIT
// RDRAM bytes through the 32-bit view. Stores only happen for 8bpp
// framebuffers, whose neighbouring pixels share the word, so the byte lane
// is replaced atomically; the other lanes are never disturbed.
uint vram_load_u8(uint byte_index)
{
	return (vram32.data[byte_index >> 2u] >> ((byte_index & 3u) * 8u)) & 0xffu;
}

void vram_store_u8(uint byte_index, uint value)
{
	uint shift = (byte_index & 3u) * 8u;
	atomicAnd(vram32.data[byte_index >> 2u], ~(0xffu << shift));
	if ((value & 0xffu) != 0u)
		atomicOr(vram32.data[byte_index >> 2u], (value & 0xffu) << shift);
}

void vram_set_u8(uint byte_index)
{
	atomicOr(vram32.data[byte_index >> 2u], 0xffu << ((byte_index & 3u) * 8u));
}
#else
#define vram_load_u8(byte_index) vram8.data[byte_index]
#define vram_store_u8(byte_index, value) vram8.data[byte_index] = mem_u8(value)
#define vram_set_u8(byte_index) vram8.data[byte_index] = mem_u8(0xff)
#endif

u8x4 current_color;
bool current_color_dirty;

u16 current_depth;
u8 current_dz;
bool current_depth_dirty;

void load_vram_color(uint index, uint slice)
{
	switch (FB_FMT)
	{
	case FB_FMT_I4:
	case FB_FMT_I8:
	{
		index &= RDRAM_MASK_8;
		index = joey_up(index, 0u, slice);
		u8 word = u8(vram_load_u8(index ^ 3u));
		current_color = u8x4(word, word, word, u8(hidden_vram.data[index >> 1]));
		break;
	}

	case FB_FMT_RGBA5551:
	{
		index &= RDRAM_MASK_16;
		index = joey_up(index, 1u, slice);
		uint word = vram16_load(index ^ 1u);
		uvec3 rgb = uvec3(word >> 8u, word >> 3u, word << 2u) & 0xf8u;
		current_color = u8x4(rgb, (u8(hidden_vram.data[index]) << U8_C(5)) | u8((word & 1) << 7));
		break;
	}

	case FB_FMT_IA88:
	{
		index &= RDRAM_MASK_16;
		index = joey_up(index, 1u, slice);
		uint word = vram16_load(index ^ 1u);
		current_color = u8x4(u8x3(word >> 8u), word & 0xff);
		break;
	}

	case FB_FMT_RGBA8888:
	{
		index &= RDRAM_MASK_32;
		index = joey_up(index, 2u, slice);
		uint word = vram32.data[index];
		current_color = u8x4((uvec4(word) >> uvec4(24, 16, 8, 0)) & uvec4(0xff));
		break;
	}
	}
}

void alias_color_to_depth()
{
	/* Inherit memory depth from color. */
	switch (FB_FMT)
	{
	case FB_FMT_RGBA5551:
	{
		current_dz = (current_color.a >> U8_C(3)) | (current_color.b & U8_C(8));
		uint word = (current_color.r & 0xf8u) << 6u;
		word |= (current_color.g & 0xf8u) << 1u;
		word |= (current_color.b & 0xf8u) >> 4u;
		current_depth = u16(word);
		break;
	}

	case FB_FMT_IA88:
	{
		uvec2 col = current_color.ra;
		uint word = (col.x << 8u) | col.y;
		uint hidden_word = (word & 1u) * 3u;
		current_depth = u16(word >> 2u);
		current_dz = u8(((word & 3u) << 2u) | hidden_word);
		break;
	}
	}
}

void alias_depth_to_color()
{
	uint word = (uint(current_depth) << 4u) | current_dz;

	switch (FB_FMT)
	{
	case FB_FMT_RGBA5551:
	{
		current_color.r = u8((word >> 10u) & 0xf8u);
		current_color.g = u8((word >> 5u) & 0xf8u);
		current_color.b = u8((word >> 0u) & 0xf8u);
		current_color.a = u8((word & 7u) << 5u);
		break;
	}

	case FB_FMT_IA88:
	{
		current_color.r = u8((word >> 10u) & 0xffu);
		current_color.a = u8((word >> 2u) & 0xffu);
		break;
	}
	}

	current_color_dirty = true;
}

void load_vram_depth(uint index, uint slice)
{
	index &= RDRAM_MASK_16;
	index = joey_up(index, 1u, slice);
	u16 word = u16(vram16_load(index ^ 1u));
	current_depth = word >> U16_C(2);
	current_dz = u8(hidden_vram.data[index]) | u8((word & U16_C(3)) << U16_C(2));
}

void store_unscaled_write_mask(uint index)
{
	if (current_color_dirty)
	{
		switch (FB_FMT)
		{
		case FB_FMT_I4:
		case FB_FMT_I8:
			vram_set_u8((index ^ 3u) + RDRAM_SIZE);
			break;

		case FB_FMT_RGBA5551:
		case FB_FMT_IA88:
			vram16_set_ones((index ^ 1u) + (RDRAM_SIZE >> 1u));
			break;

		case FB_FMT_RGBA8888:
			vram32.data[index + (RDRAM_SIZE >> 2u)] = ~0u;
			break;
		}
	}
}

void store_vram_color(uint index, uint slice)
{
	if (current_color_dirty)
	{
		switch (FB_FMT)
		{
		case FB_FMT_I4:
		{
			index &= RDRAM_MASK_8;
			index = joey_up(index, 0u, slice);
			vram_store_u8(index ^ 3u, 0);
			if ((index & 1u) != 0u)
				hidden_vram.data[index >> 1u] = mem_hidden(current_color.a);
			break;
		}

		case FB_FMT_I8:
		{
			index &= RDRAM_MASK_8;
			index = joey_up(index, 0u, slice);
			uint col = (index & 1) != 0 ? current_color.g : current_color.r;
			vram_store_u8(index ^ 3u, col);
			if ((index & 1u) != 0u)
				hidden_vram.data[index >> 1u] = mem_hidden((col & 1) * 3);
			break;
		}

		case FB_FMT_RGBA5551:
		{
			index &= RDRAM_MASK_16;
			index = joey_up(index, 1u, slice);
			uvec4 c = uvec4(current_color);
			c.rgb &= 0xf8u;
			uint cov = c.w >> 5u;
			uint word = (c.x << 8u) | (c.y << 3u) | (c.z >> 2u) | (cov >> 2u);
			vram16_store(index ^ 1u, word);
			hidden_vram.data[index] = mem_hidden(cov & U8_C(3));
			break;
		}

		case FB_FMT_IA88:
		{
			index &= RDRAM_MASK_16;
			index = joey_up(index, 1u, slice);
			uvec2 col = current_color.ra;
			uint word = (col.x << 8u) | col.y;
			vram16_store(index ^ 1u, word);
			hidden_vram.data[index] = mem_hidden((col.y & 1) * 3);
			break;
		}

		case FB_FMT_RGBA8888:
		{
			index &= RDRAM_MASK_32;
			index = joey_up(index, 2u, slice);
			uvec4 col = current_color;
			uint word = (col.r << 24u) | (col.g << 16u) | (col.b << 8u) | (col.a << 0u);
			vram32.data[index] = word;
			hidden_vram.data[2u * index] = mem_hidden((current_color.g & 1) * 3);
			hidden_vram.data[2u * index + 1u] = mem_hidden((current_color.a & 1) * 3);
			break;
		}
		}
	}

	if (RDRAM_UNSCALED_WRITE_MASK)
	{
		// Need this memory barrier to ensure the mask readback does not read
		// an invalid value from RDRAM. If the mask is seen, the valid RDRAM value is
		// also coherent.
		memoryBarrierBuffer();
		store_unscaled_write_mask(index);
	}
}

void store_vram_depth(uint index, uint slice)
{
	if (!FB_COLOR_DEPTH_ALIAS)
	{
		if (current_depth_dirty)
		{
			index &= RDRAM_MASK_16;
			index = joey_up(index, 1u, slice);
			vram16_store(index ^ 1u, (current_depth << U16_C(2)) | (current_dz >> U16_C(2)));
			hidden_vram.data[index] = mem_hidden(current_dz & U16_C(3));
		}

		if (RDRAM_UNSCALED_WRITE_MASK)
		{
			// Need this memory barrier to ensure the mask readback does not read
			// an invalid value from RDRAM. If the mask is seen, the valid RDRAM value is
			// also coherent.
			memoryBarrierBuffer();
			if (current_depth_dirty)
				vram16_set_ones((index ^ 1) + (RDRAM_SIZE >> 1u));
		}
	}
}

uint color_fb_index;

void init_tile(uvec2 coord, uint fb_width, uint fb_height, uint fb_addr_index, uint fb_depth_addr_index)
{
	current_color_dirty = false;
	current_depth_dirty = false;
	if (all(lessThan(coord, uvec2(fb_width, fb_height))))
	{
		uvec2 slice2d = SCALE_SUB(uvec2, coord);
		coord = SCALE_PIXEL(uvec2, coord);
		uint slice = slice2d.y * SCALE_X + slice2d.x;

		uint index = fb_addr_index + SDX(fb_width) * coord.y + coord.x;
		color_fb_index = index;
		load_vram_color(index, slice);

		index = fb_depth_addr_index + SDX(fb_width) * coord.y + coord.x;
#if DEPTH_SKIP
		// Constant 7 bit 25: no state in this pass tests Z. Writes still set both values and the dirty bit.
		if ((RDRAM_INCOHERENT_SCALING & (1 << 25)) != 0)
		{
			current_depth = u16(0);
			current_dz = u8(0);
			return;
		}
#endif
		load_vram_depth(index, slice);
	}
}

// Joey64: the write masks have their own buffer (Renderer::joey_write_mask), not the tail of the upscaled colour buffer,
// so that buffer fits a 128 MB storage buffer range at 4x.
layout(set = 0, binding = 9, std430) buffer JoeyWriteMask
{
	uint data[];
} joey_write_mask;

#if SCALE_ANY && SUBGROUP
// How many 4x4 blocks of N64 pixels one tile can reach: one where the block's edge is always a tile's edge too.
const uint MASK_BLOCKS_X = (4u * uint(SCALE_X)) % gl_WorkGroupSize.x == 0u ? 1u : 2u;
const uint MASK_BLOCKS_Y = (4u * uint(SCALE_Y)) % gl_WorkGroupSize.y == 0u ? 1u : 2u;

void emit_scaled_write_masks(uvec2 unscaled_coord, uint unscaled_fb_width, uvec2 unscaled_tile)
#else
void emit_scaled_write_masks(uvec2 unscaled_coord, uint unscaled_fb_width)
#endif
{
	// Merge write masks across pixels.
	// We reserved a chunk of memory after scaled RDRAM to store 2 bits per pixel holding
	// a write mask for color and depth. The resolve stage will only resolve a pixel
	// and trigger a write if any sub-sample was marked as written.

	// Write masks are organized in 4x4 blocks of unscaled pixels for locality purposes.
	// This guarantees a minimum number of loop iterations to resolve the write masks.
	uint unscaled_block = (unscaled_coord.y >> 2u) * ((unscaled_fb_width + 3u) >> 2u) + (unscaled_coord.x >> 2u);
	uvec2 unscaled_sub = unscaled_coord & 3u;
	uint word = uint(current_color_dirty) + 2u * uint(current_depth_dirty);
	word <<= 2u * (unscaled_sub.x + unscaled_sub.y * 4u);

#if SCALE_ANY && SUBGROUP
	// A tile can reach two blocks here, and Mali's compiler only does the first turn of the loop below. So every pixel
	// goes through the tile's blocks in the same order.
	for (uint y = 0u; y < MASK_BLOCKS_Y; y++)
	{
		for (uint x = 0u; x < MASK_BLOCKS_X; x++)
		{
			uvec2 block = (unscaled_tile >> 2u) + uvec2(x, y);
			uint merged = subgroupOr(all(equal(unscaled_coord >> 2u, block)) ? word : 0u);
			if (merged != 0u && subgroupElect())
				atomicOr(joey_write_mask.data[block.y * ((unscaled_fb_width + 3u) >> 2u) + block.x], merged);
		}
	}
#elif SUBGROUP
	// This should only need one iteration .
	bool is_active = true;
	do
	{
		if (subgroupBroadcastFirst(unscaled_block) == unscaled_block)
		{
			uint merged = subgroupOr(word);
			if (subgroupElect())
				atomicOr(joey_write_mask.data[unscaled_block], merged);
			is_active = false;
		}
	} while (is_active);
#else
	// Just use atomics directly. With subgroup support, we can be a bit smarter about it.
	if (word != 0u)
		atomicOr(joey_write_mask.data[unscaled_block], word);
#endif
}

void finish_tile(uvec2 coord, uint fb_width, uint fb_height, uint fb_addr_index, uint fb_depth_addr_index)
{
	// MSL portability: Need to maintain uniform control flow.
	if (any(greaterThanEqual(coord, uvec2(fb_width, fb_height))))
	{
		current_color_dirty = false;
		current_depth_dirty = false;
	}

	uint unscaled_fb_width = SDX(fb_width);

#if SCALE_ANY && SUBGROUP
	uvec2 unscaled_tile = SCALE_PIXEL(uvec2, coord - gl_LocalInvocationID.xy);
#endif
	uvec2 slice2d = SCALE_SUB(uvec2, coord);
	coord = SCALE_PIXEL(uvec2, coord);
	uint slice = slice2d.y * SCALE_X + slice2d.x;

	uint index = fb_addr_index + unscaled_fb_width * coord.y + coord.x;
	store_vram_color(index, slice);

	index = fb_depth_addr_index + unscaled_fb_width * coord.y + coord.x;
	store_vram_depth(index, slice);

	if (RDRAM_SCALED_WRITE_MASK)
#if SCALE_ANY && SUBGROUP
		emit_scaled_write_masks(coord, unscaled_fb_width, unscaled_tile);
#else
		emit_scaled_write_masks(coord, unscaled_fb_width);
#endif
}

u8x4 decode_memory_color(bool image_read_en)
{
	u8 memory_coverage = image_read_en ? (current_color.a & U8_C(0xe0)) : U8_C(0xe0);

	u8x3 color;
	switch (FB_FMT)
	{
	case FB_FMT_I4:
		color = u8x3(0);
		memory_coverage = U8_C(0xe0);
		break;

	case FB_FMT_I8:
		color = current_color.rrr;
		memory_coverage = U8_C(0xe0);
		break;

	case FB_FMT_RGBA5551:
		color = current_color.rgb & U8_C(0xf8);
		break;

	case FB_FMT_IA88:
		color = current_color.rrr;
		break;

	case FB_FMT_RGBA8888:
		color = current_color.rgb;
		break;
	}
	return u8x4(color, memory_coverage);
}

void write_color(u8x4 col)
{
	if (FB_FMT == FB_FMT_I4)
		current_color.rgb = col.rgb;
	else
		current_color = col;
	current_color_dirty = true;
}

void copy_pipeline(uint word, uint primitive_index)
{
	switch (FB_FMT)
	{
	case FB_FMT_I4:
	{
		current_color = u8x4(0);
		current_color_dirty = true;
		break;
	}

	case FB_FMT_I8:
	{
		// Alpha testing needs to only look at the low dword for some bizarre reason.
		// I don't think alpha testing is supposed to be used at all with 8-bit FB ...
		word &= 0xffu;
		write_color(u8x4(word));
		break;
	}

	case FB_FMT_RGBA5551:
	{
		uint r = (word >> 8) & 0xf8u;
		uint g = (word >> 3) & 0xf8u;
		uint b = (word << 2) & 0xf8u;
		uint a = (word & 1) * 0xe0u;
		write_color(u8x4(r, g, b, a));
		break;
	}
	}

	if (FB_COLOR_DEPTH_ALIAS)
		alias_color_to_depth();
}

void fill_color(uint col)
{
	switch (FB_FMT)
	{
	case FB_FMT_RGBA8888:
	{
		uint r = (col >> 24u) & 0xffu;
		uint g = (col >> 16u) & 0xffu;
		uint b = (col >> 8u) & 0xffu;
		uint a = (col >> 0u) & 0xffu;
		write_color(u8x4(r, g, b, a));
		break;
	}

	case FB_FMT_RGBA5551:
	{
		col >>= ((color_fb_index & 1u) ^ 1u) * 16u;
		uint r = (col >> 8u) & 0xf8u;
		uint g = (col >> 3u) & 0xf8u;
		uint b = (col << 2u) & 0xf8u;
		uint a = (col & 1u) * 0xe0u;
		write_color(u8x4(r, g, b, a));
		break;
	}

	case FB_FMT_IA88:
	{
		col >>= ((color_fb_index & 1u) ^ 1u) * 16u;
		col &= 0xffffu;
		uint r = (col >> 8u) & 0xffu;
		uint a = (col >> 0u) & 0xffu;
		write_color(u8x4(r, r, r, a));
		break;
	}

	case FB_FMT_I8:
	{
		col >>= ((color_fb_index & 3u) ^ 3u) * 8u;
		col &= 0xffu;
		write_color(u8x4(col));
		break;
	}
	}

	if (FB_COLOR_DEPTH_ALIAS)
		alias_color_to_depth();
}

void depth_blend(int x, int y, uint primitive_index, ShadedData shaded)
{
	int z = shaded.z_dith >> 9;
	int dith = shaded.z_dith & 0x1ff;
	int coverage_count = shaded.coverage_count;
	u8x4 combined = shaded.combined;
	u8 shade_alpha = shaded.shade_alpha;

#ifdef JOEY_DB_STRIP_ON
	uint state_primitive = JOEY_STRIP == 4 ? 0u : primitive_index;
	uint blend_state_index = uint(instance_static_depth_tmem(state_primitive).y);
	DerivedSetup derived = load_derived_setup(state_primitive);
	DepthBlendState depth_blend = load_depth_blend_state(blend_state_index);
#else
	uint blend_state_index = uint(instance_static_depth_tmem(primitive_index).y);
	DerivedSetup derived = load_derived_setup(primitive_index);
	DepthBlendState depth_blend = load_depth_blend_state(blend_state_index);
#endif

	bool force_blend = (depth_blend.flags & DEPTH_BLEND_FORCE_BLEND_BIT) != 0;
	bool z_compare = (depth_blend.flags & DEPTH_BLEND_DEPTH_TEST_BIT) != 0;
	bool z_update = (depth_blend.flags & DEPTH_BLEND_DEPTH_UPDATE_BIT) != 0;
	bool image_read_enable = (depth_blend.flags & DEPTH_BLEND_IMAGE_READ_ENABLE_BIT) != 0;
	bool color_on_coverage = (depth_blend.flags & DEPTH_BLEND_COLOR_ON_COVERAGE_BIT) != 0;
	bool blend_multicycle = (depth_blend.flags & DEPTH_BLEND_MULTI_CYCLE_BIT) != 0;
	bool aa_enable = (depth_blend.flags & DEPTH_BLEND_AA_BIT) != 0;
	bool dither_en = (depth_blend.flags & DEPTH_BLEND_DITHER_ENABLE_BIT) != 0;

	bool blend_en;
	bool coverage_wrap;
	u8x2 blend_shift;

#ifdef JOEY_DB_STRIP_ON
	u8x4 memory_color = JOEY_STRIP == 7 ? u8x4(ivec4(int(current_depth) & 0xff, 64, 32, 224)) : decode_memory_color(image_read_enable);
#else
	u8x4 memory_color = decode_memory_color(image_read_enable);
#endif
	u8 memory_coverage = memory_color.a >> U8_C(5);

#ifdef JOEY_DB_STRIP_ON
	bool z_pass;
	if (JOEY_STRIP == 5)
	{
		z_pass = z != 0x7fffffff;
		blend_en = force_blend;
		coverage_wrap = false;
		blend_shift = u8x2(ivec2(0));
	}
	else
		z_pass = depth_test(z, derived.dz, derived.dz_compressed,
		                    current_depth, current_dz,
		                    coverage_count, memory_coverage,
		                    z_compare, depth_blend.z_mode,
		                    force_blend, aa_enable,
		                    blend_en, coverage_wrap, blend_shift);
#else
	bool z_pass = depth_test(z, derived.dz, derived.dz_compressed,
	                         current_depth, current_dz,
	                         coverage_count, memory_coverage,
	                         z_compare, depth_blend.z_mode,
	                         force_blend, aa_enable,
	                         blend_en, coverage_wrap, blend_shift);
#endif

	GENERIC_MESSAGE3(combined.x, combined.y, combined.z);

	// Pixel tests.
	if (z_pass && (!aa_enable || coverage_count != 0))
	{
		// Blending
		BlendInputs blender_inputs =
				BlendInputs(combined, memory_color,
							derived.fog_color, derived.blend_color, shade_alpha);

#ifdef JOEY_DB_STRIP_ON
		u8x4 blend_modes = depth_blend.blend_modes0;
		u8x3 rgb;
		if (JOEY_STRIP == 6)
			rgb = u8x3((ivec3(combined.rgb) + ivec3(memory_color.rgb) + ivec3(derived.fog_color.rgb)) & 0xff);
		else if (JOEY_STRIP == 8)
		{
			// 8: packed colours (joey_blender), the two cycles as two calls as stock.
			uint pixel = joey_pack(ivec4(combined));
			uint memory = joey_pack(ivec4(memory_color));
			uint fog = joey_pack(ivec4(derived.fog_color));
			uint blend = joey_pack(ivec4(derived.blend_color));
			if (blend_multicycle)
				pixel = (pixel & 0xff000000u) |
				        joey_blender(pixel, memory, blend, fog, int(shade_alpha), joey_pack(ivec4(depth_blend.blend_modes0)),
				                     force_blend, blend_en, color_on_coverage, coverage_wrap, ivec2(blend_shift), false FINE_BLEND);
			uint res = joey_blender(pixel, memory, blend, fog, int(shade_alpha),
			                        joey_pack(ivec4(blend_multicycle ? depth_blend.blend_modes1 : depth_blend.blend_modes0)),
			                        force_blend, blend_en, color_on_coverage, coverage_wrap, ivec2(blend_shift), true FINE_BLEND);
			rgb = u8x3(joey_rgb(res));
		}
		else if (JOEY_STRIP == 9)
		{
			// 9: stock blender(), inlined once: the cycles run as a loop whose count the compiler can't know.
			int cyc = blend_multicycle ? 0 : 1;
			for (;;)
			{
				bool fin = cyc == 1;
				u8x3 res = blender(blender_inputs, fin ? (blend_multicycle ? depth_blend.blend_modes1 : depth_blend.blend_modes0) : depth_blend.blend_modes0,
				                   force_blend, blend_en, color_on_coverage, coverage_wrap, blend_shift, fin FINE_BLEND);
				if (fin)
				{
					rgb = res;
					break;
				}
				blender_inputs.pixel_color.rgb = res;
				cyc = 1;
			}
		}
		else if (JOEY_STRIP >= 10)
		{
			// 10: packed colours and one inlined joey_blender() (the loop of 9). 11: as 10, with the fog and blend
			// colours and the blend modes read from the buffers where they are used, not held from the top.
			uint pixel = joey_pack(ivec4(combined));
			uint memory = joey_pack(ivec4(memory_color));
			uint fog, blend;
			if (JOEY_STRIP == 11)
			{
#if NO_STORAGE_8BIT
				fog = derived_setup.elems[primitive_index].fog_color_packed;
				blend = derived_setup.elems[primitive_index].blend_color_packed;
#else
				fog = joey_pack(ivec4(derived_setup.elems[primitive_index].fog_color));
				blend = joey_pack(ivec4(derived_setup.elems[primitive_index].blend_color));
#endif
			}
			else
			{
				fog = joey_pack(ivec4(derived.fog_color));
				blend = joey_pack(ivec4(derived.blend_color));
			}
			int cyc = blend_multicycle ? 0 : 1;
			uint res;
			for (;;)
			{
				bool fin = cyc == 1;
				bool second = fin && blend_multicycle;
				uint modes;
				if (JOEY_STRIP == 11)
				{
#if NO_STORAGE_8BIT
					modes = second ? depth_blend_state.elems[blend_state_index].blend_modes1_packed :
					                 depth_blend_state.elems[blend_state_index].blend_modes0_packed;
#else
					modes = joey_pack(ivec4(second ? depth_blend_state.elems[blend_state_index].blend_modes1 :
					                                 depth_blend_state.elems[blend_state_index].blend_modes0));
#endif
				}
				else
					modes = joey_pack(ivec4(second ? depth_blend.blend_modes1 : depth_blend.blend_modes0));
				res = joey_blender(pixel, memory, blend, fog, int(shade_alpha), modes,
				                   force_blend, blend_en, color_on_coverage, coverage_wrap, ivec2(blend_shift), fin FINE_BLEND);
				if (fin)
					break;
				pixel = (pixel & 0xff000000u) | res;
				cyc = 1;
			}
			rgb = u8x3(joey_rgb(res));
		}
		else
		{
			if (blend_multicycle)
			{
				blender_inputs.pixel_color.rgb =
						blender(blender_inputs,
								blend_modes,
								force_blend, blend_en, color_on_coverage, coverage_wrap, blend_shift, false FINE_BLEND);
				blend_modes = depth_blend.blend_modes1;
			}
			rgb = blender(blender_inputs,
			              blend_modes,
			              force_blend, blend_en, color_on_coverage, coverage_wrap, blend_shift, true FINE_BLEND);
		}
#else
		u8x4 blend_modes = depth_blend.blend_modes0;
		if (blend_multicycle)
		{
			blender_inputs.pixel_color.rgb =
					blender(blender_inputs,
							blend_modes,
							force_blend, blend_en, color_on_coverage, coverage_wrap, blend_shift, false FINE_BLEND);
			blend_modes = depth_blend.blend_modes1;
		}
		u8x3 rgb = blender(blender_inputs,
						   blend_modes,
						   force_blend, blend_en, color_on_coverage, coverage_wrap, blend_shift, true FINE_BLEND);
#endif

		// Dither
		if (dither_en)
		{
#if FINE_DITHER || SCALE_ANY
			if (fine_any(depth_blend.flags, DEPTH_BLEND_FINE_COLOR))
				dith = fine_dither(depth_blend.flags, x, y) * 0x49;
#endif
			rgb = rgb_dither(rgb, dith);
		}

		// Coverage blending
		int new_coverage = blend_coverage(coverage_count, memory_coverage, blend_en, depth_blend.coverage_mode);

		GENERIC_MESSAGE3(rgb.x, rgb.y, rgb.z);

		// Writeback
		write_color(u8x4(rgb, new_coverage << 5));

		// Z-writeback.
		if (z_update)
		{
			current_depth = z_compress(z);
			current_dz = u8(derived.dz_compressed);
			current_depth_dirty = true;

			if (FB_COLOR_DEPTH_ALIAS)
				alias_depth_to_color();
		}
		else if (FB_COLOR_DEPTH_ALIAS)
			alias_color_to_depth();
	}
}

#endif
