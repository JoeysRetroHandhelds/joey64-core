// same_picture.h: would this refresh show the picture that is on screen already? The rule only, what it needs comes from the
// caller (rdp.cpp's Dup). Checked by test/same_picture_test.cpp.
#ifndef JOEY_SAME_PICTURE_H
#define JOEY_SAME_PICTURE_H

#include <stdint.h>
#include <string.h>

namespace RDP
{
struct SamePicture
{
	enum { Regs = 9 };
	struct Refresh
	{
		uint32_t vi[Regs];  // the VI registers that choose the picture
		uint32_t scale;     // the renderer's resolution
		uint64_t hash;      // of the shown rows in RDRAM
		bool drew;          // the RDP drew into them since the refresh before
		bool never;         // no active picture, or interlaced: never the same
	};

	bool have_last = false;
	uint32_t last_vi[Regs] = {}, last_scale = 0;
	uint64_t last_hash = 0;
	// The RDP's results reach RDRAM (where the hash looks for CPU drawing) only when its GPU work for the frame finishes: right
	// after a draw into the shown rows the hash still sees the old picture. Until then (settle_until on the timeline) the hash is
	// not compared, and once there it is taken anew, so a frame the GPU finished late is not counted as CPU drawing (GoldenEye
	// and Paper Mario: no repeats were found at all).
	uint64_t settle_until = 0;
	bool settling = false;
	bool vi_same = false, hash_same = false; // of the last same()
	bool cpu_drew = false; // and: only the CPU changed the rows on screen. Known, not guessed: false while the RDP's work may still land

	// [keep_at_new_scale]: another resolution alone makes no new picture. The renderer for it has the picture on screen at native
	// size only, and with interpolation on the one on screen may be a generated one, which it doesn't have at all: the picture
	// stays until the game draws or shows another. Off: it is scanned out again.
	// [timeline]: this frame's work ends there. [reached](value): the GPU has.
	template <typename Reached>
	bool same(const Refresh &r, bool keep_at_new_scale, uint64_t timeline, Reached &&reached)
	{
		vi_same = memcmp(r.vi, last_vi, sizeof(last_vi)) == 0 && (keep_at_new_scale || r.scale == last_scale);
		hash_same = r.hash == last_hash;
		if (r.drew || !vi_same || !have_last) // a draw into the shown range, or a flip to a buffer drawn earlier
		{
			settle_until = timeline;
			settling = true;
		}
		else if (settling)
		{
			if (reached(settle_until))
				settling = false; // results in RDRAM now: this hash is the new baseline
			hash_same = true;
		}
		const bool is = have_last && !r.drew && hash_same && vi_same && !r.never;
		cpu_drew = have_last && !r.drew && !hash_same && !r.never && memcmp(r.vi, last_vi, sizeof(last_vi)) == 0;
		memcpy(last_vi, r.vi, sizeof(last_vi));
		last_scale = r.scale;
		last_hash = r.hash;
		have_last = true;
		return is;
	}

	// Another renderer, the old one's GPU work done and in RDRAM, before the game goes on. [hash]: of the rows last shown, now. It
	// is the baseline: what differs from it on the next refresh is the CPU's drawing. The old timeline means nothing any more.
	void new_renderer(uint64_t hash)
	{
		last_hash = hash;
		settle_until = 0;
		settling = false;
	}
};

// Without the hold, the game's own picture goes on screen once, when it is new, and then the generated ones after it. What the
// CPU draws into the picture on screen later belongs to no new one, so it asks for the game's picture once more.
struct CpuDrawing
{
	enum { Patience = 12 };
	bool due = false;
	unsigned waited = 0;

	void drew() { due = true; }
	void shown() { due = false; waited = 0; } // the game's picture went on screen, or there is none to go back to

	// On a refresh with nothing newer to show: the game's picture again? [behind]: a generated one, after it, is on screen. The
	// next picture is close then and has the drawing too, so only one that doesn't come for Patience refreshes is not waited
	// for: a step back otherwise. [held]: the rows on screen already hold a later picture (vi_dp_held).
	bool show(bool behind, bool held)
	{
		if (!due || held)
			return false;
		return !behind || ++waited >= Patience;
	}
};
}

#endif
