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
	SamePicture::Refresh r = {{0x3202, 0x3b5280, 320}, 1, 7, false, false};
	uint64_t timeline = 100, landed = 100;
	bool same(bool interpolation, bool drew = false)
	{
		r.drew = drew;
		return seen.same(r, interpolation, timeline, [this](uint64_t v) { return landed >= v; });
	}
	void change_scale(uint32_t to) { r.scale = to; timeline = landed = 0; seen.new_renderer(); }
};

int main()
{
	{ // a generated picture at a new address, then 1x to 2x: the unchanged refresh keeps it, the game's next one is shown
		Screen s;
		CHECK(!s.same(true));
		s.change_scale(2);
		CHECK(s.same(true));
		CHECK(s.same(true));
		s.r.vi[1] = 0x3daa80;
		CHECK(!s.same(true, true));
		CHECK(s.same(true));
	}
	{ // drawn again at the same address
		Screen s;
		CHECK(!s.same(true));
		s.change_scale(2);
		CHECK(s.same(true));
		CHECK(!s.same(true, true));
	}
	{ // drawn, or another one shown, on the very first refresh after
		Screen s; CHECK(!s.same(true)); s.change_scale(2); CHECK(!s.same(true, true));
		Screen t; CHECK(!t.same(true)); t.change_scale(2); t.r.vi[1] = 0x3daa80; CHECK(!t.same(true));
	}
	{ // drawn by the CPU into the shown rows after the change: seen, though the old renderer's work was not known to have landed
		Screen s;
		s.landed = 0;
		CHECK(!s.same(true));
		s.change_scale(2);
		CHECK(s.same(true));
		s.r.hash = 8;
		CHECK(!s.same(true));
	}
	{ // interpolation off: another resolution is scanned out again, once
		Screen s;
		CHECK(!s.same(false));
		CHECK(s.same(false));
		s.change_scale(2);
		CHECK(!s.same(false));
		CHECK(s.same(false));
	}
	{ // turned on after a change that went by with it off, and off after one with it on: no second scan-out of either
		Screen s; CHECK(!s.same(false)); s.change_scale(2); CHECK(!s.same(false)); CHECK(s.same(true));
		Screen t; CHECK(!t.same(true)); t.change_scale(2); CHECK(t.same(true)); CHECK(t.same(false));
	}
	{ // never the same: the first refresh, interlaced or no picture, and one asked to be shown whatever it holds
		Screen s; CHECK(!s.same(true)); s.r.never = true; CHECK(!s.same(true)); s.r.never = false; CHECK(s.same(true));
		s.seen.have_last = false; CHECK(!s.same(true));
	}
	{ // work landing late is not CPU drawing
		Screen s; CHECK(!s.same(true)); s.timeline = 101; s.r.hash = 9; CHECK(!s.same(true, true)); s.r.hash = 10; CHECK(s.same(true));
		s.landed = 101; s.r.hash = 11; CHECK(s.same(true)); CHECK(s.same(true)); s.r.hash = 12; CHECK(!s.same(true));
	}
	printf(bad ? "same_picture: %d failed\n" : "same_picture: ok\n", bad);
	return bad != 0;
}
