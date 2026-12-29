#pragma once
#include <algorithm>
#include <cstddef>

namespace RDP
{
// Default pack shelves are 18, 36, ... 1152 rows including gutters. One
// of each through 1024-pixel textures takes 2286 rows. A wide 128 MiB
// atlas only has 2048, so first use of several sizes can stall the game
// to copy the whole used width even for a handful of textures.
inline unsigned pack_start_rows(unsigned width, unsigned limit, unsigned step,
                                size_t previous_bytes, bool standard)
{
	const unsigned first = standard && width == 16384 && step == 2048 ? std::min(limit, 2304u) : step;
	const size_t row = size_t(width) * 4;
	if (previous_bytes <= row * first)
		return first;
	// A grown image can be 2304 + k * step. Accept the exact previous
	// height too, so opening the pack again never rounds it up each time.
	const size_t rows = (previous_bytes - 1) / row + 1;
	if (rows >= limit)
		return limit;
	if ((rows - first) % step == 0)
		return unsigned(rows);
	return unsigned(std::min<size_t>(limit, (rows + step - 1) / step * step));
}
}
