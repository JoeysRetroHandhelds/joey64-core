#ifndef SCALE_FLOOR_H_
#define SCALE_FLOOR_H_

// Joey64: v / f rounded down, for a constant f above 0. A power of two shifts, the rest divide: a reciprocal through
// umulExtended lost the device on a Mali-G57 in 2x3's tile binning.
int scale_log2(int f)
{
	return f == 1 ? 0 : f == 2 ? 1 : f == 4 ? 2 : f == 8 ? 3 : f == 16 ? 4 : f == 32 ? 5 : f == 64 ? 6 : -1;
}

// s: f's log2, -1 for none. A shader that scales every pixel passes a constant made outside its functions
// (scale_math.h): Qualcomm's driver keeps both ways, and the chain above, when they are worked out inside (Adreno 830,
// 3x: shading took 3.2 ms instead of 1.7).
int scale_floor(int v, int f, int s)
{
	return s >= 0 ? v >> max(s, 0) : v >= 0 ? v / f : ~(~v / f);
}
int scale_floor(int v, int f) { return scale_floor(v, f, scale_log2(f)); }

#define SCALE_FLOOR(T) \
	T scale_floor(T v, int f, int s) \
	{ \
		return s >= 0 ? v >> max(s, 0) : mix(v / f, ~(~v / f), lessThan(v, T(0))); \
	} \
	T scale_floor(T v, int f) { return scale_floor(v, f, scale_log2(f)); }
SCALE_FLOOR(ivec2)
SCALE_FLOOR(ivec3)
SCALE_FLOOR(ivec4)

#endif
