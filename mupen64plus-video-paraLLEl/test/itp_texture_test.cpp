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

static std::shared_ptr<ItpTexTask> real(ItpTexState &s, const std::vector<Cmd> &list, uint64_t seq, unsigned gen = 1, unsigned pack = 1)
{
	auto t = std::make_shared<ItpTexTask>();
	t->begin(s, 7, pack, gen);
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
		t->add(s.key(c.op, c.w), s.draw(t->start.commands), want);
	}
	t->seq = seq;
	t->end(s);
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

	// the same state twice with other replacements: the texture arrives between the two, or the game writes another one to
	// the same address; also when the draws around it are culled, or the first of the two
	ItpTexState s6;
	const std::vector<Cmd> twice = { timg(0x1000), tile(7, 0), block(7), tile(0, 0), tri(0, 0), tri(0, 0), timg(0x2000), block(7), tri(0, 22), tri(0, 22),
	                                 timg(0x1000), block(7), tri(0, 11), tri(0, 11), timg(0x3000), block(7), tri(0, 33), timg(0x1000), block(7), tri(0, 44) };
	r.own = { real(s6, twice, 6) };
	r.older.clear();
	assert(replay(r, twice) == packs(twice) && !r.moved);
	std::vector<Cmd> cut = twice;
	cut.erase(cut.begin() + 8, cut.begin() + 10);           // nothing of 22 left between them
	assert(replay(r, cut) == packs(cut) && !r.moved);
	cut = twice;
	cut.erase(cut.begin() + 4, cut.begin() + 6);
	assert(replay(r, cut) == packs(cut) && !r.moved);
	cut = twice;
	cut.erase(cut.begin() + 12, cut.begin() + 14);          // the real picture had none of these: the nearest
	ItpTexState s7;
	r.own = { real(s7, cut, 6) };
	want = packs(twice);
	want[4] = want[5] = 44;
	std::vector<uint32_t> g = replay(r, twice);
	assert(g[4] == g[5] && (g[4] == 0 || g[4] == 44) && r.moved == 1);
	g[4] = g[5] = 44;
	assert(g == want);
	// commands left out in the replay: right again from the second draw on
	r.own = { real(s6 = ItpTexState(), twice, 6) };
	cut = twice;
	cut.erase(cut.begin() + 6, cut.begin() + 10);
	g = replay(r, cut);
	assert(g[0] == 0 && g[1] == 0 && g[4] == 33 && g[5] == 44);
	// between two triangles of one mesh
	const std::vector<Cmd> mid = { timg(0x1000), tile(0, 0), block(0), tri(0, 0), tri(0, 0), tri(0, 11), tri(0, 11), tri(0, 11) };
	ItpTexState s8;
	r.own = { real(s8, mid, 7) };
	assert(replay(r, mid) == packs(mid));
	// across two tasks of one picture
	ItpTexState s9;
	const std::vector<Cmd> one(twice.begin(), twice.begin() + 10), two(twice.begin() + 10, twice.end());
	auto u = real(s9, one, 8), v = real(s9, two, 9);
	r.own = { u, v };
	assert(replay(r, twice) == packs(twice) && !r.moved);
	// what it had last in the pictures before, not what it had first
	r.own = { real(s9, { timg(0x7000), block(7), tri(0, 77) }, 10) };
	r.older = { v, u };
	const std::vector<Cmd> back = { timg(0x1000), block(7), tri(0, 44) };
	assert(replay(r, back)[0] == 44 && r.from_older == 1);
	r.older.clear();
	assert(replay(r, back)[0] == 0 && r.missing == 1);       // never another state's

	// made-up pictures of a few states that come up again and again, each time with any replacement, in one to three tasks:
	// whatever draws a replay leaves out, the others get theirs
	uint32_t seed = 1;
	auto rnd = [&](unsigned n) { seed = seed * 1103515245 + 12345; return (seed >> 16) % n; };
	ItpTexState now;
	for (unsigned round = 0; round < 3000; round++)
	{
		std::vector<Cmd> all, kept;
		r.own.clear();
		r.older.clear();
		for (unsigned t = 0, tasks = 1 + rnd(3); t < tasks; t++)
		{
			std::vector<Cmd> list = { tile(7, 0), tile(0, 0) };
			for (unsigned i = 0, loads = rnd(12); i < loads; i++)
			{
				list.push_back(timg(0x1000 * (1 + rnd(4))));
				list.push_back(block(7));
				for (unsigned k = 0, n = rnd(4), pack = rnd(3); k < n; k++)
					list.push_back(tri(0, pack));
			}
			r.own.push_back(real(now, list, 100 + t));
			all.insert(all.end(), list.begin(), list.end());
		}
		for (auto &c : all)
			if (!itp_textured(c.op) || rnd(3)) kept.push_back(c);
		assert(replay(r, all) == packs(all) && !r.moved && !r.missing);
		assert(replay(r, kept) == packs(kept) && !r.moved && !r.missing);
	}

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

	// which tasks a picture may use: one pack's and one history's. `before` is drawn from a state no later task has.
	{
		std::shared_ptr<ItpTexTask> kept[32];
		ItpTexState s6;
		auto keep = [&](uint64_t seq, const std::vector<Cmd> &l, unsigned gen, unsigned pack = 1) { kept[seq % 32] = real(s6, l, seq, gen, pack); };
		auto drawn = [](uint32_t addr, uint32_t pack) { return std::vector<Cmd>{ timg(addr), tile(7, 0), block(7), tile(0, 0), size(0, 124), tri(0, pack) }; };
		const auto before = drawn(0x8000, 81), after = drawn(0x9000, 91);
		ItpTexReplay g;
		keep(1, before, 0);
		keep(2, after, 0);
		assert(g.gather(kept, 2, 2, 1, 8, 30) && g.older.size() == 1 && g.frame == 7);
		assert(replay(g, before) == packs(before) && g.from_older == 1);        // still in view between the two
		keep(3, after, 1);                                                      // a state load, or a pause
		keep(4, after, 1);
		assert(g.gather(kept, 4, 4, 1, 8, 30) && g.older.size() == 1 && g.older[0]->seq == 3);
		assert(replay(g, before) == std::vector<uint32_t>{ 0 } && g.missing == 1 && !g.from_older);
		assert(replay(g, after) == packs(after));
		keep(5, after, 3);                                                      // two at once: no number in between was used
		assert(g.gather(kept, 5, 5, 1, 8, 30) && g.older.empty());
		assert(!g.gather(kept, 4, 5, 1, 8, 30));                                // no picture is of two histories
		assert(!g.gather(kept, 6, 6, 1, 8, 30) && !g.gather(kept, 5, 4, 1, 8, 30));
		keep(6, after, 3, 2);                                                   // another pack
		assert(!g.gather(kept, 6, 6, 1, 8, 30) && g.gather(kept, 6, 6, 2, 8, 30) && g.older.empty());
		keep(7, after, 3, 2);
		assert(g.gather(kept, 7, 7, 2, 37, 30) && g.older.size() == 1);
		assert(g.gather(kept, 7, 7, 2, 38, 30) && g.older.empty());             // too old
	}

	// the second processor's image: one pack's, each new one once; none of another pack's, nor drawn on once its own ended
	{
		ItpTexShare had;
		bool give;
		assert(had.take(0, 0, give) && !give);
		assert(had.take(1, 1, give) && give);
		assert(had.take(1, 1, give) && !give);
		assert(had.take(1, 2, give) && give);                                   // it grew
		assert(!had.take(0, 2, give) && !give);
		assert(!had.take(2, 3, give) && !give);
		assert(had.pack == 1 && had.serial == 2);
		had = {};                                                               // made new
		assert(had.take(2, 3, give) && give);
	}
	// a palette loaded in parts: the entries a later load leaves alone still count
	{
		const auto pal = [](uint32_t from, uint32_t upper) {
			return std::vector<Cmd>{ timg(from), tile(7, 256), tlut(7, 16), timg(upper), tile(7, 264), tlut(7, 8), tile(0, 0, 2, 0) };
		};
		const auto with = [](std::vector<Cmd> l, uint32_t pack) { l.push_back(tri(0, pack)); return l; };
		ItpTexState p;
		auto t = real(p, with(pal(0x1000, 0x2000), 11), 1);
		ItpTexReplay q;
		q.own = { real(p, pal(0x3000, 0x2000), 2) };
		q.older = { t };
		assert(replay(q, with(pal(0x3000, 0x2000), 0))[0] == 0 && q.missing == 1 && !q.from_older); // the lower half is another
		q.own = { real(p, pal(0x1000, 0x2000), 3) };
		assert(replay(q, with(pal(0x1000, 0x2000), 0))[0] == 11 && q.from_older == 1);              // as before again, whatever came between
	}
	// Rice Video's keys: a 4-bit texture's palette 1 is also entries 32 to 47
	for (bool rice : { false, true })
	{
		const auto pal = [](uint32_t second) {
			return std::vector<Cmd>{ timg(0x1000), tile(7, 272), tlut(7, 16), timg(second), tile(7, 288), tlut(7, 16), tile(0, 0, 2, 0, 1) };
		};
		const auto with = [](std::vector<Cmd> l, uint32_t pack) { l.push_back(tri(0, pack)); return l; };
		ItpTexState p;
		p.rice = rice;
		auto t = real(p, with(pal(0x2000), 11), 1);
		ItpTexReplay q;
		q.own = { real(p, pal(0x3000), 2) };
		q.older = { t };
		assert(replay(q, with(pal(0x3000), 0))[0] == (rice ? 0u : 11u) && q.from_older == !rice);
		assert(replay(q, with(pal(0x2000), 0))[0] == 11 && q.from_older == 1);
	}
	puts("itp_texture_test: ok");
}
