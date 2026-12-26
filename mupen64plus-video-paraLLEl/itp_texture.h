// Joey64: which pack replacement each textured draw of a real task got, and the same choice again for its replays
// (interp_gen.c). A replay sends the real task's texture commands word for word, only its vertices move, so the state a
// texture is drawn from says which draw it was. Triangles can come or go (the camera is another one), so draws are found
// by that state, in order, and not by number. Nothing here reads RDRAM or knows a pack. Test: test/itp_texture_test.cpp.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

// 8 tiles of { present | mips << 1, offset, size, orig }, as TexPack::apply sends them
using ItpWant = uint32_t[8][4];

static inline bool itp_textured(unsigned op)
{
	return op == 0x0a || op == 0x0b || op == 0x0e || op == 0x0f || op == 0x24 || op == 0x25;
}

struct ItpTexState
{
	uint32_t tile[8][2] = {}, size[8][2] = {};
	uint64_t load[512] = {};                // the last load to each TMEM word
	uint64_t lut[16] = {};                  // the last palette load over each 16 entries
	uint32_t timg[2] = {}, mode = 0, comb[2] = {};

	static uint64_t mix(uint64_t h, uint64_t v)
	{
		h = (h ^ v) * 0x9E3779B97F4A7C15ull;
		return h ^ h >> 29;
	}

	// w: the command's words. False: it does not touch what a texture is drawn from.
	bool command(unsigned op, const uint32_t *w)
	{
		const unsigned t = w[1] >> 24 & 7;
		switch (op)
		{
		case 0x3d: // SetTextureImage: read by the loads after it
			timg[0] = w[0];
			timg[1] = w[1];
			return false;
		case 0x35: // SetTile
			tile[t][0] = w[0] & 0xffffff;
			tile[t][1] = w[1] & 0xffffff;
			return true;
		case 0x32: // SetTileSize
			resize(t, w);
			return true;
		case 0x33: // LoadBlock
		case 0x34: // LoadTile
			load[tile[t][0] & 511] = source(op, w);
			resize(t, w);
			return true;
		case 0x30: // LoadTLUT
		{
			const unsigned at = tile[t][0] & 511;
			const uint64_t h = source(op, w);
			resize(t, w);
			if (at < 256)
				load[at] = h;
			else
			{
				const unsigned n = ((w[1] >> 14 & 1023) - (w[0] >> 14 & 1023) & 1023) + 1;
				for (unsigned b = (at - 256) / 16; b < 16 && b * 16 < at - 256 + n; b++)
					lut[b] = mix(h, at);
			}
			return true;
		}
		case 0x2f: // SetOtherModes: cycle type, sharpen / detail, LOD, palette
			if (mode == (w[0] & 0x37c000))
				return false;
			mode = w[0] & 0x37c000;
			return true;
		case 0x3c: // SetCombine: whether the draw reads a second texture
			comb[0] = w[0] & 0xffffff;
			comb[1] = w[1];
			return true;
		}
		return false;
	}

	// The state a textured draw takes its textures from.
	uint64_t key(unsigned op, const uint32_t *w) const
	{
		const bool rect = op == 0x24 || op == 0x25;
		const unsigned t = rect ? w[1] >> 24 & 7 : w[0] >> 16 & 7, levels = rect ? 0 : w[0] >> 19 & 7;
		const unsigned n = mode & 0x10000 && levels ? (levels + 3 < 8 ? levels + 3 : 8) : 2;
		uint64_t h = mix(mode, uint64_t(comb[0]) << 32 | comb[1]);
		h = mix(h, t << 8 | (mode & 0x10000 ? levels : 0));
		if (rect && (mode >> 20 & 3) == 2)  // copy: a texture can take its size from the rectangle
			h = mix(h, uint64_t(((w[0] >> 12 & 0xfff) - (w[1] >> 12 & 0xfff)) & 0xfff) << 12 | (((w[0] & 0xfff) - (w[1] & 0xfff)) & 0xfff));
		for (unsigned i = 0; i < n; i++)
		{
			const unsigned k = (t + i) & 7;
			h = mix(h, uint64_t(tile[k][0]) << 32 | tile[k][1]);
			h = mix(h, uint64_t(size[k][0]) << 32 | size[k][1]);
			h = mix(h, load[tile[k][0] & 511]);
			if ((mode & 0x8000) || (tile[k][0] >> 21 & 7) == 2)
			{
				if ((tile[k][0] >> 19 & 3) == 0)
					h = mix(h, lut[tile[k][1] >> 20 & 15]);
				else
					for (uint64_t l : lut) h = mix(h, l);
			}
		}
		return h;
	}

private:
	void resize(unsigned t, const uint32_t *w)
	{
		size[t][0] = w[0] & 0xffffff;
		size[t][1] = w[1] & 0xffffff;
	}
	uint64_t source(unsigned op, const uint32_t *w) const
	{
		uint64_t h = mix(op, uint64_t(timg[0] & 0xffffff) << 32 | timg[1]);
		h = mix(h, uint64_t(w[0]) << 32 | w[1]);
		return mix(h, uint64_t(tile[w[1] >> 24 & 7][0]) << 32 | tile[w[1] >> 24 & 7][1]);
	}
};

