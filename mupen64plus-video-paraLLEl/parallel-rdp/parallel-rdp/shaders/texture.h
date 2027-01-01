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

#ifndef TEXTURE_H_
#define TEXTURE_H_

// One byte of a TMEM instance. Without 8-bit storage it is read out of the
// 16-bit alias of the same memory.
#if NO_STORAGE_8BIT
#define tmem_u8(instance, idx) ((tmem16_load(instance, uint(idx) >> 1u) >> ((uint(idx) & 1u) * 8u)) & 0xffu)
#else
#define tmem_u8(instance, idx) tmem8.instances[instance].elems[idx]
#endif

#include "data_structures.h"

const int TEXTURE_FORMAT_RGBA = 0;
const int TEXTURE_FORMAT_YUV = 1;
const int TEXTURE_FORMAT_CI = 2;
const int TEXTURE_FORMAT_IA = 3;
const int TEXTURE_FORMAT_I = 4;

int texel_mask_s(TileInfo tile, int s)
{
	if (tile.mask_s != 0)
	{
		int mask = 1 << tile.mask_s;
		if ((tile.flags & TILE_INFO_MIRROR_S_BIT) != 0)
			s ^= max((s & mask) - 1, 0);
		s &= mask - 1;
	}

	return s;
}

ivec2 texel_mask_s_copy(TileInfo tile, int s)
{
	ivec2 multi_s = s + ivec2(0, 1);

	if (tile.mask_s != 0)
	{
		int mask = 1 << tile.mask_s;
		if ((tile.flags & TILE_INFO_MIRROR_S_BIT) != 0)
			multi_s ^= max((multi_s & mask) - 1, 0);
		multi_s &= mask - 1;
	}

	return multi_s;
}

int texel_mask_t(TileInfo tile, int t)
{
	if (tile.mask_t != 0)
	{
		int mask = 1 << tile.mask_t;
		if ((tile.flags & TILE_INFO_MIRROR_T_BIT) != 0)
			t ^= max((t & mask) - 1, 0);
		t &= mask - 1;
	}

	return t;
}

i16x4 convert_rgba16(uint word)
{
	uvec3 rgb = (uvec3(word) >> uvec3(11, 6, 1)) & 31u;
	rgb = (rgb << 3u) | (rgb >> 2u);
	uint alpha = (word & 1u) * 0xffu;
	return i16x4(rgb, alpha);
}

i16x4 convert_ia16(uint word)
{
	uint intensity = word >> 8;
	uint alpha = word & 0xff;
	return i16x4(intensity, intensity, intensity, alpha);
}

i16x4 sample_texel_rgba4(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x >> 1;
	byte_offset &= 0xfff;

	uint shift = (~st.x & 1) * 4;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem_u8(tmem_instance, index));
	word = (word >> shift) & 0xf;
	word |= word << 4;
	return i16x4(word);
}

i16x4 sample_texel_ia4(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x >> 1;
	byte_offset &= 0xfff;

	uint shift = (~st.x & 1) * 4;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem_u8(tmem_instance, index));
	word = (word >> shift) & 0xf;

	uint intensity = word & 0xe;
	intensity = (intensity << 4) | (intensity << 1) | (intensity >> 2);
	return i16x4(intensity, intensity, intensity, (word & 1) * 0xff);
}

i16x4 sample_texel_ci4(TileInfo tile, uint tmem_instance, uvec2 st, uint pal)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x >> 1;
	byte_offset &= 0xfff;

	uint shift = (~st.x & 1) * 4;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem_u8(tmem_instance, index));
	word = (word >> shift) & 0xf;
	word |= pal << 4;
	return i16x4(word);
}

i16x4 sample_texel_ci4_tlut(TileInfo tile, uint tmem_instance, uvec2 st, uint pal, uint lut_offset, uint addr_xor, bool tlut_type)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x >> 1;
	byte_offset &= 0x7ff;

	uint shift = (~st.x & 1) * 4;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem_u8(tmem_instance, index));
	word = (word >> shift) & 0xf;
	word |= pal << 4;

	uint lut_entry = (word << 2) + lut_offset;
	lut_entry ^= addr_xor;

	word = tmem16_load(tmem_instance, 0x400 | lut_entry);
	return tlut_type ? convert_ia16(word) : convert_rgba16(word);
}

i16x4 sample_texel_ci8_tlut(TileInfo tile, uint tmem_instance, uvec2 st, uint lut_offset, uint addr_xor, bool tlut_type)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x;
	byte_offset &= 0x7ff;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem_u8(tmem_instance, index));
	uint lut_entry = (word << 2) + lut_offset;
	lut_entry ^= addr_xor;

	word = tmem16_load(tmem_instance, 0x400 | lut_entry);
	return tlut_type ? convert_ia16(word) : convert_rgba16(word);
}

i16x4 sample_texel_ci32(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0xfff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint word = tmem16_load(tmem_instance, index);
	return i16x2(word >> 8, word & 0xff).xyxy;
}

i16x4 sample_texel_ci32_tlut(TileInfo tile, uint tmem_instance, uvec2 st, uint lut_offset, uint addr_xor, bool tlut_type)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0x7ff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint word = tmem16_load(tmem_instance, index);
	uint lut_entry = ((word >> 6) & ~3) + lut_offset;
	lut_entry ^= addr_xor;
	word = tmem16_load(tmem_instance, 0x400 | lut_entry);
	return tlut_type ? convert_ia16(word) : convert_rgba16(word);
}

i16x4 sample_texel_rgba8(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x;
	byte_offset &= 0xfff;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem_u8(tmem_instance, index));
	return i16x4(word);
}

