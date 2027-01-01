// Is this refresh's picture the one on screen already (joey/same_picture.h)? Runs on a PC, from the core's folder:
// g++ -std=c++17 -Wall -o same_picture_test mupen64plus-video-paraLLEl/test/same_picture_test.cpp && ./same_picture_test
#include <cstdio>
#include "../joey/same_picture.h"
using RDP::SamePicture;
static int bad = 0;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++bad; } } while (0)

struct Screen
{
	SamePicture seen;
	SamePicture::Refresh r = {{0x3202, 0x3b5280, 320}, 7, false, false};
	uint64_t timeline = 100, landed = 100;
	bool same(bool drew = false)
	{
		r.drew = drew;
		return seen.same(r, timeline, [this](uint64_t v) { return landed >= v; });
	}
	// [drained]: the shown rows' hash once the old renderer's work is in RDRAM
	void new_renderer(uint64_t drained) { r.hash = drained; timeline = landed = 0; seen.new_renderer(drained); }
	void change_scale() { new_renderer(r.hash); }
};

int main()
{
	{ // a generated picture at a new address, then 1x to 2x: the unchanged refresh keeps it, the game's next one is shown
		Screen s;
		CHECK(!s.same());
		s.change_scale();
		CHECK(s.same());
		CHECK(s.same());
		s.r.vi[1] = 0x3daa80;
		CHECK(!s.same(true));
		CHECK(s.same());
	}
	{ // drawn again at the same address
		Screen s;
		CHECK(!s.same());
		s.change_scale();
		CHECK(s.same());
		CHECK(!s.same(true));
	}
	{ // drawn, or another one shown, on the very first refresh after
		Screen s; CHECK(!s.same()); s.change_scale(); CHECK(!s.same(true));
		Screen t; CHECK(!t.same()); t.change_scale(); t.r.vi[1] = 0x3daa80; CHECK(!t.same());
	}
	{ // drawn by the CPU into the shown rows after the change: seen, though the old renderer's work was not known to have landed
		Screen s;
		s.landed = 0;
		CHECK(!s.same());
		s.change_scale();
		CHECK(s.same());
		s.r.hash = 8;
		CHECK(!s.same());
	}
	{ // the CPU drew before the first refresh after the change
		Screen s;
		s.landed = 0;
		CHECK(!s.same());
		s.change_scale();
		s.r.hash = 8;
		CHECK(!s.same());
		CHECK(s.same());
	}
	{ // the GPU's own late work, in RDRAM only with the drain, is no new picture
		Screen s;
		s.landed = 0;
		CHECK(!s.same(true));
		s.new_renderer(9);
		CHECK(s.same());
		CHECK(s.same());
	}
	{ // multiple changes while a game repeats the picture, then the game draws again
		Screen s;
		CHECK(!s.same());
		for (int i = 0; i < 8; ++i) {
			s.change_scale();
			CHECK(s.same());
		}
		CHECK(!s.same(true));
	}
	{ // never the same: the first refresh, interlaced or no picture, and one asked to be shown whatever it holds
		Screen s; CHECK(!s.same()); s.r.never = true; CHECK(!s.same()); s.r.never = false; CHECK(s.same());
		s.seen.have_last = false; CHECK(!s.same());
	}
	{ // work landing late is not CPU drawing
		Screen s; CHECK(!s.same()); s.timeline = 101; s.r.hash = 9; CHECK(!s.same(true)); s.r.hash = 10; CHECK(s.same());
		s.landed = 101; s.r.hash = 11; CHECK(s.same()); CHECK(s.same()); s.r.hash = 12; CHECK(!s.same());
	}
	{ // only the CPU drew: known on that refresh alone, whatever the resolution did
		Screen s;
		CHECK(!s.same(true)); CHECK(!s.seen.cpu_drew);
		s.change_scale();
		CHECK(s.same()); CHECK(!s.seen.cpu_drew);
		s.r.hash = 8;
		CHECK(!s.same()); CHECK(s.seen.cpu_drew);
		CHECK(s.same()); CHECK(!s.seen.cpu_drew);
	}
	{ // every other reason for a new picture is not the CPU's drawing: the first refresh, a flip, the RDP, its work landing late, interlaced
		Screen s;
		CHECK(!s.same()); CHECK(!s.seen.cpu_drew);
		s.r.vi[1] = 0x3daa80; s.r.hash = 8; CHECK(!s.same()); CHECK(!s.seen.cpu_drew);
		s.timeline = 101; s.r.hash = 9; CHECK(!s.same(true)); CHECK(!s.seen.cpu_drew);
		s.r.hash = 10; CHECK(s.same()); CHECK(!s.seen.cpu_drew);
		s.landed = 101; s.r.hash = 11; CHECK(s.same()); CHECK(!s.seen.cpu_drew);
		s.change_scale(); CHECK(s.same()); CHECK(!s.seen.cpu_drew);
		CHECK(s.same()); s.r.never = true; s.r.hash = 12; CHECK(!s.same()); CHECK(!s.seen.cpu_drew);
	}
	{ // without the hold: shown once, at once when the game's picture is on screen
		RDP::CpuDrawing c;
		CHECK(!c.show(false, false));
		c.drew(); CHECK(c.show(false, false)); c.shown(); CHECK(!c.show(false, false));
		// not while the rows hold a later picture, and not forgotten
		c.drew(); CHECK(!c.show(false, true)); CHECK(c.show(false, false)); c.shown();
		// behind a generated one: only when the next picture doesn't come
		c.drew();
		for (int i = 1; i < RDP::CpuDrawing::Patience; ++i) CHECK(!c.show(true, false));
		CHECK(c.show(true, false)); c.shown();
		c.drew(); CHECK(!c.show(true, false)); c.shown(); // it came
		CHECK(!c.show(true, false)); CHECK(!c.show(false, false));
	}
	printf(bad ? "same_picture: %d failed\n" : "same_picture: ok\n", bad);
	return bad != 0;
}
