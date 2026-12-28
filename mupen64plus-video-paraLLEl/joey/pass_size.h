// pass_size.h: how many primitives a render pass takes before a forced flush, and whether its binning is the lean one, for
// the scale a renderer draws at. Decided when the renderer is made, so a resolution changed while running (which makes a new
// one), a cap or a step down out of memory all get their own. Checked by tests/pass_size_test.sh.
#ifndef JOEY_PASS_SIZE_H
#define JOEY_PASS_SIZE_H

#include <stdlib.h>
#include <string.h>

namespace RDP
{
struct PassSize
{
	unsigned prims = 256; // a pass ends at this many
	unsigned idle = 0;    // and at this many while the GPU has nothing submitted (0: off)
	bool lean = false;    // the coarse masks are cleared first and the binning leaves early (tile_hide.inc's lean programs)
	bool tight = false;   // the tiles' words are spaced for the triangles a pass has, not for the most it may have
};

// Is [x]x[y] in [list]: "all" is every scale, half steps too (1.5x is 1x2, 2.5x 2x3, 3.5x 3x4). Else factors of one or
// two digits by "_", "2_4" for 2x and 4x, a step with different factors across and down by both of them, "1x2_2". A list with
// anything else in it ("4x", "2_", " 4", "2,4", "1x2x3") holds no scale at all.
static inline bool joey_scale_listed(const char *list, unsigned x, unsigned y)
{
	if (!list || x == 0 || y == 0)
		return false;
	if (!strcmp(list, "all"))
		return true;
	bool found = false;
	for (;;)
	{
		unsigned v[2] = {}, n = 0;
		for (;;)
		{
			unsigned digits = 0;
			for (; *list >= '0' && *list <= '9'; list++, digits++)
			{
				if (digits == 2)
					return false;
				v[n] = v[n] * 10 + unsigned(*list - '0');
			}
			if (!digits)
				return false;
			if (n || *list != 'x')
				break;
			n = 1;
			list++;
		}
		found |= v[0] == x && v[n] == y;
		if (!*list)
			return found;
		if (*list++ != '_')
			return false;
	}
}

// The switches as they are set (null: not set). [most]: the largest pass the build holds. [can_lean]: the lean programs can
// be used at all (tile hiding on, no ubershader).
// N64_RDP_LEAN_AT=<factors>: lean, 992 and 256 while idle at these scales; N64_RDP_MAX_PRIMS and the plain binning at every
// other. "0" is no scale, "all" every one. N64_RDP_IDLE_PRIMS=0 beside the list: lean and 992, but a pass doesn't end early while the GPU is
// idle (each pass more can cost a copy of the picture back to the console's memory). Without a list N64_RDP_LEAN_BIN,
// N64_RDP_MAX_PRIMS and N64_RDP_IDLE_PRIMS each count at every scale.
// N64_RDP_TIGHT_BIN=1: tight, with a list only at its scales too.
static inline PassSize joey_pass_size(const char *lean_at, const char *max_prims, const char *lean_bin, const char *idle_prims,
                                      const char *tight_bin, unsigned x, unsigned y, unsigned most, bool can_lean)
{
	PassSize r;
	const bool tight = tight_bin && *tight_bin == '1';
	const unsigned long n = max_prims && *max_prims ? strtoul(max_prims, nullptr, 0) : 0;
	if (n >= 32 && n <= most && n % 32 == 0)
		r.prims = unsigned(n);
	if (lean_at && *lean_at)
	{
		if (can_lean && most >= 992 && joey_scale_listed(lean_at, x, y))
		{
			r.prims = 992;
			r.idle = idle_prims && idle_prims[0] == '0' && !idle_prims[1] ? 0 : 256;
			r.lean = true;
			r.tight = tight;
		}
		return r;
	}
	r.lean = can_lean && lean_bin && *lean_bin == '2';
	r.tight = tight;
	r.idle = idle_prims && *idle_prims ? unsigned(strtoul(idle_prims, nullptr, 0)) : 0;
	return r;
}
}
#endif