i16x4 sample_texel_ia8(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x;
	byte_offset &= 0xfff;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem_u8(tmem_instance, index));
	uint intensity = word >> 4;
	uint alpha = word & 0xf;
	alpha |= alpha << 4;
	intensity |= intensity << 4;
	return i16x4(intensity, intensity, intensity, alpha);
}

i16x4 sample_texel_yuv16(TileInfo tile, uint tmem_instance, uvec2 st, uint chroma_x)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	uint byte_offset_luma = byte_offset + st.x;
	byte_offset_luma &= 0x7ff;

	uint byte_offset_chroma = byte_offset + chroma_x * 2;
	byte_offset_chroma &= 0x7ff;

	uint index_luma = byte_offset_luma;
	index_luma ^= (st.y & 1) << 2;
	index_luma ^= 3;

	uint index_chroma = byte_offset_chroma >> 1;
	index_chroma ^= (st.y & 1) << 1;
	index_chroma ^= 1;

	u8 luma = u8(tmem_u8(tmem_instance, index_luma | 0x800));
	u16 chroma = u16(tmem16_load(tmem_instance, index_chroma));
	u8 u = u8((chroma >> U16_C(8)) & U16_C(0xff));
	u8 v = u8((chroma >> U16_C(0)) & U16_C(0xff));
	return i16x4(i16(u) - I16_C(0x80), i16(v) - I16_C(0x80), luma, luma);
}

i16x4 sample_texel_rgba16(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0xfff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint word = tmem16_load(tmem_instance, index);
	return convert_rgba16(word);
}

i16x4 sample_texel_ia16(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0xfff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint word = tmem16_load(tmem_instance, index);
	return convert_ia16(word);
}

i16x4 sample_texel_rgba32(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0x7ff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint lower_word = tmem16_load(tmem_instance, index);
	uint upper_word = tmem16_load(tmem_instance, index | 0x400);
	return i16x4(lower_word >> 8, lower_word & 0xff, upper_word >> 8, upper_word & 0xff);
}

int clamp_and_shift_coord(bool clamp_bit, int coord, int lo, int hi, int shift)
{
	// Clamp 17-bit coordinate to 16-bit coordinate here.
	coord = clamp(coord, -0x8000, 0x7fff);

	if (shift < 11)
		coord >>= shift;
	else
	{
		coord <<= (32 - shift);
		coord >>= 16;
	}

	if (clamp_bit)
	{
		bool clamp_hi = (coord >> 3) >= hi;
		if (clamp_hi)
			coord = (((hi >> 2) - (lo >> 2)) & 0x3ff) << 5;
		else
			coord = max(coord - (lo << 3), 0);
	}
	else
		coord -= lo << 3;

	return coord;
}

int shift_coord(int coord, int lo, int shift)
{
	// Clamp 17-bit coordinate to 16-bit coordinate here.
	coord = clamp(coord, -0x8000, 0x7fff);

	if (shift < 11)
		coord >>= shift;
	else
	{
		coord <<= (32 - shift);
		coord >>= 16;
	}
	coord -= lo << 3;
	return coord;
}

// The copy pipe reads 4x16 words.
int sample_texture_copy_word(TileInfo tile, uint tmem_instance, ivec2 st, int s_offset, bool tlut, bool tlut_type)
{
	// For non-16bpp TMEM, the lower 32-bits are sampled based on direct 16-bit fetches. There are no shifts applied.
	bool high_word = s_offset < 2;
	bool replicate_8bpp = high_word && tile.size != 2 && !tlut;
	int samp;

	int s_shamt = min(int(tile.size), 2);
	bool large_texel = int(tile.size) == 3;
	int idx_mask = (large_texel || tlut) ? 0x3ff : 0x7ff;

	if (replicate_8bpp)
	{
		// The high word of 8-bpp replication is special in the sense that we sample 8-bpp correctly.
		// Sample the two possible words.
		st.x += 2 * s_offset;
		ivec2 s = texel_mask_s_copy(tile, st.x);
		int t = texel_mask_t(tile, st.y);

		uint tbase = tile.offset + tile.stride * t;
		uvec2 nibble_offset = (tbase * 2 + (s << s_shamt)) & 0x1fffu;
		nibble_offset ^= (t & 1u) * 8u;
		uvec2 index = nibble_offset >> 2u;

		index &= idx_mask;
		int samp0 = int(tmem16_load(tmem_instance, index.x ^ 1));
		int samp1 = int(tmem16_load(tmem_instance, index.y ^ 1));

		if (tile.size == 1)
		{
			samp0 >>= 8 - 4 * int(nibble_offset.x & 2);
			samp1 >>= 8 - 4 * int(nibble_offset.y & 2);
			samp0 &= 0xff;
			samp1 &= 0xff;
		}
		else if (tile.size == 0)
		{
			samp0 >>= 12 - 4 * int(nibble_offset.x & 3u);
			samp1 >>= 12 - 4 * int(nibble_offset.y & 3u);
			samp0 = (samp0 & 0xf) * 0x11;
			samp1 = (samp1 & 0xf) * 0x11;
		}
		else
		{
			samp0 >>= 8;
			samp1 >>= 8;
		}

		samp = (samp0 << 8) | samp1;
	}
	else
	{
		st.x += s_offset;
		int s = texel_mask_s(tile, st.x);
		int t = texel_mask_t(tile, st.y);

		uint tbase = tile.offset + tile.stride * t;
		uint nibble_offset = (tbase * 2 + (s << s_shamt)) & 0x1fffu;
		nibble_offset ^= (t & 1u) * 8u;

		uint index = nibble_offset >> 2u;
		index &= idx_mask;
		samp = int(tmem16_load(tmem_instance, index ^ 1));

		if (tlut)
		{
			if (tile.size == 0)
			{
				samp >>= 12 - 4 * (nibble_offset & 3);
				samp &= 0xf;
				samp |= tile.palette << 4;
				samp <<= 2;
				samp += s_offset;
			}
			else
			{
				samp >>= 8 - 4 * (nibble_offset & 2);
				samp &= 0xff;
				samp <<= 2;
				samp += s_offset;
			}
			samp = int(tmem16_load(tmem_instance, (samp | 0x400) ^ 1));
		}
	}

	return samp;
}

