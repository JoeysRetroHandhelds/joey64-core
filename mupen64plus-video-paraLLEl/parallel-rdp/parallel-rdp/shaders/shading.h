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

#ifndef SHADING_H_
#define SHADING_H_

#ifdef RASTERIZER_SPEC_CONSTANT
#if SCALE_ANY
const int SCALE_X = (DITHER_TEX_SIZE_TEX_FMT >> 24) & 15;
const int SCALE_Y = (DITHER_TEX_SIZE_TEX_FMT >> 28) & 15;
#else
const int SCALING_LOG2 = int((uint(STATIC_STATE_FLAGS) >> uint(RASTERIZATION_UPSCALING_LOG2_BIT_OFFSET)) & 3u);
const int SCALING_FACTOR = 1 << SCALING_LOG2;
#endif
#endif

#include "coverage.h"
#include "interpolation.h"
#include "perspective.h"
#include "texture.h"
#include "dither.h"
#include "combiner.h"

#ifdef TEXPACK
// Renderer::pack_tile_bits reserves the top two available bits of constant 7
// for fixed replacement reads. The general pipeline still checks each tile.
bool fixed_replacement(int texel)
{
#if defined(RASTERIZER_SPEC_CONSTANT) && TEXPACK_DIRECT
	return (STATIC_STATE_FLAGS & RASTERIZATION_USE_SPECIALIZATION_CONSTANT_BIT) != 0 &&
	       (DITHER_TEX_SIZE_TEX_FMT & (1 << (30 - texel))) != 0;
#else
	return false;
#endif
}
#endif

// interpolate_stz's depth alone.
int interpolate_z_only(ivec4 stzw, ivec4 dstzw_dx, ivec4 dstzw_dy, int dx, int coverage)
{
	int z = stzw.z + dstzw_dx.z * SDX(dx) + SZX(dstzw_dx.z) * SMX(dx);
	int snapped_z = z >> 10;
	int first_coverage = findLSB(coverage);
	int yoff = first_coverage >> 1;
	int xoff = ((first_coverage & 1) << 1) + (yoff & I16_C(1));
#if SCALE_ANY
	snapped_z = scale_centroid_z(snapped_z, xoff, yoff, dstzw_dx.z >> 10, dstzw_dy.z >> 10);
#else
	snapped_z <<= 2 + SCALING_LOG2;
	snapped_z += xoff * (dstzw_dx.z >> 10) + yoff * (dstzw_dy.z >> 10);
	snapped_z >>= 5 + SCALING_LOG2;
#endif
	return clamp_z(snapped_z);
}

#if QUAD_SHADE
// What a 2x2 block's first shaded pixel leaves for the other three (rasterizer.comp's QUAD_SHADE).
struct QuadShared
{
	bool valid;
	u8x4 shade;
	i16x4 texel0;
	i16x4 texel1;
	i16 lod_frac;
};

