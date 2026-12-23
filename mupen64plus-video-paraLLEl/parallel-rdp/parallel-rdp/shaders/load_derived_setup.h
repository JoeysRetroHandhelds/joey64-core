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

#ifndef LOAD_DERIVED_SETUP_H_
#define LOAD_DERIVED_SETUP_H_

DerivedSetup load_derived_setup(uint index)
{
#if TB
	int b = int(index) * 4;
	uvec4 a0 = texelFetch(tb_derived, b);
	uvec4 a1 = texelFetch(tb_derived, b + 1);
	uvec4 a2 = texelFetch(tb_derived, b + 2);
	uvec4 a3 = texelFetch(tb_derived, b + 3);
	return DerivedSetup(
			SA_U8X4(unpack_mem_u8x4(a0.x)), SA_U8X4(unpack_mem_u8x4(a0.y)), SA_U8X4(unpack_mem_u8x4(a0.z)), SA_U8X4(unpack_mem_u8x4(a0.w)),
			SA_U8X4(unpack_mem_u8x4(a1.x)), SA_U8X4(unpack_mem_u8x4(a1.y)), SA_U8X4(unpack_mem_u8x4(a1.z)), SA_U8X4(unpack_mem_u8x4(a1.w)),
			SA_U8X4(unpack_mem_u8x4(a2.x)), SA_U8X4(unpack_mem_u8x4(a2.y)), a2.z,
			u16(unpack_mem_u16(a2.w, 0)), SA_U8(unpack_mem_u8(a2.w >> 16u, 0)), SA_U8(unpack_mem_u8(a2.w >> 16u, 1)),
			i16x4(unpack_mem_i16(a3.x, 0), unpack_mem_i16(a3.x, 1), unpack_mem_i16(a3.y, 0), unpack_mem_i16(a3.y, 1)),
			u16x4(unpack_mem_u16(a3.z, 0), unpack_mem_u16(a3.z, 1), unpack_mem_u16(a3.w, 0), unpack_mem_u16(a3.w, 1)));
#elif SMALL_TYPES && !NO_STORAGE_8BIT
	return derived_setup.elems[index];
#else
#if NO_STORAGE_8BIT
#if NO_STORAGE_16BIT
	uint dz_word = derived_setup.elems[index].dz_dz_compressed_min_lod;
	uint dz_compressed_min_lod = dz_word >> 16u;
	uvec2 f = derived_setup.elems[index].factors;
	uvec2 kw = derived_setup.elems[index].key_width;
#else
	uint dz_compressed_min_lod = uint(derived_setup.elems[index].dz_compressed_min_lod);
#endif
	return DerivedSetup(
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].constant_muladd0_packed)),
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].constant_mulsub0_packed)),
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].constant_mul0_packed)),
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].constant_add0_packed)),
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].constant_muladd1_packed)),
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].constant_mulsub1_packed)),
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].constant_mul1_packed)),
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].constant_add1_packed)),
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].fog_color_packed)),
			SA_U8X4(unpack_mem_u8x4(derived_setup.elems[index].blend_color_packed)),
			uint(derived_setup.elems[index].fill_color),
#if NO_STORAGE_16BIT
			u16(unpack_mem_u16(dz_word, 0)),
			SA_U8(unpack_mem_u8(dz_compressed_min_lod, 0)),
			SA_U8(unpack_mem_u8(dz_compressed_min_lod, 1)),
			i16x4(unpack_mem_i16(f.x, 0), unpack_mem_i16(f.x, 1), unpack_mem_i16(f.y, 0), unpack_mem_i16(f.y, 1)),
			u16x4(unpack_mem_u16(kw.x, 0), unpack_mem_u16(kw.x, 1), unpack_mem_u16(kw.y, 0), unpack_mem_u16(kw.y, 1)));
#else
			u16(derived_setup.elems[index].dz),
			SA_U8(unpack_mem_u8(dz_compressed_min_lod, 0)),
			SA_U8(unpack_mem_u8(dz_compressed_min_lod, 1)),
			i16x4(derived_setup.elems[index].factors),
			u16x4(derived_setup.elems[index].key_width));
#endif
#else
	return DerivedSetup(
			u8x4(derived_setup.elems[index].constant_muladd0),
			u8x4(derived_setup.elems[index].constant_mulsub0),
			u8x4(derived_setup.elems[index].constant_mul0),
			u8x4(derived_setup.elems[index].constant_add0),
			u8x4(derived_setup.elems[index].constant_muladd1),
			u8x4(derived_setup.elems[index].constant_mulsub1),
			u8x4(derived_setup.elems[index].constant_mul1),
			u8x4(derived_setup.elems[index].constant_add1),
			u8x4(derived_setup.elems[index].fog_color),
			u8x4(derived_setup.elems[index].blend_color),
			uint(derived_setup.elems[index].fill_color),
			u16(derived_setup.elems[index].dz),
			u8(derived_setup.elems[index].dz_compressed),
			u8(derived_setup.elems[index].min_lod),
			i16x4(derived_setup.elems[index].factors),
			u16x4(derived_setup.elems[index].key_width));
#endif
#endif
}

#endif