int sample_texture_copy(TileInfo tile, uint tmem_instance, ivec2 st, int s_offset, bool tlut, bool tlut_type)
{
	st.x = shift_coord(st.x, int(tile.slo), int(tile.shift_s));
	st.y = shift_coord(st.y, int(tile.tlo), int(tile.shift_t));
	st >>= 5;

	int samp;
	if (global_constants.fb_info.fb_size == 0)
	{
		samp = 0;
	}
	else if (global_constants.fb_info.fb_size == 1)
	{
		samp = sample_texture_copy_word(tile, tmem_instance, st, s_offset >> 1, tlut, tlut_type);
		samp >>= 8 - 8 * (s_offset & 1);
		samp &= 0xff;
	}
	else
	{
		samp = sample_texture_copy_word(tile, tmem_instance, st, s_offset, tlut, tlut_type);
	}

	return samp;
}

i16x2 bilinear_3tap(i16x2 t00, i16x2 t10, i16x2 t01, i16x2 t11, ivec2 frac)
{
	int sum_frac = frac.x + frac.y;
	i16x2 t_base = sum_frac >= 32 ? t11 : t00;
	i16x2 flip_frac = i16x2(sum_frac >= 32 ? (32 - frac.yx) : frac);
	i16x2 accum = (t10 - t_base) * flip_frac.x;
	accum += (t01 - t_base) * flip_frac.y;
	accum += I16_C(0x10);
	accum >>= I16_C(5);
	accum += t_base;
	return accum;
}

i16x4 texture_convert_factors(i16x4 texel_in, i16x4 factors)
{
	ivec4 texel = bitfieldExtract(ivec4(texel_in), 0, 9);

	int r = texel.b + ((factors.x * texel.g + 0x80) >> 8);
	int g = texel.b + ((factors.y * texel.r + factors.z * texel.g + 0x80) >> 8);
	int b = texel.b + ((factors.w * texel.r + 0x80) >> 8);
	int a = texel.b;
	return i16x4(r, g, b, a);
}

