// g++ -std=c++17 -Wall -o itp_texture_test mupen64plus-video-paraLLEl/test/itp_texture_test.cpp && ./itp_texture_test
// A replayed draw gets the replacement the real draw from the same texture state had, whatever triangles came or went.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include "../itp_texture.h"

struct Cmd { unsigned op; uint32_t w[2]; uint32_t pack; }; // pack: the real draw's replacement (0: none)
static Cmd timg(uint32_t a) { return { 0x3d, { 0x3d100000, a }, 0 }; }
static Cmd tile(unsigned t, unsigned tmem, unsigned fmt = 0, unsigned siz = 2, unsigned pal = 0) { return { 0x35, { 0x35000000u | fmt << 21 | siz << 19 | 8 << 9 | tmem, t << 24 | pal << 20 }, 0 }; }
static Cmd block(unsigned t) { return { 0x33, { 0x33000000, t << 24 | 0x7ff000 }, 0 }; }
static Cmd tlut(unsigned t, unsigned n) { return { 0x30, { 0x30000000, t << 24 | (n - 1) << 14 }, 0 }; }
static Cmd size(unsigned t, unsigned w) { return { 0x32, { 0x32000000, t << 24 | w << 14 }, 0 }; }
static Cmd tri(unsigned t, uint32_t pack) { return { 0x0e, { 0x0e000000u | t << 16, 0 }, pack }; }
static Cmd rect(unsigned t, uint32_t pack) { return { 0x24, { 0x24100100, t << 24 }, pack }; }

static std::shared_ptr<ItpTexTask> real(ItpTexState &s, const std::vector<Cmd> &list, uint64_t seq)
{
	auto t = std::make_shared<ItpTexTask>();
	t->begin(s, 7, 1);
	for (auto &c : list)
	{
		s.command(c.op, c.w);
		if (!itp_textured(c.op)) continue;
		ItpWant want = {};
		if (c.pack)
		{
			const uint32_t v[4] = { 1, c.pack, 0x400040, 0x200020 };
			memcpy(want[c.w[c.op == 0x24] >> (c.op == 0x24 ? 24 : 16) & 7], v, sizeof(v));
		}
		t->add(s.key(c.op, c.w), want);
	}
	t->seq = seq;
	return t;
}
// every textured draw's replacement, as the second processor holds it then
static std::vector<uint32_t> replay(ItpTexReplay &r, const std::vector<Cmd> &list)
{
	std::vector<uint32_t> got;
	ItpWant want = {};
	r.begin();
	for (auto &c : list)
	{
		r.command(c.op, c.w, want);
		if (itp_textured(c.op)) got.push_back(want[c.w[c.op == 0x24] >> (c.op == 0x24 ? 24 : 16) & 7][1]);
	}
	return got;
}
static std::vector<uint32_t> packs(const std::vector<Cmd> &list)
{
	std::vector<uint32_t> p;
	for (auto &c : list) if (itp_textured(c.op)) p.push_back(c.pack);
	return p;
}

int main()
{
	ItpTexState s;
	const std::vector<Cmd> a = { timg(0x1000), tile(7, 0), block(7), tile(0, 0), size(0, 124), tri(0, 11), tri(0, 11),
	                             timg(0x2000), block(7), tri(0, 22), size(0, 60), tri(0, 23), rect(0, 23),
	                             timg(0x3000), block(7), tri(0, 0),
	                             timg(0x1000), block(7), size(0, 124), tri(0, 11) };
	auto t1 = real(s, a, 1);
	ItpTexReplay r;
	r.own = { t1 };
	assert(replay(r, a) == packs(a) && !r.missing && !r.from_older);

	// triangles culled in one and not in the other: each texture keeps its own
	std::vector<Cmd> fewer = a;
	fewer.erase(fewer.begin() + 9);
	fewer.erase(fewer.begin() + 5, fewer.begin() + 7);
	assert(replay(r, fewer) == packs(fewer) && !r.missing);

	// a texture still loading at its first draw and there at a later one: as the real picture had them
	std::vector<Cmd> loading = a;
	loading[5].pack = loading[6].pack = 0;
	ItpTexState s2;
	r.own = { real(s2, loading, 1) };
	assert(replay(r, loading) == packs(loading));

	// in the replay only: from the picture before, else the game's own texture
	std::vector<Cmd> gone = a;
	gone.erase(gone.begin() + 9);                       // the real picture has no 22 any more
	ItpTexState s3 = t1->start;
	r.own = { real(s3, gone, 2) };
	r.older = { t1 };
	assert(replay(r, a) == packs(a) && r.from_older == 1 && !r.missing);
	r.older.clear();
	std::vector<uint32_t> want = packs(a);
	want[2] = 0;
	assert(replay(r, a) == want && r.missing == 1);

	// palettes: the same texels through another palette are another texture; a palette of another bank changes nothing
	ItpTexState s4;
	const std::vector<Cmd> ci = { timg(0x5000), tile(6, 256), tlut(6, 16), timg(0x6000), tile(7, 0), block(7), tile(0, 0, 2, 0, 0), tri(0, 31),
	                              timg(0x5100), tlut(6, 16), tri(0, 32), tile(6, 272), tlut(6, 16), tri(0, 32),
	                              timg(0x5000), tile(6, 256), tlut(6, 16), tri(0, 31) };
	r.own = { real(s4, ci, 3) };
	assert(replay(r, ci) == packs(ci) && !r.missing);
	assert(r.own[0]->keys[1] != r.own[0]->keys[0]);

	// a picture of two tasks; the second draws from what the first one loaded
	ItpTexState s5;
	const std::vector<Cmd> first(a.begin(), a.begin() + 10), second(a.begin() + 10, a.end());
	auto p = real(s5, first, 4), q = real(s5, second, 5);
	r.own = { p, q };
	assert(replay(r, a) == packs(a) && !r.missing);

	// holds: the oldest one counts, across the counter's wrap, and only until the GPU is through
	ItpTexHolds h;
	assert(!h.oldest());
	h.list = { { 0xfffffffe, 5 }, { 3, 9 }, { 2, UINT64_MAX } };
	assert(h.oldest() == 0xfffffffe);
	h.release([](uint64_t v) { return v <= 5; });
	assert(h.list.size() == 2 && h.oldest() == 2);
	h.release([](uint64_t) { return true; });
	assert(h.list.size() == 1 && h.oldest() == 2);      // still being recorded
	puts("itp_texture_test: ok");
}