// One real task. Filled on the emulation thread, then only read.
struct ItpTexTask
{
	uint64_t seq = 0;
	uint32_t frame = 0;                     // TexPack's frame it began in: its replacements were drawn then or later
	unsigned pack = 0;                      // the pack's image they are places in
	ItpTexState start;                      // what the task found
	std::vector<uint64_t> keys;             // a new entry wherever the state or its replacements change
	std::vector<uint32_t> at;               // per entry: its words' place << 8 | the tiles that have one
	std::vector<uint32_t> words;

	void begin(const ItpTexState &now, uint32_t frame_now, unsigned pack_now)
	{
		seq = 0;
		frame = frame_now;
		pack = pack_now;
		start = now;
		keys.clear();
		at.clear();
		words.clear();
		memset(last, 0, sizeof(last));
	}
	void add(uint64_t key, const ItpWant &want)
	{
		const bool same = !at.empty() && !memcmp(last, want, sizeof(last));
		if (same && keys.back() == key)
			return;
		if (!same)
		{
			uint32_t mask = 0;
			place = uint32_t(words.size());
			for (unsigned i = 0; i < 8; i++)
				if (want[i][0])
				{
					mask |= 1u << i;
					words.insert(words.end(), want[i], want[i] + 4);
				}
			place = place << 8 | mask;
			memcpy(last, want, sizeof(last));
		}
		keys.push_back(key);
		at.push_back(place);
	}
	void get(size_t i, ItpWant &want) const
	{
		const uint32_t *w = words.data() + (at[i] >> 8);
		memset(want, 0, sizeof(want));
		for (unsigned t = 0; t < 8; t++)
			if (at[i] >> t & 1)
			{
				memcpy(want[t], w, sizeof(want[t]));
				w += 4;
			}
	}

private:
	ItpWant last = {};
	uint32_t place = 0;
};

// One replay of a picture made of `own` real tasks, in order. `older`: tasks before it, the newest first, for what is in
// view between two pictures and not in the second any more.
struct ItpTexReplay
{
	std::vector<std::shared_ptr<const ItpTexTask>> own, older;
	unsigned found = 0, from_older = 0, missing = 0;

	void begin()
	{
		state = own[0]->start;
		task = 0;
		next = 0;
		have = false;
		found = from_older = missing = 0;
	}
	// want: the tiles' replacements for this draw. False: as for the last one, or not a textured draw.
	bool command(unsigned op, const uint32_t *w, ItpWant &want)
	{
		if (!itp_textured(op))
		{
			state.command(op, w);
			return false;
		}
		const uint64_t key = state.key(op, w);
		if (have && key == last)
			return false;
		have = true;
		last = key;
		// on from the last one, then from the picture's start
		const size_t from_task = task, from = next;
		for (size_t k = 0; k <= own.size(); k++)
		{
			const size_t t = (from_task + k) % own.size();
			const size_t lo = k ? 0 : from, hi = k == own.size() ? from : own[t]->keys.size();
			if (look(*own[t], key, lo, hi, want))
			{
				task = t;
				next = place;
				found++;
				return true;
			}
		}
		for (auto &o : older)
			if (look(*o, key, 0, o->keys.size(), want))
			{
				from_older++;
				return true;
			}
		missing++;
		memset(want, 0, sizeof(want));
		return true;
	}

private:
	bool look(const ItpTexTask &t, uint64_t key, size_t lo, size_t hi, ItpWant &want)
	{
		for (size_t i = lo; i < hi; i++)
			if (t.keys[i] == key)
			{
				t.get(i, want);
				place = i;
				return true;
			}
		return false;
	}
	ItpTexState state;
	size_t task = 0, next = 0, place = 0;
	uint64_t last = 0;
	bool have = false;
};

// Replays the GPU has not finished, by the frame their replacements were drawn in: the loader leaves everything drawn
// from the oldest one on alone. The emulation thread and the replays' thread, under the caller's lock.
struct ItpTexHolds
{
	struct Hold { uint32_t frame; uint64_t value; };
	std::vector<Hold> list;
	uint32_t oldest() const                 // 0: none
	{
		uint32_t f = 0;
		for (auto &h : list)
			if (!f || int32_t(h.frame - f) < 0) f = h.frame;
		return f;
	}
	template <typename Reached>
	void release(Reached &&reached)
	{
		size_t n = 0;
		for (auto &h : list)
			if (h.value == UINT64_MAX || !reached(h.value)) list[n++] = h;
		list.resize(n);
	}
};