i16x4 sample_texture(TileInfo tile, uint tmem_instance, ivec2 st, bool tlut, bool tlut_type,
                     bool sample_quad, bool mid_texel_state, bool convert_one, bool bilerp,
                     i16x4 conversion_factors, i16x4 prev_cycle)
{
	st.x = clamp_and_shift_coord((tile.flags & TILE_INFO_CLAMP_S_BIT) != 0, st.x, int(tile.slo), int(tile.shi), int(tile.shift_s));
	st.y = clamp_and_shift_coord((tile.flags & TILE_INFO_CLAMP_T_BIT) != 0, st.y, int(tile.tlo), int(tile.thi), int(tile.shift_t));

	ivec2 frac;
	if (sample_quad || tlut)
		frac = st & 31;
	else
		frac = ivec2(0);

	int sum_frac = frac.x + frac.y;
	st >>= 5;

	int s0 = texel_mask_s(tile, st.x);
	int t0 = texel_mask_t(tile, st.y);
	int s1 = texel_mask_s(tile, st.x + 1);
	int t1 = texel_mask_t(tile, st.y + 1);

	// Very specific weird logic going on with t0 and t1.
	int tdiff = max(t1 - t0, -255);
	t1 = (t0 & 0xff) + tdiff;
	t0 &= 0xff;

	i16x4 t_base, t10, t01, t11;
	bool mid_texel = all(bvec4(mid_texel_state, bilerp, equal(frac, ivec2(0x10))));

	bool upper_lut = sum_frac >= 0x20;
	if (mid_texel)
	{
		// Ensure we sample all 4 texels.
		sum_frac = 0;
	}

	bool yuv = tile.fmt == TEXTURE_FORMAT_YUV;
	ivec2 base_st = sum_frac >= 0x20 ? ivec2(s1, t1) : ivec2(s0, t0);
	int chroma_frac = ((s0 & 1) << 4) | (frac.x >> 1);

	if (tlut)
	{
		if (!sample_quad)
		{
			// Weird mode where we sample a bilinear footprint with the 4 banks of TLUT instead.
			// Force the footprint to be sampled, but adjust the input coordinates instead.
			base_st = ivec2(s0, t0);
			s1 = s0;
			t1 = t0;
		}

		switch (int(tile.fmt))
		{
		case TEXTURE_FORMAT_RGBA:
		case TEXTURE_FORMAT_CI:
		case TEXTURE_FORMAT_IA:
		case TEXTURE_FORMAT_I:
		{
			// For TLUT, entries in the LUT are duplicated and we must make sure that we sample 3 different banks
			// when we look up the TLUT entry. In normal situations, this is irrelevant, but we're trying to be accurate here.
			bool upper = sum_frac >= 0x20;
			uint addr_xor = upper_lut ? 2 : 1;

			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_ci4_tlut(tile, tmem_instance, base_st, tile.palette, upper ? 3 : 0, addr_xor, tlut_type);
				if (bilerp)
				{
					t10 = sample_texel_ci4_tlut(tile, tmem_instance, ivec2(s1, t0), tile.palette, 1, addr_xor,
					                            tlut_type);
					t01 = sample_texel_ci4_tlut(tile, tmem_instance, ivec2(s0, t1), tile.palette, 2, addr_xor,
					                            tlut_type);
				}
				if (mid_texel)
				{
					t11 = sample_texel_ci4_tlut(tile, tmem_instance, ivec2(s1, t1), tile.palette, 3, addr_xor,
					                            tlut_type);
				}
				break;

			case 1:
				t_base = sample_texel_ci8_tlut(tile, tmem_instance, base_st, upper ? 3 : 0, addr_xor, tlut_type);
				if (bilerp)
				{
					t10 = sample_texel_ci8_tlut(tile, tmem_instance, ivec2(s1, t0), 1, addr_xor, tlut_type);
					t01 = sample_texel_ci8_tlut(tile, tmem_instance, ivec2(s0, t1), 2, addr_xor, tlut_type);
				}
				if (mid_texel)
					t11 = sample_texel_ci8_tlut(tile, tmem_instance, ivec2(s1, t1), 3, addr_xor, tlut_type);
				break;

			default:
				t_base = sample_texel_ci32_tlut(tile, tmem_instance, base_st, upper ? 3 : 0, addr_xor, tlut_type);
				if (bilerp)
				{
					t10 = sample_texel_ci32_tlut(tile, tmem_instance, ivec2(s1, t0), 1, addr_xor, tlut_type);
					t01 = sample_texel_ci32_tlut(tile, tmem_instance, ivec2(s0, t1), 2, addr_xor, tlut_type);
				}
				if (mid_texel)
					t11 = sample_texel_ci32_tlut(tile, tmem_instance, ivec2(s1, t1), 3, addr_xor, tlut_type);
				break;
			}
			break;
		}
		}
	}
	else
	{
		switch (int(tile.fmt))
		{
		case TEXTURE_FORMAT_RGBA:
			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_rgba4(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba4(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_rgba4(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba4(tile, tmem_instance, ivec2(s1, t1));
				break;

			case 1:
				t_base = sample_texel_rgba8(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba8(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_rgba8(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba8(tile, tmem_instance, ivec2(s1, t1));
				break;

			case 2:
				t_base = sample_texel_rgba16(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba16(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_rgba16(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba16(tile, tmem_instance, ivec2(s1, t1));
				break;

			case 3:
				t_base = sample_texel_rgba32(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba32(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_rgba32(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba32(tile, tmem_instance, ivec2(s1, t1));
				break;
			}
			break;

		case TEXTURE_FORMAT_YUV:
		{
			uint chroma_x0 = s0 >> 1;
			uint chroma_x1 = (s1 + (s1 - s0)) >> 1;

			// Only implement 16bpp for now. It's the only one that gives meaningful results.
			t_base = sample_texel_yuv16(tile, tmem_instance, ivec2(s0, t0), chroma_x0);
			if (sample_quad)
			{
				t10 = sample_texel_yuv16(tile, tmem_instance, ivec2(s1, t0), chroma_x1);
				t01 = sample_texel_yuv16(tile, tmem_instance, ivec2(s0, t1), chroma_x0);
				t11 = sample_texel_yuv16(tile, tmem_instance, ivec2(s1, t1), chroma_x1);
			}
			break;
		}

		case TEXTURE_FORMAT_CI:
			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_ci4(tile, tmem_instance, base_st, tile.palette);
				if (sample_quad)
				{
					t10 = sample_texel_ci4(tile, tmem_instance, ivec2(s1, t0), tile.palette);
					t01 = sample_texel_ci4(tile, tmem_instance, ivec2(s0, t1), tile.palette);
				}
				if (mid_texel)
					t11 = sample_texel_ci4(tile, tmem_instance, ivec2(s1, t1), tile.palette);
				break;

			case 1:
				t_base = sample_texel_rgba8(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba8(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_rgba8(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba8(tile, tmem_instance, ivec2(s1, t1));
				break;

			default:
				t_base = sample_texel_ci32(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ci32(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_ci32(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ci32(tile, tmem_instance, ivec2(s1, t1));
				break;
			}
			break;

		case TEXTURE_FORMAT_IA:
			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_ia4(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ia4(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_ia4(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ia4(tile, tmem_instance, ivec2(s1, t1));
				break;

			case 1:
				t_base = sample_texel_ia8(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ia8(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_ia8(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ia8(tile, tmem_instance, ivec2(s1, t1));
				break;

			case 2:
				t_base = sample_texel_ia16(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ia16(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_ia16(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ia16(tile, tmem_instance, ivec2(s1, t1));
				break;

			case 3:
				t_base = sample_texel_ci32(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ci32(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_ci32(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ci32(tile, tmem_instance, ivec2(s1, t1));
				break;
			}
			break;

		case TEXTURE_FORMAT_I:
			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_rgba4(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba4(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_rgba4(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba4(tile, tmem_instance, ivec2(s1, t1));
				break;

			case 1:
				t_base = sample_texel_rgba8(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba8(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_rgba8(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba8(tile, tmem_instance, ivec2(s1, t1));
				break;

			default:
				t_base = sample_texel_ci32(tile, tmem_instance, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ci32(tile, tmem_instance, ivec2(s1, t0));
					t01 = sample_texel_ci32(tile, tmem_instance, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ci32(tile, tmem_instance, ivec2(s1, t1));
				break;
			}
			break;
		}
	}

	i16x4 accum;

	// This is esoteric gibberish for the most part ...

	// Basic ideas seem to be:
	// - If mid_texel is enabled and we end up sampling center pixel, replace any 3-tap bilinear with 4-tap average.
	// - If YUV is used, filtering is separate for RG (chroma) and BA (luma) channels. Upper / Mid signals are separate.
	// - For YUV, sampling without bilerp with sample_quad means picking either t00 or t11, the base texel of any 3-tap bilerp plane.
	//   Chroma and Luma planes are selected separately.
	//   Then, the texel is converted.
	// - If convert_one + sample_quad + bilerp is used, a whack mode is entered where the conversion factors are dynamic.
	//   This also needs to handle variants of MID / YUV.

	if (convert_one)
	{
		// bilerp + convert_one path. !bilerp + convert_one path is trivial and does not require sampling at all.
		// It is handled outside.

		ivec4 prev_sext = bitfieldExtract(ivec4(prev_cycle), 0, 9);
		if (sample_quad)
		{
			bool mid_rg = yuv ? all(bvec3(mid_texel_state, equal(ivec2(chroma_frac, frac.y), ivec2(0x10)))) : mid_texel;
			bool mid_ba = mid_texel;

			bool upper_ba = sum_frac >= 32;
			bool upper_rg = yuv ? ((chroma_frac + frac.y) >= 32 && !mid_rg) : upper_ba;

			ivec2 factors_rg = upper_rg ? prev_sext.gr : prev_sext.rg;
			ivec2 factors_ba = upper_ba ? prev_sext.gr : prev_sext.rg;

			// t11 vs t00 selection is already done for non-YUV. YUV needs to defer here.

			ivec2 converted_rg, converted_ba;
			if (mid_rg)
			{
				converted_rg = factors_rg.r * (t01.rg - t11.rg) +
				               factors_rg.g * (t10.rg - t11.rg) +
				               ((t_base.rg - t11.rg) << 6) + 0x80;
			}
			else
			{
				ivec2 base_rg = upper_rg && yuv ? t11.xy : t_base.xy;
				converted_rg = factors_rg.r * (t10.xy - base_rg) + factors_rg.g * (t01.xy - base_rg) + 0x80;
			}

			if (mid_ba)
			{
				converted_ba = factors_ba.r * (t01.ba - t11.ba) +
				               factors_ba.g * (t10.ba - t11.ba) +
				               ((t_base.ba - t11.ba) << 6) + 0x80;
			}
			else
			{
				ivec2 base_ba = upper_ba && yuv ? t11.zw : t_base.zw;
				converted_ba = factors_ba.r * (t10.zw - base_ba) + factors_ba.g * (t01.zw - base_ba) + 0x80;
			}

			ivec4 converted = ivec4(converted_rg, converted_ba);
			converted >>= 8;
			converted += prev_sext.b;
			accum = i16x4(converted);
		}
		else
			accum = i16x4(prev_sext.bbbb);
	}
	else if (yuv)
	{
		if (sample_quad)
		{
			i16x2 accum_chroma;
			i16x2 accum_luma;

			if (bilerp)
			{
				bool mid_chroma = all(bvec3(mid_texel_state, equal(ivec2(chroma_frac, frac.y), ivec2(0x10))));
				if (mid_chroma)
					accum_chroma = (t_base.xy + t10.xy + t11.xy + t01.xy + I16_C(2)) >> I16_C(2);
				else
					accum_chroma = bilinear_3tap(t_base.xy, t10.xy, t01.xy, t11.xy, ivec2(chroma_frac, frac.y));

				if (mid_texel)
					accum_luma = (t_base.zw + t10.zw + t11.zw + t01.zw + I16_C(2)) >> I16_C(2);
				else
					accum_luma = bilinear_3tap(t_base.zw, t10.zw, t01.zw, t11.zw, frac);
			}
			else
			{
				// Weird path. Seems to pick either t00 or t11 for purposes of nearest.
				// Bilinear footprint path, except it's not doing bilinear path.
				accum_luma = frac.x + frac.y >= 32 ? t11.zw : t_base.zw;
				accum_chroma = chroma_frac + frac.y >= 32 ? t11.xy : t_base.xy;
			}

			accum = i16x4(accum_chroma, accum_luma);
		}
		else
			accum = t_base;
	}
	else if (mid_texel)
	{
		accum = (t_base + t01 + t10 + t11 + I16_C(2)) >> I16_C(2);
	}
	else if (bilerp && (sample_quad || tlut))
	{
		i16x2 flip_frac = i16x2(sum_frac >= 32 ? (32 - frac.yx) : frac);
		accum = (t10 - t_base) * flip_frac.x;
		accum += (t01 - t_base) * flip_frac.y;
		accum += I16_C(0x10);
		accum >>= I16_C(5);
		accum += t_base;
	}
	else
		accum = t_base;

	// If we don't spend math on bilerp for this cycle, we get conversion instead.
	// This happens regardless of convert_one. Convert_one in cycle 1 only means we take the
	// previous texel cycle and perform some math on it.

	if (!bilerp && !convert_one)
		accum = texture_convert_factors(accum, conversion_factors);

	return accum;
}

#ifdef TEXPACK
// Joey64 texture packs. rep comes from load_tile_replace(): x = texel offset into texpack.texels, y = replacement
// width | height << 16, z = width | height << 16 of the texture the pack key describes. The replacement spans that
// texture exactly (as GLideN64 draws it), so a tile-relative N64 texel position u maps to u * (width / original width).
// Wrap: repeat (mirrored with the mirror bit) when the tile has a mask, otherwise clamp; the N64 clamp to the tile
// bounds has already happened in clamp_and_shift_coord.
#if !(defined(TEXPACK_IMAGE) && TEXPACK_IMAGE)
vec4 texpack_st_derivs(ivec4 stzw, ivec4 dstzw_dx, ivec4 dstzw_dy, int dx, bool perspective)
{
	return vec4(0.0); // the buffer path has no mip levels
}

i16x4 texpack_texel(uint base, int w, ivec2 p)
{
	uint c = texpack.texels[base + uint(p.y * w + p.x)];
	return i16x4((uvec4(c) >> uvec4(0, 8, 16, 24)) & 0xffu);
}
#else
// Image path: rep.x = x | y << 14 of the replacement's first texel in the image. Filtered coordinates are in replacement
// texels, centres on half ones. Repeat wraps into [0, n): the gutter holds the wrapped neighbours, so the hardware
// filter blends across the seam as the four-read path does. Clamp and mirror clamp to the outer texel centres, where
// the neighbour a mirror would read is the texel itself, so the gutter is never read for them.
float texpack_wrapf(float p, float n, bool repeat, bool mirror)
{
	if (!repeat)
		return clamp(p, 0.5, n - 0.5);
	if (mirror)
	{
		float m = mod(p, 2.0 * n);
		m = m < n ? m : 2.0 * n - m;
		return clamp(m, 0.5, n - 0.5);
	}
	return mod(p, n);
}

// Mip levels (rep.w bit 1): level l is max(1, w >> l) x max(1, h >> l), each with its own 1-texel gutter. The chain runs
// down to 1 x 1 (the loader uses the same rule). Replacements at least 8 tall (queue 5u, 2026-11-29): level 1 sits right
// of level 0 at its top, levels 2 and on left to right under level 1, so the slot is about 1.5 x w wide instead of 2 x w.
// Shorter ones: every level left to right on the replacement's row.
int texpack_levels(ivec2 size)
{
	return findMSB(max(size.x, size.y)) + 1;
}

// st per output pixel along x and y (st units: 1/32 N64 texel, before the tile shift), from the primitive's
// gradients at this pixel, perspective-correct: (ds/dx, dt/dx, ds/dy, dt/dy). Zero where w has no valid value.
vec4 texpack_st_derivs(ivec4 stzw, ivec4 dstzw_dx, ivec4 dstzw_dy, int dx, bool perspective)
{
	ivec3 sx = SLX(dstzw_dx.xyw & ~0x1f);
	ivec3 sy = SLY(dstzw_dy.xyw & ~0x7fff);
	ivec3 stw = stzw.xyw + sx * dx;
	vec3 v = vec3(stw), gx = vec3(sx), gy = vec3(sy);
	if (!perspective)
		return vec4(gx.xy, gy.xy) * (1.0 / 65536.0);
	if ((stw.z >> 16) <= 0)
		return vec4(0.0);
	// st = 32768 * s / w (perspective_divide: s16 by s1.15), so d(st) = 32768 * (ds * w - s * dw) / w^2.
	float k = 32768.0 / (v.z * v.z);
	return k * vec4(gx.xy * v.z - v.xy * gx.z, gy.xy * v.z - v.xy * gy.z);
}

float texpack_shift_factor(int shift)
{
	return shift < 11 ? 1.0 / float(1 << shift) : float(1 << (16 - shift));
}

vec4 texpack_bilinear(ivec2 origin, ivec2 size, vec2 p, bvec2 repeat, bvec2 mirror)
{
	p.x = texpack_wrapf(p.x, float(size.x), repeat.x, mirror.x);
	p.y = texpack_wrapf(p.y, float(size.y), repeat.y, mirror.y);
	return textureLod(texpack_image, (vec2(origin) + p) / vec2(textureSize(texpack_image, 0)), 0.0);
}

// Level l's origin and size.
void texpack_level(ivec2 origin, ivec2 size, int l, out ivec2 lo, out ivec2 ls)
{
	ls = max(ivec2(1), size >> l);
#if TEXPACK_PREFIX
	// Sum the widths of earlier mip levels. The sum of all right shifts of
	// a nonnegative integer w, including w itself, is 2*w - bitCount(w).
	int w = size.x;
	int tail = w >> l;
	int dx = 2 * (w - tail) - bitCount(w) + bitCount(tail) + 2 * l;
	dx += max(0, l - 1 - findMSB(w));
	bool below = size.y >= 8 && l >= 2;
	if (below)
		dx -= max(1, w >> 1) + 2;
	lo = origin + ivec2(dx, below ? (size.y >> 1) + 2 : 0);
#else
	if (l > 0 && size.y >= 8)
	{
		int x = origin.x + size.x + 2;
		for (int i = 2; i < l; i++)
			x += max(1, size.x >> i) + 2;
		lo = ivec2(x, l == 1 ? origin.y : origin.y + max(1, size.y >> 1) + 2);
		return;
	}
	int x = origin.x;
	for (int i = 0; i < l; i++)
		x += max(1, size.x >> i) + 2;
	lo = ivec2(x, origin.y);
#endif
}
#endif

int texpack_wrap(int i, int n, bool repeat, bool mirror)
{
	if (!repeat)
		return clamp(i, 0, n - 1);
	if (mirror)
	{
		int m = i % (2 * n);
		if (m < 0)
			m += 2 * n;
		return m < n ? m : 2 * n - 1 - m;
	}
	int m = i % n;
	return m < 0 ? m + n : m;
}

#ifndef TEXPACK_ANISO
#define TEXPACK_ANISO 4 // most samples along a slanted surface's long axis (1 = plain trilinear)
#endif
i16x4 sample_replacement(TileInfo tile, uvec4 rep, ivec2 st, bool bilinear, bool convert, i16x4 conversion_factors,
                         vec4 st_derivs)
{
#if defined(TEXPACK_NEAREST) && TEXPACK_NEAREST
	bilinear = false; // dev measurement: what the bilinear path costs
#endif
	// The same coordinates without the N64 clamp, for the clamped edges below.
	ivec2 st_free = ivec2(clamp_and_shift_coord(false, st.x, int(tile.slo), int(tile.shi), int(tile.shift_s)),
	                      clamp_and_shift_coord(false, st.y, int(tile.tlo), int(tile.thi), int(tile.shift_t)));
	st.x = clamp_and_shift_coord((tile.flags & TILE_INFO_CLAMP_S_BIT) != 0, st.x, int(tile.slo), int(tile.shi), int(tile.shift_s));
	st.y = clamp_and_shift_coord((tile.flags & TILE_INFO_CLAMP_T_BIT) != 0, st.y, int(tile.tlo), int(tile.thi), int(tile.shift_t));

	ivec2 size = ivec2(rep.y & 0xffffu, rep.y >> 16u);
	vec2 scale = vec2(size) / vec2(uvec2(rep.z & 0xffffu, rep.z >> 16u));
	// A clamped axis whose clamp span fits inside the mask never wraps on the N64 (clamp_and_shift_coord keeps it in
	// [0, span - 1]), so the replacement is clamped too: else a bilinear read past the last texel's centre, which an
	// upscaled replacement makes (up to half an N64 texel), blends in the far edge from the wrap gutter (pack check
	// layer 3, 2026-12-06; GLideN64 clamps such textures to the edge).
	// A tile with no mask never wraps either (set_tile turns its clamp on): most HUD and menu rectangles. It was left
	// out of this test (code review 2026-12-08), so the edge reads below missed them.
	ivec2 span = ivec2(((int(tile.shi) >> 2) - (int(tile.slo) >> 2)) & 0x3ff, ((int(tile.thi) >> 2) - (int(tile.tlo) >> 2)) & 0x3ff) + 1;
	bvec2 clamped = bvec2((tile.flags & TILE_INFO_CLAMP_S_BIT) != 0 && (tile.mask_s == 0 || span.x <= (1 << int(tile.mask_s))),
	                      (tile.flags & TILE_INFO_CLAMP_T_BIT) != 0 && (tile.mask_t == 0 || span.y <= (1 << int(tile.mask_t))));
	bvec2 repeat = bvec2(tile.mask_s != 0 && !clamped.x, tile.mask_t != 0 && !clamped.y);
	bvec2 mirror = bvec2((tile.flags & TILE_INFO_MIRROR_S_BIT) != 0, (tile.flags & TILE_INFO_MIRROR_T_BIT) != 0);
	vec2 u = vec2(st) * (1.0 / 32.0);
	// A clamped axis stops at the first and last N64 texel's centre, which is right for the N64's own texels, but an
	// upscaled draw's samples between that centre and the rect's edge then all read the replacement at that centre:
	// its outer half texel (scale / 2 replacement texels) never shows, cutting round art flat at the edges (Paper
	// Mario's partner rank orbs and Star Energy stars with PMRHD at 4x, 2026-12-08; GLideN64 draws them whole). The
	// replacement is read out to the rect's edge instead, half a texel past each end centre; texpack_wrapf still
	// clamps to the replacement's own edge texels, so nothing from the gutter comes in. A point read takes texel i as
	// [i, i + 1) (floor), so it goes on to the span's far edge; stopping half a texel short dropped the replacement's
	// last scale / 2 columns and rows there.
	vec2 edge_lo = vec2(bilinear ? -0.5 : 0.0), edge_hi = vec2(span) - (bilinear ? 0.5 : 1.0 / 32.0);
	if (clamped.x)
		u.x = clamp(float(st_free.x) * (1.0 / 32.0), edge_lo.x, edge_hi.x);
	if (clamped.y)
		u.y = clamp(float(st_free.y) * (1.0 / 32.0), edge_lo.y, edge_hi.y);

	i16x4 accum;
#if defined(TEXPACK_IMAGE) && TEXPACK_IMAGE
	ivec2 origin = ivec2(int(rep.x & 0x3fffu), int(rep.x >> 14u));
	if (bilinear)
	{
		vec2 p = (u + 0.5) * scale;
		vec4 c;
		float lod = 0.0;
		// Anisotropic (pack check layer 2, 2026-12-06: OoT Reloaded walls and stairs at an angle were much softer than
		// GLideN64's, which samples HD textures with no mip levels): the level comes from the footprint's short axis
		// (its long axis over n, n <= TEXPACK_ANISO), and n trilinear samples are spread along the long axis, as GPU
		// anisotropic filtering does; surfaces facing the camera (n = 1) sample exactly as before.
		int n = 1;
		vec2 major = vec2(0.0);
#if !(defined(TEXPACK_NOMIPS) && TEXPACK_NOMIPS)
		if ((rep.w & 2u) != 0u)
		{
			// replacement texels per output pixel: st units / 32, times the tile shift, times the replacement's scale
			vec2 k = scale * (1.0 / 32.0) * vec2(texpack_shift_factor(int(tile.shift_s)), texpack_shift_factor(int(tile.shift_t)));
			vec2 gx = st_derivs.xy * k, gy = st_derivs.zw * k;
			float lx = length(gx), ly = length(gy);
			float rmax = max(lx, ly), rmin = min(lx, ly);
#if TEXPACK_ANISO > 1
			n = clamp(int(ceil(rmax / max(rmin, 1e-6) - 0.01)), 1, TEXPACK_ANISO);
			major = lx >= ly ? gx : gy;
#endif
			lod = clamp(log2(max(rmax / float(n), 1e-6)), 0.0, float(texpack_levels(size) - 1));
		}
#endif
		int l0 = int(lod);
		float f = lod - float(l0);
		ivec2 o0, s0, o1, s1;
		texpack_level(origin, size, l0, o0, s0);
		if (f > 0.0)
		{
#if TEXPACK_PREFIX
			s1 = max(ivec2(1), s0 >> 1);
			o1 = o0 + (size.y >= 8 && l0 == 1 ? ivec2(0, s0.y + 2) : ivec2(s0.x + 2, 0));
#else
			texpack_level(origin, size, l0 + 1, o1, s1);
#endif
		}
		c = vec4(0.0);
		for (int i = 0; i < n; i++)
		{
			vec2 q = p + major * ((float(i) + 0.5) / float(n) - 0.5);
			vec4 ci = texpack_bilinear(o0, s0, q * vec2(s0) / vec2(size), repeat, mirror);
			if (f > 0.0)
				ci = mix(ci, texpack_bilinear(o1, s1, q * vec2(s1) / vec2(size), repeat, mirror), f);
			c += ci;
		}
		c *= 1.0 / float(n);
		accum = i16x4(round(c * 255.0));
	}
	else
	{
		ivec2 p = ivec2(floor(u * scale));
		p.x = texpack_wrap(p.x, size.x, repeat.x, mirror.x);
		p.y = texpack_wrap(p.y, size.y, repeat.y, mirror.y);
		accum = i16x4(round(texelFetch(texpack_image, origin + p, 0) * 255.0));
	}
#else
	if (bilinear)
	{
		// N64 texel centres sit on whole coordinates; the replacement's texel centres on half ones.
		vec2 p = (u + 0.5) * scale - 0.5;
		vec2 pf = floor(p);
		vec2 f = p - pf;
		ivec2 p0 = ivec2(pf);
		int x0 = texpack_wrap(p0.x, size.x, repeat.x, mirror.x);
		int x1 = texpack_wrap(p0.x + 1, size.x, repeat.x, mirror.x);
		int y0 = texpack_wrap(p0.y, size.y, repeat.y, mirror.y);
		int y1 = texpack_wrap(p0.y + 1, size.y, repeat.y, mirror.y);
		vec4 t00 = vec4(texpack_texel(rep.x, size.x, ivec2(x0, y0)));
		vec4 t10 = vec4(texpack_texel(rep.x, size.x, ivec2(x1, y0)));
		vec4 t01 = vec4(texpack_texel(rep.x, size.x, ivec2(x0, y1)));
		vec4 t11 = vec4(texpack_texel(rep.x, size.x, ivec2(x1, y1)));
		accum = i16x4(round(mix(mix(t00, t10, f.x), mix(t01, t11, f.x), f.y)));
	}
	else
	{
		ivec2 p = ivec2(floor(u * scale));
		p.x = texpack_wrap(p.x, size.x, repeat.x, mirror.x);
		p.y = texpack_wrap(p.y, size.y, repeat.y, mirror.y);
		accum = texpack_texel(rep.x, size.x, p);
	}
#endif

	// As sample_texture: a cycle that spends no math on bilerp gets the conversion instead.
	if (convert)
		accum = texture_convert_factors(accum, conversion_factors);
	return accum;
}
#endif

void compute_lod_2cycle(inout uint tile0, inout uint tile1, out i16 lod_frac, uint max_level, int min_lod,
                        ivec2 st, ivec2 st_dx, ivec2 st_dy,
                        bool perspective_overflow, bool tex_lod_en, bool sharpen_tex_en, bool detail_tex_en)
{
	bool magnify = false;
	bool distant = false;

	uint tile_offset = 0;

	if (perspective_overflow)
	{
		distant = true;
		lod_frac = i16(0xff);
	}
	else
	{
		ivec2 dx = st_dx - st;
		// Kinda abs, except it's 1 less than expected if negative.
		dx ^= dx >> 31;
		ivec2 dy = st_dy - st;
		// Kinda abs, except it's 1 less than expected if negative.
		dy ^= dy >> 31;

		ivec2 max_d2 = max(dx, dy);
		int max_d = max(max_d2.x, max_d2.y);

		if (max_d >= 0x4000)
		{
			distant = true;
			lod_frac = i16(0xff);
			tile_offset = max_level;
		}
		else if (max_d < 32) // LOD < 0
		{
			distant = max_level == 0u;
			magnify = true;

			if (!sharpen_tex_en && !detail_tex_en)
				lod_frac = i16(distant ? 0xff : 0);
			else
				lod_frac = i16((max(min_lod, max_d) << 3) + (sharpen_tex_en ? -0x100 : 0));
		}
		else
		{
			int mip_base = max(findMSB(max_d >> 5), 0);
			distant = mip_base >= max_level;

			if (distant && !sharpen_tex_en && !detail_tex_en)
			{
				lod_frac = i16(0xff);
			}
			else
			{
				lod_frac = i16(((max_d << 3) >> mip_base) & 0xff);
				tile_offset = mip_base;
			}
		}
	}

	if (tex_lod_en)
	{
		if (distant)
			tile_offset = max_level;

		if (!detail_tex_en)
		{
			tile0 = (tile0 + tile_offset) & 7u;
			if (distant || (!sharpen_tex_en && magnify))
				tile1 = tile0;
			else
				tile1 = (tile0 + 1) & 7;
		}
		else
		{
			tile1 = (tile0 + tile_offset + ((distant || magnify) ? 1 : 2)) & 7u;
			tile0 = (tile0 + tile_offset + (magnify ? 0 : 1)) & 7u;
		}
	}
}

#endif
