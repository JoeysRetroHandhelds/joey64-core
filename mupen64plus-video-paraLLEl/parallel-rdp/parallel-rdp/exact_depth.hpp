#pragma once

#include "joey_adreno.hpp"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace RDP
{
namespace ExactDepth
{
// The scaled ones are in the order of scaled_depth.py's columns. The tight table has its own column and warmup list.
enum Variant
{
	Disabled = -1, Narrow, Wide, Coherent,
	ScaledNarrow, ScaledWide, ScaledCoherent, ScaledMerged, ScaledNo8, ScaledPlanes, ScaledTight, VariantEnd
};
constexpr unsigned ScaledColumns = ScaledTight - ScaledNarrow, RectangularColumns = ScaledMerged - ScaledNarrow;

inline Variant scaled(Variant v)
{
	switch (v)
	{
	case Narrow: return ScaledNarrow;
	case Wide: return ScaledWide;
	case Coherent: return ScaledCoherent;
	default: return Disabled;
	}
}
constexpr unsigned Count = 80, TightCount = 9;
static_assert(TightCount <= Count, "warmup bit capacity");
constexpr unsigned Words = (Count + 31) / 32;

inline Variant select(unsigned vendor, const char *name, bool wide, bool coherent)
{
	if (!name)
		return Disabled;
	if (vendor == 0x13b5 && !strncmp(name, "Mali-G52", 8) && (!name[8] || name[8] == ' ') &&
	    !wide && !coherent)
		return Narrow;
	if (vendor == 0x5143 && wide)
	{
		const int model = joey_adreno_model(name);
		if (model == 610 && !coherent)
			return Wide;
		if (model == 613 && coherent)
			return Coherent;
	}
	return Disabled;
}

// GPUs that take fixed programs in upscaled passes only. The write marks merged over a subgroup win on each of these.
// The Mali-G615 gains at 4x, but loses at 2x.
inline Variant select_scaled(unsigned vendor, const char *name, unsigned scale)
{
	if (!name || scale < 2)
		return Disabled;
	if (vendor == 0x13b5)
		return scale >= 4 && !strncmp(name, "Mali-G615", 9) && (!name[9] || name[9] == ' ') ? ScaledMerged : Disabled;
	if (vendor != 0x5143)
		return Disabled;
	switch (joey_adreno_model(name))
	{
	case 650: return ScaledPlanes;
	case 722: return scale == 4 ? ScaledTight : Disabled;
	case 740:
	case 830: return ScaledNo8;
	default: return Disabled;
	}
}

inline bool merges(Variant variant)
{
	return variant >= ScaledCoherent;
}

inline bool allowed(Variant variant, unsigned i)
{
	// The native and scaled tables have separate indices. Keep the general blender for
	// the five-state scaled program that costs more on the 613.
	if (variant == ScaledTight)
		return i < TightCount;
	if (variant == ScaledCoherent)
		return i < Count && i != 3;
	return variant != Disabled && i < Count &&
	       (variant != Coherent || (i != 6 && i != 11 && i != 13 && i != 63 && i != 69));
}

struct Key
{
	unsigned count, modes, mask;
	uint32_t words[44];

	void add(unsigned index, unsigned mode, unsigned slot, const void *state)
	{
		if (!index)
			*this = {};
		if (index != count++)
			modes = ~0u;
		modes |= 1u << mode;
		if (mode != 0)
			return;
		if (slot >= 11)
			modes = ~0u;
		else if (!(mask & (1u << slot)))
		{
			mask |= 1u << slot;
			memcpy(words + 4 * slot, state, 16);
		}
	}
};

// Only a hint for the compiler. A cached bit can never select a draw.
struct List
{
	uint32_t version, variant, bits[Words], check[Words];
	static constexpr uint32_t Version = 4;

	void seal(Variant v)
	{
		version = Version;
		variant = unsigned(v);
		for (unsigned i = 0; i < Words; i++)
			check[i] = ~bits[i];
	}

	bool valid(Variant v) const
	{
		if (version != Version || variant != unsigned(v) || (bits[2] >> 16))
			return false;
		for (unsigned i = 0; i < Words; i++)
			if (check[i] != ~bits[i])
				return false;
		for (unsigned i = 0; i < Count; i++)
			if ((bits[i / 32] & (1u << (i % 32))) && !allowed(v, i))
				return false;
		return true;
	}

	bool read(FILE *file, Variant v)
	{
		List tmp = {};
		if (fread(&tmp, sizeof(tmp), 1, file) != 1 || fgetc(file) != EOF || ferror(file) || !tmp.valid(v))
			return false;
		*this = tmp;
		return true;
	}
};
}
}
