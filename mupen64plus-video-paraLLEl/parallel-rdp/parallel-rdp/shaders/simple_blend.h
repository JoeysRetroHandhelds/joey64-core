#ifndef SIMPLE_BLEND_H_
#define SIMPLE_BLEND_H_

// Joey64: the two blends most 2D and backgrounds are drawn with, without the general path's state loads, depth test and
// blender. The renderer marks such a primitive in the free byte of its instance (Renderer::simple_blend_of): the kind in
// bits 0-1, its fine_dither.h flags (bits 9-14 of the depth blend state) in bits 2-7. RGBA5551 with the depth elsewhere.
// Constant 7's bit 24: the pass has one. Without it this folds away.
const bool SIMPLE_BLEND_PASS = (RDRAM_INCOHERENT_SCALING & (1 << 24)) != 0 && FB_FMT == FB_FMT_RGBA5551 && !FB_COLOR_DEPTH_ALIAS;

bool simple_blend(int x, int y, uint primitive_index, ShadedData shaded)
{
	if (!SIMPLE_BLEND_PASS)
		return false;
	uint mark = uint(instance_static_depth_tmem(primitive_index).w);
	if (mark == 0u)
		return false;

	uint fine = (mark & 0xfcu) << 7u;
	int coverage = int(shaded.coverage_count);
	ivec3 rgb = ivec3(shaded.combined.rgb);
	uint new_coverage = 0xe0u;

	if ((mark & 3u) == 1u)
	{
		// Anti-aliased without a memory read: memory counts as fully covered, so any coverage wraps and nothing is mixed.
		if (coverage == 0)
			return true;
		new_coverage = uint((coverage - 1) & 7) << 5u;
	}
	else
	{
		// The pixel's alpha against memory, forced: a full alpha is opaque, before and after its own dither.
		int alpha = int(shaded.combined.a);
		if (alpha != 0xff && fine_any(fine, DEPTH_BLEND_FINE_ALPHA_LAST))
			alpha = min(alpha + fine_change(fine, x, y), 0xff);
		if (alpha != 0xff)
		{
			int w = alpha >> 3;
			rgb = (rgb * w + (ivec3(current_color.rgb) & 0xf8) * (32 - w)) >> 5;
		}
	}

	int dith = shaded.z_dith & 0x1ff;
	if (fine_any(fine, DEPTH_BLEND_FINE_COLOR))
		dith = fine_dither(fine, x, y) * 0x49;
	write_color(u8x4(rgb_dither(u8x3(rgb), dith), new_coverage));
	return true;
}

#endif
