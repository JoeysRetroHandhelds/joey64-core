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

#ifndef BLENDER_H_
#define BLENDER_H_

struct BlendInputs
{
	u8x4 pixel_color;
	u8x4 memory_color;
	u8x4 fog_color;
	u8x4 blend_color;
	u8 shade_alpha;
};

const int BLEND_MODE_1A_PIXEL_COLOR = 0;
const int BLEND_MODE_1A_MEMORY_COLOR = 1;
const int BLEND_MODE_1A_BLEND_COLOR = 2;
const int BLEND_MODE_1A_FOG_COLOR = 3;

const int BLEND_MODE_1B_PIXEL_ALPHA = 0;
const int BLEND_MODE_1B_FOG_ALPHA = 1;
const int BLEND_MODE_1B_SHADE_ALPHA = 2;
const int BLEND_MODE_1B_ZERO = 3;

const int BLEND_MODE_2A_PIXEL_COLOR = 0;
const int BLEND_MODE_2A_MEMORY_COLOR = 1;
const int BLEND_MODE_2A_BLEND_COLOR = 2;
const int BLEND_MODE_2A_FOG_COLOR = 3;

const int BLEND_MODE_2B_INV_PIXEL_ALPHA = 0;
const int BLEND_MODE_2B_MEMORY_ALPHA = 1;
const int BLEND_MODE_2B_ONE = 2;
const int BLEND_MODE_2B_ZERO = 3;

u8x3 blender(BlendInputs inputs, u8x4 blend_modes,
             bool force_blend, bool blend_en, bool color_on_coverage, bool coverage_wrap, u8x2 blend_shift,
             bool final_cycle FINE_BLEND_ARGS)
{
	u8x3 rgb1;
	switch (int(blend_modes.z))
	{
	case BLEND_MODE_2A_PIXEL_COLOR: rgb1 = inputs.pixel_color.rgb; break;
	case BLEND_MODE_2A_MEMORY_COLOR: rgb1 = inputs.memory_color.rgb; break;
	case BLEND_MODE_2A_BLEND_COLOR: rgb1 = inputs.blend_color.rgb; break;
	case BLEND_MODE_2A_FOG_COLOR: rgb1 = inputs.fog_color.rgb; break;
	}

	if (final_cycle)
	{
		if (color_on_coverage && !coverage_wrap)
			return rgb1;
	}

	u8x3 rgb0;
	switch (int(blend_modes.x))
	{
	case BLEND_MODE_1A_PIXEL_COLOR: rgb0 = inputs.pixel_color.rgb; break;
	case BLEND_MODE_1A_MEMORY_COLOR: rgb0 = inputs.memory_color.rgb; break;
	case BLEND_MODE_1A_BLEND_COLOR: rgb0 = inputs.blend_color.rgb; break;
	case BLEND_MODE_1A_FOG_COLOR: rgb0 = inputs.fog_color.rgb; break;
	}

	if (final_cycle)
	{
		if (!blend_en || (blend_modes.y == BLEND_MODE_1B_PIXEL_ALPHA &&
						  blend_modes.w == BLEND_MODE_2B_INV_PIXEL_ALPHA &&
						  inputs.pixel_color.a == U8_C(0xff)))
		{
			return rgb0;
		}
	}

	u8 a0;
	u8 a1;

	switch (int(blend_modes.y))
	{
	case BLEND_MODE_1B_PIXEL_ALPHA: a0 = inputs.pixel_color.a; break;
	case BLEND_MODE_1B_FOG_ALPHA: a0 = inputs.fog_color.a; break;
	case BLEND_MODE_1B_SHADE_ALPHA: a0 = inputs.shade_alpha; break;
	case BLEND_MODE_1B_ZERO: a0 = U8_C(0); break;
	}

#if FINE_DITHER || SCALE_ANY
	if (final_cycle ? fine_any(fine, DEPTH_BLEND_FINE_ALPHA_LAST) : fine_any(fine, DEPTH_BLEND_FINE_ALPHA_FIRST))
	{
		a0 = a0 == U8_C(0xff) ? a0 : u8(min(int(a0) + fine_change(fine, fine_x, fine_y), 0xff));
		// Full by its own dither: opaque, as above.
		if (final_cycle && a0 == U8_C(0xff) && blend_modes.y == BLEND_MODE_1B_PIXEL_ALPHA &&
		    blend_modes.w == BLEND_MODE_2B_INV_PIXEL_ALPHA)
			return rgb0;
	}
#endif

	switch (int(blend_modes.w))
	{
	case BLEND_MODE_2B_INV_PIXEL_ALPHA: a1 = ~a0 & U8_C(0xff); break;
	case BLEND_MODE_2B_MEMORY_ALPHA: a1 = inputs.memory_color.a; break;
	case BLEND_MODE_2B_ONE: a1 = U8_C(0xff); break;
	case BLEND_MODE_2B_ZERO: a1 = U8_C(0); break;
	}

	a0 >>= U8_C(3);
	a1 >>= U8_C(3);

	if (blend_modes.w == BLEND_MODE_2B_MEMORY_ALPHA)
	{
		a0 = (a0 >> blend_shift.x) & U8_C(0x3c);
		a1 = (a1 >> blend_shift.y) | U8_C(3);
	}

	i16x3 blended = i16x3(rgb0) * i16(a0) + i16x3(rgb1) * (i16(a1) + I16_C(1));

	if (!final_cycle || force_blend)
	{
		rgb0 = u8x3(blended >> I16_C(5));
	}
	else
	{
		// Serious funk here. Somehow the RDP implemented a divider to deal with weighted average.
		// Typically relevant when using blender shifters from interpenetrating Z mode.
		// Under normal condition, this is implemented as a straight integer divider, but
		// for edge cases, we need a look-up table. The results make no sense.
		int blend_sum = (int(a0) >> 2) + (int(a1) >> 2) + 1;
		blended >>= I16_C(2);
		blended &= I16_C(0x7ff);

		rgb0.r = u8(texelFetch(uBlenderDividerLUT, (blend_sum << 11) | blended.x).x);
		rgb0.g = u8(texelFetch(uBlenderDividerLUT, (blend_sum << 11) | blended.y).x);
		rgb0.b = u8(texelFetch(uBlenderDividerLUT, (blend_sum << 11) | blended.z).x);
	}

	return rgb0 & U8_C(0xff);
}