bool shade_pixel(int x, int y, uint primitive_index, out ShadedData shaded, inout QuadShared qs)
#else
#define JOEY_NEXT_SPAN (SCALE_Y * span_offsets.offset + (y - SCALE_Y * span_offsets.ylo + 1))
#if TB
#define JOEY_NEXT_VALID (uint(texelFetch(tb_span, JOEY_NEXT_SPAN * 4 + 3).w) >> 16u) != 0u
#define JOEY_NEXT_STW texelFetch(tb_span, JOEY_NEXT_SPAN * 4 + 1).xyw >> 16
#define JOEY_Z_SPAN texelFetch(tb_span, int(z_span_index) * 4 + 1)
#define JOEY_Z_DX texelFetch(tb_attr, int(primitive_index) * 8 + 5)
#define JOEY_Z_DY texelFetch(tb_attr, int(primitive_index) * 8 + 7)
#else
#define JOEY_NEXT_VALID uint(span_setup_valid_line(span_setups.elems[JOEY_NEXT_SPAN])) != 0u
#define JOEY_NEXT_STW span_setups.elems[JOEY_NEXT_SPAN].stzw.xyw >> 16
#define JOEY_Z_SPAN span_setups.elems[z_span_index].stzw
#define JOEY_Z_DX attribute_setup.elems[primitive_index].dstzw_dx
#define JOEY_Z_DY attribute_setup.elems[primitive_index].dstzw_dy
#endif
bool shade_pixel(int x, int y, uint primitive_index, out ShadedData shaded)
#endif
{
	SpanInfoOffsets span_offsets = load_span_offsets(primitive_index);
	if ((y < (SCALE_Y * span_offsets.ylo)) || (y > (span_offsets.yhi * SCALE_Y + (SCALE_Y - 1))))
		return false;

	uint setup_flags = uint(triangle_setup_flags(primitive_index));
#if SCALE_ANY && !SCALE_EXACT
	// Joey64: a primitive drawn at native resolution takes its dither by native pixel, as at 1x. By sample, a factor of 4
	// always hits the matrix's first column and the dither is gone (stripes with 4 across and 3 down).
	int dither_x = x, dither_y = y;
#else
#define dither_x x
#define dither_y y
#endif
	if (SCALE_ABOVE_1)
	{
		if ((setup_flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) != 0u)
		{
#if SCALE_ANY
#if !SCALE_EXACT
			dither_x = SDX(x);
			dither_y = SDY(y);
#endif
			x -= SMX(x);
			y -= SMY(y);
#else
			x &= ~(SCALING_FACTOR - 1);
			y &= ~(SCALING_FACTOR - 1);
#endif
		}
	}

	SpanSetup span_setup = load_span_setup(SCALE_Y * span_offsets.offset + (y - SCALE_Y * span_offsets.ylo));
	if (span_setup.valid_line == U16_C(0))
		return false;

	uint setup_tile = uint(triangle_setup_tile(primitive_index));
	AttributeSetup attr = load_attribute_setup(primitive_index);

	uvec4 states = uvec4(instance_static_depth_tmem(primitive_index));
	uint static_state_index = states.x;
	uint tmem_instance_index = states.z;

	StaticRasterizationState static_state = load_static_rasterization_state(static_state_index);
	uint static_state_flags = static_state.flags;
	int static_state_dither = static_state.dither;
	u8x4 combiner_inputs_rgb0 = static_state.combiner_inputs_rgb0;
	u8x4 combiner_inputs_alpha0 = static_state.combiner_inputs_alpha0;
	u8x4 combiner_inputs_rgb1 = static_state.combiner_inputs_rgb1;
	u8x4 combiner_inputs_alpha1 = static_state.combiner_inputs_alpha1;

#ifdef RASTERIZER_SPEC_CONSTANT
	if ((STATIC_STATE_FLAGS & RASTERIZATION_USE_SPECIALIZATION_CONSTANT_BIT) != 0)
	{
		static_state_flags = STATIC_STATE_FLAGS;
		static_state_dither = DITHER;

		combiner_inputs_rgb0.x = u8(COMBINER_INPUT_RGB0_MULADD);
		combiner_inputs_rgb0.y = u8(COMBINER_INPUT_RGB0_MULSUB);
		combiner_inputs_rgb0.z = u8(COMBINER_INPUT_RGB0_MUL);
		combiner_inputs_rgb0.w = u8(COMBINER_INPUT_RGB0_ADD);

		combiner_inputs_alpha0.x = u8(COMBINER_INPUT_ALPHA0_MULADD);
		combiner_inputs_alpha0.y = u8(COMBINER_INPUT_ALPHA0_MULSUB);
		combiner_inputs_alpha0.z = u8(COMBINER_INPUT_ALPHA0_MUL);
		combiner_inputs_alpha0.w = u8(COMBINER_INPUT_ALPHA0_ADD);

		combiner_inputs_rgb1.x = u8(COMBINER_INPUT_RGB1_MULADD);
		combiner_inputs_rgb1.y = u8(COMBINER_INPUT_RGB1_MULSUB);
		combiner_inputs_rgb1.z = u8(COMBINER_INPUT_RGB1_MUL);
		combiner_inputs_rgb1.w = u8(COMBINER_INPUT_RGB1_ADD);

		combiner_inputs_alpha1.x = u8(COMBINER_INPUT_ALPHA1_MULADD);
		combiner_inputs_alpha1.y = u8(COMBINER_INPUT_ALPHA1_MULSUB);
		combiner_inputs_alpha1.z = u8(COMBINER_INPUT_ALPHA1_MUL);
		combiner_inputs_alpha1.w = u8(COMBINER_INPUT_ALPHA1_ADD);
	}
#endif

	// This is a great case for specialization constants.
	bool tlut = (static_state_flags & RASTERIZATION_TLUT_BIT) != 0;
	bool tlut_type = (static_state_flags & RASTERIZATION_TLUT_TYPE_BIT) != 0;
	bool sample_quad = (static_state_flags & RASTERIZATION_SAMPLE_MODE_BIT) != 0;
	bool cvg_times_alpha = (static_state_flags & RASTERIZATION_CVG_TIMES_ALPHA_BIT) != 0;
	bool alpha_cvg_select = (static_state_flags & RASTERIZATION_ALPHA_CVG_SELECT_BIT) != 0;
	bool perspective = (static_state_flags & RASTERIZATION_PERSPECTIVE_CORRECT_BIT) != 0;
	bool tex_lod_en = (static_state_flags & RASTERIZATION_TEX_LOD_ENABLE_BIT) != 0;
	bool sharpen_lod_en = (static_state_flags & RASTERIZATION_SHARPEN_LOD_ENABLE_BIT) != 0;
	bool detail_lod_en = (static_state_flags & RASTERIZATION_DETAIL_LOD_ENABLE_BIT) != 0;
	bool aa_enable = (static_state_flags & RASTERIZATION_AA_BIT) != 0;
	bool multi_cycle = (static_state_flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0;
	bool interlace_en = (static_state_flags & RASTERIZATION_INTERLACE_FIELD_BIT) != 0;
	bool fill_en = (static_state_flags & RASTERIZATION_FILL_BIT) != 0;
	bool copy_en = (static_state_flags & RASTERIZATION_COPY_BIT) != 0;
#if GE8300_ALPHA_EXTRACT
	// GE8300 driver 0x542d78 misreads the dynamic bit-15 mask in the
	// general rasterizer. Keep the unsigned extract explicit in SPIR-V.
	bool alpha_test = bitfieldExtract(static_state_flags, 15, 1) == 1u;
#else
	bool alpha_test = (static_state_flags & RASTERIZATION_ALPHA_TEST_BIT) != 0;
#endif
	bool alpha_test_dither = (static_state_flags & RASTERIZATION_ALPHA_TEST_DITHER_BIT) != 0;
	bool mid_texel = (static_state_flags & RASTERIZATION_SAMPLE_MID_TEXEL_BIT) != 0;
	bool uses_texel0 = (static_state_flags & RASTERIZATION_USES_TEXEL0_BIT) != 0;
	bool uses_texel1 = (static_state_flags & RASTERIZATION_USES_TEXEL1_BIT) != 0;
	bool uses_pipelined_texel1 = (static_state_flags & RASTERIZATION_USES_PIPELINED_TEXEL1_BIT) != 0;
	bool uses_lod = (static_state_flags & RASTERIZATION_USES_LOD_BIT) != 0;
	bool convert_one = (static_state_flags & RASTERIZATION_CONVERT_ONE_BIT) != 0;
	bool bilerp0 = (static_state_flags & RASTERIZATION_BILERP_0_BIT) != 0;
	bool bilerp1 = (static_state_flags & RASTERIZATION_BILERP_1_BIT) != 0;
	bool key_en = (static_state_flags & RASTERIZATION_KEY_ENABLE_BIT) != 0u;

	if ((static_state_flags & RASTERIZATION_NEED_NOISE_BIT) != 0)
		reseed_noise(x, y, primitive_index + global_constants.fb_info.base_primitive_index);

	bool flip = (setup_flags & TRIANGLE_SETUP_FLIP_BIT) != 0;

	if (copy_en)
	{
		bool valid = x >= span_setup.start_x && x <= span_setup.end_x;
		if (!valid)
			return false;

		ivec2 st;
		int s_offset;
		interpolate_st_copy(span_setup, attr.dstzw_dx, x, perspective, flip, st, s_offset);

		uint tile0 = uint(setup_tile) & 7u;
		uint tile_info_index0 = uint(instance_tile_info(primitive_index, tile0));
		TileInfo tile_info0 = load_tile_info(tile_info_index0);
#ifdef RASTERIZER_SPEC_CONSTANT
		if ((STATIC_STATE_FLAGS & RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT) != 0)
		{
			tile_info0.fmt = u8(TEX_FMT);
			tile_info0.size = u8(TEX_SIZE);
		}
#endif
		int texel0;
#ifdef TEXPACK
		// Joey64 texture packs in copy mode (Paper Mario's title and file select backgrounds are copy-mode texture
		// rectangles): the stock copy pipe moves TMEM words untouched, so a replaced tile was drawn with its own
		// texels. With a replacement on a 16-bit frame buffer, its colour goes in as the RGBA5551 word copy mode would
		// write. Copy mode steps one texel per N64 pixel; the upscaled pixel's place inside that texel (the copy pipe
		// repeats the texel there) picks the replacement's finer texels.
		uvec4 rep0 = load_tile_replace(tile_info_index0);
		if (rep0.w != 0u && global_constants.fb_info.fb_size == 2 && int(tile_info0.fmt) != TEXTURE_FORMAT_YUV)
		{
			int dx_full = flip ? (x - span_setup.start_x) : (span_setup.end_x - x);
			ivec2 st_fine = st;
			st_fine.x += (s_offset << 5) + SDX(SMX(dx_full) << 5);
			// at the sub-pixel's centre, as GLideN64 samples (else up to (SF - 1) / (2 SF) of a texel past the
			// last one at the right and bottom edges, wrapping in the other edge). t steps by 1/SF texel per
			// upscaled row when dtdy is 1, as copy mode draws nearly always.
			// Filtered or point read as the game's filter mode says, as GLideN64 does in copy mode too (code review
			// 2026-12-08: always filtered before). Bilinear reads take a whole st as a texel's centre, point reads as
			// its corner, so the centring differs as in op_texture_rectangle.
			if (sample_quad)
#if SCALE_ANY
				st_fine -= ivec2(SDX(16 * (SCALE_X - 1)), SDY(16 * (SCALE_Y - 1)));
			else
				st_fine += ivec2(SDX(16), SDY(16));
			i16x4 c = sample_replacement(tile_info0, rep0, st_fine, sample_quad, false, i16x4(0),
			                             vec4(32.0 / float(SCALE_X), 0.0, 0.0, 32.0 / float(SCALE_Y)));
#else
				st_fine -= ivec2((16 * (SCALING_FACTOR - 1)) >> SCALING_LOG2);
			else
				st_fine += ivec2(16 >> SCALING_LOG2);
			const float d = 32.0 / float(SCALING_FACTOR);
			i16x4 c = sample_replacement(tile_info0, rep0, st_fine, sample_quad, false, i16x4(0), vec4(d, 0.0, 0.0, d));
#endif
			ivec4 ci = clamp(ivec4(c), ivec4(0), ivec4(255));
			texel0 = ((ci.r >> 3) << 11) | ((ci.g >> 3) << 6) | ((ci.b >> 3) << 1) | (ci.a >= 128 ? 1 : 0);
		}
		else
#endif
		texel0 = sample_texture_copy(tile_info0, tmem_instance_index, st, s_offset, tlut, tlut_type);
		shaded.z_dith = texel0;
		shaded.coverage_count = U8_C(COVERAGE_COPY_BIT);

		if (alpha_test && global_constants.fb_info.fb_size == 2 && (texel0 & 1) == 0)
			return false;

		return true;
	}
	else if (fill_en)
	{
		shaded.coverage_count = U8_C(COVERAGE_FILL_BIT);
		return x >= span_setup.start_x && x <= span_setup.end_x;
	}

	int coverage = compute_coverage(span_setup.xleft, span_setup.xright, x);
#if SCALE_ANY
	if (SCALE_X > 8 && x >= 0x1fff) // past what xleft and xright's 16 bits reach (span_setup.comp)
		coverage = 0;
#endif

	// There is no way we can gain coverage here.
	// Reject work as fast as possible.
	if (coverage == 0)
		return false;

	int coverage_count = bitCount(coverage);

	// If we're not using AA, only the first coverage bit is relevant.
	if (!aa_enable && (coverage & 1) == 0)
		return false;

	DerivedSetup derived = load_derived_setup(primitive_index);

	int dx = x - span_setup.interpolation_base_x;
	int interpolation_direction = flip ? 1 : -1;

	u8x4 shade;
	ivec2 st, st_dx, st_dy;
	int z;
	bool perspective_overflow = false;
	i16 lod_frac;
	i16x4 texel0, texel1;

#if QUAD_SHADE
	// Not for what reads its own pixel's place: noise, the pipelined texel1 (the next pixel), native-res primitives.
	bool quad_ok = SCALE_ABOVE_1 && (setup_flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) == 0u &&
	               !uses_pipelined_texel1 && (static_state_flags & RASTERIZATION_NEED_NOISE_BIT) == 0u;
	if (quad_ok && qs.valid)
	{
		shade = qs.shade;
		texel0 = qs.texel0;
		texel1 = qs.texel1;
		lod_frac = qs.lod_frac;
		z = interpolate_z_only(span_setup.stzw, attr.dstzw_dx, attr.dstzw_dy, dx, coverage);
	}
	else
	{
#endif
	// Interpolate attributes.
	shade = interpolate_rgba(span_setup.rgba, attr.drgba_dx, attr.drgba_dy,
	                         dx, coverage);

	int tex_interpolation_direction = interpolation_direction;
	if (SCALE_ABOVE_1 && uses_lod)
		if ((setup_flags & TRIANGLE_SETUP_NATIVE_LOD_BIT) != 0)
			tex_interpolation_direction *= SCALE_LOD_NATIVE;

	interpolate_stz(span_setup.stzw, attr.dstzw_dx, attr.dstzw_dy, dx, coverage, perspective, uses_lod,
	                tex_interpolation_direction, st, st_dx, st_dy, z, perspective_overflow);

	// Sample textures.
	uint tile0 = uint(setup_tile) & 7u;
	uint tile1 = (tile0 + 1) & 7u;
	uint max_level = uint(setup_tile) >> 3u;
	int min_lod = derived.min_lod;

	if (uses_lod)
	{
		compute_lod_2cycle(tile0, tile1, lod_frac, max_level, min_lod, st, st_dx, st_dy, perspective_overflow,
		                   tex_lod_en, sharpen_lod_en, detail_lod_en);
	}

	if (uses_texel0)
	{
		uint tile_info_index0 = uint(instance_tile_info(primitive_index, tile0));
		TileInfo tile_info0 = load_tile_info(tile_info_index0);
#ifdef RASTERIZER_SPEC_CONSTANT
		if ((STATIC_STATE_FLAGS & RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT) != 0)
		{
			tile_info0.fmt = u8(TEX_FMT);
			tile_info0.size = u8(TEX_SIZE);
		}
#endif
#ifdef TEXPACK
		uvec4 rep0 = load_tile_replace(tile_info_index0);
		// Filtered only when the game filters (code review 2026-12-08). A point-sampled palette texture also takes the
		// 2 x 2 path in sample_texture, but reads one texel through the four TLUT banks, so it stays a point read; the
		// replacement was filtered there (GLideN64 follows the filter mode alone).
		if (fixed_replacement(0) || (rep0.w != 0u && int(tile_info0.fmt) != TEXTURE_FORMAT_YUV))
			texel0 = sample_replacement(tile_info0, rep0, st, bilerp0 && sample_quad, !bilerp0, derived.factors,
			                            (rep0.w & 2u) != 0u ? texpack_st_derivs(span_setup.stzw, attr.dstzw_dx, attr.dstzw_dy, dx, perspective) : vec4(0.0));
		else
#endif
		texel0 = sample_texture(tile_info0, tmem_instance_index, st, tlut, tlut_type,
		                        sample_quad, mid_texel, false, bilerp0, derived.factors, i16x4(0));
	}

	// A very awkward mechanism where we peek into the next pixel, or in some cases, the next scanline's first pixel.
	if (uses_pipelined_texel1)
	{
		bool valid_line = JOEY_NEXT_VALID;
		bool long_span = span_setup.lodlength >= 8;
		bool end_span = x == (flip ? span_setup.end_x : span_setup.start_x);

		if (end_span && long_span && valid_line)
		{
			ivec3 stw = JOEY_NEXT_STW;
			if (perspective)
			{
				bool st_overflow;
				st = perspective_divide(stw, st_overflow);
			}
			else
				st = no_perspective_divide(stw);
		}
		else
			st = interpolate_st_single(span_setup.stzw, attr.dstzw_dx, dx + interpolation_direction * SCALE_X, perspective);

		tile1 = tile0;
		uses_texel1 = true;
	}

	if (uses_texel1)
	{
		if (convert_one && !bilerp1)
		{
			texel1 = texture_convert_factors(texel0, derived.factors);
		}
		else
		{
			uint tile_info_index1 = uint(instance_tile_info(primitive_index, tile1));
			TileInfo tile_info1 = load_tile_info(tile_info_index1);
#ifdef RASTERIZER_SPEC_CONSTANT
			if ((STATIC_STATE_FLAGS & RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT) != 0)
			{
				tile_info1.fmt = u8(TEX_FMT);
				tile_info1.size = u8(TEX_SIZE);
			}
#endif
#ifdef TEXPACK
			uvec4 rep1 = load_tile_replace(tile_info_index1);
			if (fixed_replacement(1) || (rep1.w != 0u && !convert_one && int(tile_info1.fmt) != TEXTURE_FORMAT_YUV))
				texel1 = sample_replacement(tile_info1, rep1, st, bilerp1 && sample_quad, !bilerp1, derived.factors,
				                            (rep1.w & 2u) != 0u ? texpack_st_derivs(span_setup.stzw, attr.dstzw_dx, attr.dstzw_dy, dx, perspective) : vec4(0.0));
			else
#endif
			texel1 = sample_texture(tile_info1, tmem_instance_index, st, tlut, tlut_type, sample_quad, mid_texel,
			                        convert_one, bilerp1, derived.factors, texel0);
		}
	}
#if QUAD_SHADE
	if (quad_ok)
	{
		qs.valid = true;
		qs.shade = shade;
		qs.texel0 = texel0;
		qs.texel1 = texel1;
		qs.lod_frac = lod_frac;
	}
	}
#endif

	int rgb_dith, alpha_dith;
	dither_coefficients(dither_x, dither_y >> int(interlace_en), (static_state_dither >> 2) & 3, static_state_dither & 3, rgb_dith, alpha_dith);

	// Run combiner.
	u8x4 combined;
	u8 alpha_reference;
	if (multi_cycle)
	{
		CombinerInputs combined_inputs =
				CombinerInputs(derived.constant_muladd0, derived.constant_mulsub0, derived.constant_mul0, derived.constant_add0,
				               shade, u8x4(0), texel0, texel1, lod_frac, noise_get_combiner() SIGN_CONVERTED);

		combined_inputs.combined = combiner_cycle0(combined_inputs,
		                                           combiner_inputs_rgb0,
		                                           combiner_inputs_alpha0,
		                                           alpha_dith, coverage_count, cvg_times_alpha, alpha_cvg_select,
		                                           alpha_test, alpha_reference);

		combined_inputs.constant_muladd = derived.constant_muladd1;
		combined_inputs.constant_mulsub = derived.constant_mulsub1;
		combined_inputs.constant_mul = derived.constant_mul1;
		combined_inputs.constant_add = derived.constant_add1;

		// Pipelining, texel1 is promoted to texel0 in cycle1.
		// I don't think hardware ever intended for you to access texels in second cycle due to this nature.
		i16x4 tmp_texel = combined_inputs.texel0;
		combined_inputs.texel0 = combined_inputs.texel1;
		// Following the pipelining, texel1 should become texel0 of next pixel,
		// but let's not go there ...
		combined_inputs.texel1 = tmp_texel;

		// Resample the noise at some arbitrary other offset.
		// This only matters if both noise combiner inputs take noise (very weird).
		if ((static_state_flags & RASTERIZATION_NEED_NOISE_DUAL_BIT) != 0)
		{
			reseed_noise(x + 1023, y + 7, primitive_index + global_constants.fb_info.base_primitive_index + 11);
			combined_inputs.noise = noise_get_combiner();
		}

		combined = u8x4(combiner_cycle1(combined_inputs,
		                                combiner_inputs_rgb1,
		                                combiner_inputs_alpha1,
		                                alpha_dith, coverage_count, cvg_times_alpha, alpha_cvg_select,
		                                key_en, derived.key_width));
	}
	else
	{
		CombinerInputs combined_inputs =
				CombinerInputs(derived.constant_muladd1, derived.constant_mulsub1, derived.constant_mul1, derived.constant_add1,
				               shade, u8x4(0), texel0, texel1, lod_frac, noise_get_combiner() SIGN_CONVERTED);

		combined = u8x4(combiner_cycle1(combined_inputs,
		                                combiner_inputs_rgb1,
		                                combiner_inputs_alpha1,
		                                alpha_dith, coverage_count, cvg_times_alpha, alpha_cvg_select,
		                                key_en, derived.key_width));

		alpha_reference = combined.a;
	}

	// After combiner, color can be modified to 0 through alpha-to-cvg, so check for potential write_enable here.
	// If we're not using AA, the first coverage bit is used instead, coverage count is ignored.
	if (aa_enable && coverage_count == 0)
		return false;

	if (alpha_test)
	{
		u8 alpha_threshold;
		if (alpha_test_dither)
			alpha_threshold = noise_get_blend_threshold();
		else
			alpha_threshold = derived.blend_color.a;

		if (alpha_reference < alpha_threshold)
			return false;
	}

	shaded.combined = combined;
	// With neither Z compare nor Z update depth_blend never reads z (only the dither bits), so leave it out: in
	// specialised pipelines the interpolation is then dead code and its values are not live across the texel fetches.
	if ((static_state_dither & RASTERIZATION_DITHER_Z_UNUSED_BIT) != 0)
		z = 0;
	else if ((static_state_dither & RASTERIZATION_DITHER_Z_LATE_BIT) != 0)
	{
		// The same interpolation from the same setup words, read again here, so that neither z nor its inputs are live
		// across the texel fetches (Mali register pressure). The early z is then dead code in specialised pipelines.
		uint z_span_index = SCALE_Y * span_offsets.offset + (y - SCALE_Y * span_offsets.ylo);
		z = interpolate_z_only(JOEY_Z_SPAN, JOEY_Z_DX,
		                       JOEY_Z_DY, dx, coverage);
	}
	shaded.z_dith = (z << 9) | rgb_dith;
	shaded.coverage_count = u8(coverage_count);
	// Shade alpha needs to be passed separately since it might affect the blending stage.
	shaded.shade_alpha = u8(min(shade.a + alpha_dith, 0xff));
	return true;
}

#endif
