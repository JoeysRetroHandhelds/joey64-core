#ifndef FINE_DITHER_H_
#define FINE_DITHER_H_

#if FINE_DITHER || SCALE_ANY
// Joey64: a native-resolution primitive is shaded once an N64 pixel, so all of a pixel's samples come with one dither
// value. By sample the pattern is as fine as the picture. The alpha's is already added, so it changes by the difference;
// the alpha test before the blend stays by N64 pixel.

// The depth blend state's flags for it (rdp_data_structures.hpp).
const uint DEPTH_BLEND_FINE_COLOR = 1u << 9u;          // the colour's
const uint DEPTH_BLEND_FINE_MATRIX = 1u << 10u;        // the second matrix
const uint DEPTH_BLEND_FINE_INTERLACE = 1u << 11u;     // lines halved
const uint DEPTH_BLEND_FINE_ALPHA_FIRST = 1u << 12u;   // the alpha's the first of two blender cycles multiplies by
const uint DEPTH_BLEND_FINE_ALPHA_LAST = 1u << 13u;    // the last (or only) cycle's
const uint DEPTH_BLEND_FINE_INVERT_ALPHA = 1u << 14u;  // the alpha's turned round

// Every operation here counts, so constant 7's bits 17-22 say which of these flags the pass's primitives have at all, and
// bit 23 that those with any share one pattern, which is then a constant (Renderer::pass_fine_bits).
const uint FINE_PASS = ((uint(RDRAM_INCOHERENT_SCALING) >> 17u) & 63u) << 9u;
const bool FINE_SHARED = (RDRAM_INCOHERENT_SCALING & (1 << 23)) != 0;

bool fine_any(uint flags, uint bit)
{
	return SCALE_ABOVE_1 && (FINE_PASS & bit) != 0u && (flags & bit) != 0u;
}

// dither.h's matrices as a formula (they differ in the second bit only).
int fine_dither(uint flags, int x, int y)
{
	uint pattern = FINE_SHARED ? FINE_PASS : flags;
	if ((pattern & DEPTH_BLEND_FINE_INTERLACE) != 0u)
		y >>= 1;
	int d = x ^ y;
	int e = (pattern & DEPTH_BLEND_FINE_MATRIX) != 0u ? y : y ^ (x << 1);
	return ((d & 1) << 2) | (e & 2) | ((d >> 1) & 1);
}

// What the alpha, dithered where shade_pixel read it, changes by here.
int fine_change(uint flags, int x, int y)
{
#if SCALE_ANY && !SCALE_EXACT
	int change = fine_dither(flags, x, y) - fine_dither(flags, SDX(x), SDY(y));
#elif SCALE_ANY
	int change = fine_dither(flags, x, y) - fine_dither(flags, x - SMX(x), y - SMY(y));
#else
	int change = fine_dither(flags, x, y) - fine_dither(flags, x & ~(SCALING_FACTOR - 1), y & ~(SCALING_FACTOR - 1));
#endif
	return ((FINE_SHARED ? FINE_PASS : flags) & DEPTH_BLEND_FINE_INVERT_ALPHA) != 0u ? -change : change;
}

#define FINE_BLEND_ARGS , uint fine, int fine_x, int fine_y
#define FINE_BLEND , depth_blend.flags, x, y
#else
#define FINE_BLEND_ARGS
#define FINE_BLEND
#endif

#endif