#ifdef JOEY_DB_STRIP_ON
// Joey64 DEV N64_DB_STRIP 8-11 (depth_blend register cut, 2026-12-12): blender() on packed colours, one uint each
// (bytes r, g, b, a from the low end) and plain ints, so the four inputs hold 4 registers rather than 17, and the
// result comes back packed (rgb, alpha 0). The same arithmetic as blender(): every product fits 16 bits, so i16 and
// int give the same bits.
uint joey_pack(ivec4 c)
{
	c &= 0xff;
	return uint(c.x) | (uint(c.y) << 8u) | (uint(c.z) << 16u) | (uint(c.w) << 24u);
}

ivec3 joey_rgb(uint w)
{
	return ivec3((uvec3(w) >> uvec3(0u, 8u, 16u)) & 0xffu);
}

uint joey_pick(int mode, uint pixel, uint memory, uint blend, uint fog)
{
	return mode == 0 ? pixel : (mode == 1 ? memory : (mode == 2 ? blend : fog));
}

uint joey_blender(uint pixel, uint memory, uint blend, uint fog, int shade_alpha, uint modes,
                  bool force_blend, bool blend_en, bool color_on_coverage, bool coverage_wrap, ivec2 blend_shift,
                  bool final_cycle FINE_BLEND_ARGS)
{
	int m1a = int(modes & 0xffu);
	int m1b = int((modes >> 8u) & 0xffu);
	int m2a = int((modes >> 16u) & 0xffu);
	int m2b = int(modes >> 24u);

	uint c1 = joey_pick(m2a, pixel, memory, blend, fog);
	if (final_cycle && color_on_coverage && !coverage_wrap)
		return c1 & 0xffffffu;

	uint c0 = joey_pick(m1a, pixel, memory, blend, fog);
	int pixel_alpha = int(pixel >> 24u);
	if (final_cycle && (!blend_en || (m1b == BLEND_MODE_1B_PIXEL_ALPHA && m2b == BLEND_MODE_2B_INV_PIXEL_ALPHA &&
	                                  pixel_alpha == 0xff)))
		return c0 & 0xffffffu;

	int a0 = m1b == BLEND_MODE_1B_PIXEL_ALPHA ? pixel_alpha :
	         (m1b == BLEND_MODE_1B_FOG_ALPHA ? int(fog >> 24u) :
	          (m1b == BLEND_MODE_1B_SHADE_ALPHA ? shade_alpha : 0));
#if FINE_DITHER || SCALE_ANY
	if (final_cycle ? fine_any(fine, DEPTH_BLEND_FINE_ALPHA_LAST) : fine_any(fine, DEPTH_BLEND_FINE_ALPHA_FIRST))
	{
		a0 = a0 == 0xff ? a0 : min(a0 + fine_change(fine, fine_x, fine_y), 0xff);
		// Full by its own dither: opaque, as above.
		if (final_cycle && a0 == 0xff && m1b == BLEND_MODE_1B_PIXEL_ALPHA && m2b == BLEND_MODE_2B_INV_PIXEL_ALPHA)
			return c0 & 0xffffffu;
	}
#endif
	int a1 = m2b == BLEND_MODE_2B_INV_PIXEL_ALPHA ? (~a0 & 0xff) :
	         (m2b == BLEND_MODE_2B_MEMORY_ALPHA ? int(memory >> 24u) :
	          (m2b == BLEND_MODE_2B_ONE ? 0xff : 0));
	a0 >>= 3;
	a1 >>= 3;
	if (m2b == BLEND_MODE_2B_MEMORY_ALPHA)
	{
		a0 = (a0 >> blend_shift.x) & 0x3c;
		a1 = (a1 >> blend_shift.y) | 3;
	}

	ivec3 blended = joey_rgb(c0) * a0 + joey_rgb(c1) * (a1 + 1);
	ivec3 rgb;
	if (!final_cycle || force_blend)
		rgb = blended >> 5;
	else
	{
		int blend_sum = (a0 >> 2) + (a1 >> 2) + 1;
		blended = (blended >> 2) & 0x7ff;
		rgb.r = int(texelFetch(uBlenderDividerLUT, (blend_sum << 11) | blended.x).x);
		rgb.g = int(texelFetch(uBlenderDividerLUT, (blend_sum << 11) | blended.y).x);
		rgb.b = int(texelFetch(uBlenderDividerLUT, (blend_sum << 11) | blended.z).x);
	}
	rgb &= 0xff;
	return uint(rgb.r) | (uint(rgb.g) << 8u) | (uint(rgb.b) << 16u);
}
#endif

#endif