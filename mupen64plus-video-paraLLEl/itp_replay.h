// Joey64: one generated picture's RDP stream (big-endian bytes, interp_gen.c) as command words for the second processor.
// The scissor the real task began with goes first: a game may send it once at boot, or a state may carry it, and the
// replayed task then has none of its own. Nothing is kept between pictures. Test: test/itp_replay_test.cpp.
#pragma once
#include <cstddef>
#include <cstdint>
#include "../mupen64plus-rsp-armlet/src/interp_gen.h"

// len: a command's length in 64-bit words, by its 6-bit code. send(count of 32-bit words, words). False: cut short or unknown.
template <typename Send>
static bool itp_replay(const itp_stream &point, const unsigned *len, Send &&send)
{
	uint32_t words[44];
	if (point.scissor)
	{
		words[0] = uint32_t(point.scissor >> 32);
		words[1] = uint32_t(point.scissor);
		send(2, words);
	}
	const uint8_t *be = point.data;
	const size_t n = point.size;
	size_t i = 0;
	while (i + 8 <= n)
	{
		const unsigned l = len[be[i] & 63];
		if (!l || l > 22 || i + size_t(l) * 8 > n)
			return false;
		for (unsigned k = 0; k < l * 2; k++)
		{
			const uint8_t *b = be + i + 4 * k;
			words[k] = uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
		}
		send(l * 2, words);
		i += size_t(l) * 8;
	}
	return i == n;
}
