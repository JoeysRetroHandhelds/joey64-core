// seen_shaders_test.cpp: seen_shaders.h. Run by seen_shaders_test.sh.
#include "../seen_shaders.h"
#include <stdio.h>

static int bad = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { bad++; printf("line %d: %s\n", __LINE__, #c); } } while (0)

int main()
{
	RDP::SeenShaders seen;
	RDP::SeenRaster a = { 1, { 2, 3, 4, 5 }, 6, false, false }, b = a, c = a;
	b.grouped = true;
	c.combiner[3] = 9;
	RDP::SeenBlend x = { 2, 0, false, false, false }, y = { 2, 1u << 24, false, true, true };
	std::vector<RDP::SeenRaster> r;
	std::vector<RDP::SeenBlend> d;
	CHECK(seen.rasters(r, 0, 10000) == 0 && r.empty());

	RDP::SeenRaster one[] = { a, c }, two[] = { b, b, a };
	RDP::SeenBlend both[] = { x, y };
	seen.pass(one, 2, both, 2, 1000);
	seen.pass(two, 3, both + 1, 1, 15000);
	// a 2 times, b 2 times, both recent; c once, long ago
	CHECK(seen.rasters(r, 16000, 10000) == 2 && r.size() == 3);
	CHECK(r[2].combiner[3] == 9 && r[0].combiner[3] == 5 && r[0].grouped != r[1].grouped);
	CHECK(seen.blends(d, 16000, 10000) == 1 && d.size() == 2 && d[0].no_depth && !d[1].no_depth);
	CHECK(seen.rasters(r, 16000, 20000) == 3);
	// the clock goes past 32 bits
	seen.pass(one, 2, both, 0, 0xffffff00u);
	CHECK(seen.rasters(r, 100, 10000) == 2);
	// no more than Most
	for (uint32_t i = 0; i < 2000; i++)
	{
		RDP::SeenRaster n = a;
		n.flags = 100 + i;
		seen.pass(&n, 1, both, 0, 200);
	}
	seen.rasters(r, 200, 0);
	CHECK(r.size() == RDP::SeenShaders::Most);
	seen.clear();
	CHECK(seen.rasters(r, 200, 10000) == 0 && r.empty() && seen.blends(d, 200, 10000) == 0);

	bool no, yes;
	RDP::seen_grouping(0, 0, 1, no, yes); // nothing native
	CHECK(no && !yes);
	RDP::seen_grouping(300, 300, 1, no, yes); // a whole picture at 1x
	CHECK(!no && yes);
	RDP::seen_grouping(20, 100, 1, no, yes); // 80 tiles at 2x, 1280 at 8x
	CHECK(no && yes);
	RDP::seen_grouping(80, 100, 4, no, yes); // the same from 2x
	CHECK(no && yes);
	RDP::seen_grouping(300, 3000, 1, no, yes); // under an eighth of the pass
	CHECK(no && !yes);
	RDP::seen_grouping(2, 2, 1, no, yes); // too few at any scale
	CHECK(no && !yes);

	printf("%d checks, %d failed\n", checks, bad);
	return bad != 0;
}
