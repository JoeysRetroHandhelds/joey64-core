#ifndef SCALE_FLOOR_H_
#define SCALE_FLOOR_H_

// Joey64: v / f rounded down, for a constant f above 0. A power of two shifts, the rest divide: a reciprocal through
// umulExtended lost the device on a Mali-G57 in 2x3's tile binning.
int scale_log2(int f)
{
	return f == 1 ? 0 : f == 2 ? 1 : f == 4 ? 2 : f == 8 ? 3 : f == 16 ? 4 : f == 32 ? 5 : f == 64 ? 6 : -1;
}

int scale_floor(int v, int f)
{
	if (scale_log2(f) >= 0)
		return v >> scale_log2(f);
	return v >= 0 ? v / f : ~(~v / f);
}

#define SCALE_FLOOR(T) \
	T scale_floor(T v, int f) \
	{ \
		if (scale_log2(f) >= 0) \
			return v >> scale_log2(f); \
		return mix(v / f, ~(~v / f), lessThan(v, T(0))); \
	}
SCALE_FLOOR(ivec2)
SCALE_FLOOR(ivec3)
SCALE_FLOOR(ivec4)

#endif
