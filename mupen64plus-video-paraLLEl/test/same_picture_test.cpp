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
	// [drained]: the shown rows' hash once the old renderer's work is in RDRAM
	void new_renderer(uint64_t drained) { r.hash = drained; timeline = landed = 0; seen.new_renderer(drained); }
	void change_scale(uint32_t to) { new_renderer(r.hash); r.scale = to; }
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
	for (int scale = 1; scale <= 2; ++scale) for (int interpolation = 0; interpolation <= 1; ++interpolation)
	{ // the CPU's first drawing comes before the first refresh after the change, and stays: shown once, at a new resolution or the
	  // same one (another texture pack), with the last picture's GPU work not known to have landed before
		Screen s;
		s.landed = 0;
		CHECK(!s.same(interpolation));
		s.change_scale(scale);
		s.r.hash = 8;
		CHECK(!s.same(interpolation));
		CHECK(s.same(interpolation));
		CHECK(s.same(interpolation));
	}
	for (int scale = 1; scale <= 2; ++scale)
	{ // the GPU's own late work, in RDRAM only with the drain, is no new picture
		Screen s;
		s.landed = 0;
		CHECK(!s.same(true, true));
		s.new_renderer(9);
		s.r.scale = scale;
		CHECK(s.same(true));
		CHECK(s.same(true));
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
	{ // only the CPU drew: known on that refresh alone, whatever the resolution did
		for (int scale = 1; scale <= 2; ++scale)
		{
			Screen s;
			CHECK(!s.same(true, true)); CHECK(!s.seen.cpu_drew);
			s.change_scale(scale);
			CHECK(s.same(true)); CHECK(!s.seen.cpu_drew);
			s.r.hash = 8;
			CHECK(!s.same(true)); CHECK(s.seen.cpu_drew);
			CHECK(s.same(true)); CHECK(!s.seen.cpu_drew);
		}
	}
	{ // every other reason for a new picture is not the CPU's drawing: the first refresh, a flip, the RDP, its work landing late,
	  // another resolution with interpolation off, interlaced
		Screen s;
		CHECK(!s.same(true)); CHECK(!s.seen.cpu_drew);
		s.r.vi[1] = 0x3daa80; s.r.hash = 8; CHECK(!s.same(true)); CHECK(!s.seen.cpu_drew);
		s.timeline = 101; s.r.hash = 9; CHECK(!s.same(true, true)); CHECK(!s.seen.cpu_drew);
		s.r.hash = 10; CHECK(s.same(true)); CHECK(!s.seen.cpu_drew);
		s.landed = 101; s.r.hash = 11; CHECK(s.same(true)); CHECK(!s.seen.cpu_drew);
		s.change_scale(2); CHECK(!s.same(false)); CHECK(!s.seen.cpu_drew);
		CHECK(s.same(false)); s.r.never = true; s.r.hash = 12; CHECK(!s.same(false)); CHECK(!s.seen.cpu_drew);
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
