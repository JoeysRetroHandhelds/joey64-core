#pragma once

#include "joey_adreno.hpp"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace RDP
{
namespace ExactDepth
{
enum Variant { Disabled = -1, Narrow, Wide, Coherent, Half, ScaledNarrow, ScaledWide, ScaledHalf };

inline Variant scaled(Variant v)
{
	switch (v)
	{
	case Narrow: return ScaledNarrow;
	case Wide:
	case Coherent: return ScaledWide;
	case Half: return ScaledHalf;
	default: return Disabled;
	}
}
constexpr unsigned Count = 80;
constexpr unsigned Words = (Count + 31) / 32;

inline Variant select(unsigned vendor, const char *name, bool wide, bool coherent)
{
	if (!name)
		return Disabled;
	if (vendor == 0x13b5 && !strncmp(name, "Mali-G52", 8) && (!name[8] || name[8] == ' ') &&
	    !wide && !coherent)
		return Narrow;
	if (vendor == 0x13b5 && !strncmp(name, "Mali-G615", 9) && (!name[9] || name[9] == ' ') && !wide)
		return Narrow;
	if (vendor == 0x5143 && !wide && joey_adreno_model(name) == 735)
		return Half;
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

inline bool allowed(Variant variant, unsigned i)
{
	// Zero-based indices. These five programs consistently cost more on the 613.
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
	static constexpr uint32_t Version = 3;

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
