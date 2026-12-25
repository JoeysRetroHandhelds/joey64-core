#ifndef SCALE_FLOOR_H_
#define SCALE_FLOOR_H_

// Joey64: v / f rounded down, for a constant f from 1 to 9 and any v below 2^31 - 9. A power of two shifts. 3, 5, 6 and 9
// multiply by the reciprocal, v first moved above 0 by a multiple of f: left to the driver, a signed division by 3 made
// 2x3's span setup take four times as long as 3x2's on a Mali-G52. 7 divides.
int scale_log2(int f)
{
	return f == 1 ? 0 : f == 2 ? 1 : f == 4 ? 2 : f == 8 ? 3 : f == 16 ? 4 : f == 32 ? 5 : f == 64 ? 6 : -1;
}
uint scale_reciprocal(int f) { return f == 5 ? 0xcccccccdu : f == 9 ? 0x38e38e39u : 0xaaaaaaabu; }
int scale_reciprocal_shift(int f) { return f == 5 || f == 6 ? 2 : 1; }
uint scale_bias(int f) { return (0x80000000u + uint(f - 1)) / uint(f); }
bool scale_has_reciprocal(int f) { return f == 3 || f == 5 || f == 6 || f == 9; }

int scale_floor(int v, int f)
{
	if (scale_log2(f) >= 0)
		return v >> scale_log2(f);
	if (scale_has_reciprocal(f))
	{
		uint hi, lo;
		umulExtended(uint(v) + scale_bias(f) * uint(f), scale_reciprocal(f), hi, lo);
		return int((hi >> scale_reciprocal_shift(f)) - scale_bias(f));
	}
	return v >= 0 ? v / f : ~(~v / f);
}

#define SCALE_FLOOR(T, U) \
	T scale_floor(T v, int f) \
	{ \
		if (scale_log2(f) >= 0) \
			return v >> scale_log2(f); \
		if (scale_has_reciprocal(f)) \
		{ \
			U hi, lo; \
			umulExtended(U(v) + scale_bias(f) * uint(f), U(scale_reciprocal(f)), hi, lo); \
			return T((hi >> scale_reciprocal_shift(f)) - scale_bias(f)); \
		} \
		return mix(v / f, ~(~v / f), lessThan(v, T(0))); \
	}
SCALE_FLOOR(ivec2, uvec2)
SCALE_FLOOR(ivec3, uvec3)
SCALE_FLOOR(ivec4, uvec4)

#endif
