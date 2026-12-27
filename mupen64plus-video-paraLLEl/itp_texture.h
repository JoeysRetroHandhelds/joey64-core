// Joey64: which pack replacement each textured draw of a real task got, and the same choice again for its replays
// (interp_gen.c). A replay sends the real task's texture commands word for word, only its vertices move, so the state a
// texture is drawn from says which draw it was. The same state can come up again with another replacement (a texture that
// finished loading in between, or new texels written to the same address), so each draw also has its place: how many
// texture commands came before it in the task, then which draw since the last of them. Triangles can come or go (the
// camera is another one), so a draw takes what was in use at its place, and when that was another state, the nearest
// place that had its own. Never another state's. Nothing here reads RDRAM or knows a pack. Test: test/itp_texture_test.cpp.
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
	uint64_t color[256] = {};               // the last palette load to each entry: one can leave part of 16 as it was
	uint64_t lut[16] = {};                  // each 16 of them in one
	bool rice = false;                      // the pack has Rice Video's keys: a 4-bit texture's palette can come from entry palette << 5
	uint32_t timg[2] = {}, mode = 0, comb[2] = {};
	uint32_t commands = 0, draws = 0;       // texture commands so far, textured draws since the last one

	static uint64_t mix(uint64_t h, uint64_t v)
	{
		h = (h ^ v) * 0x9E3779B97F4A7C15ull;
		return h ^ h >> 29;
	}

	void command(unsigned op, const uint32_t *w) // w: the command's words
	{
		if (!apply(op, w))
			return;
		commands++;
		draws = 0;
	}
	// A textured draw's place, in a task that began after `from` commands.
	int64_t draw(uint32_t from) { return int64_t(int32_t(commands - from)) * 65536 + (draws < 65535 ? draws++ : 65535); }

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
				{
					const unsigned p = tile[k][1] >> 20 & 15;
					h = mix(h, lut[p]);
					if (rice && p && p < 8)
						h = mix(h, lut[p * 2]);
				}
				else
					for (uint64_t l : lut) h = mix(h, l);
			}
		}
		return h;
	}

private:
	// False: it does not touch what a texture is drawn from.
	bool apply(unsigned op, const uint32_t *w)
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
				const unsigned first = at - 256, end = first + n < 256 ? first + n : 256;
				for (unsigned i = first; i < end; i++)
					color[i] = mix(h, at);
				for (unsigned b = first / 16; b * 16 < end; b++)
				{
					uint64_t all = 0;
					for (unsigned i = 0; i < 16; i++) all = mix(all, color[b * 16 + i]);
					lut[b] = all;
				}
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
	unsigned gen = 0;                       // interp_gen.c's history it is part of: a state load or a pause begins another
	ItpTexState start;                      // what the task found
	uint32_t commands = 0;                  // texture commands in it
	std::vector<uint64_t> keys;             // a new entry wherever the state or its replacements change
	std::vector<int64_t> from;              // per entry: its first draw's place (ItpTexState::draw)
	std::vector<uint32_t> at;               // per entry: its words' place << 8 | the tiles that have one
	std::vector<uint32_t> words;

	void begin(const ItpTexState &now, uint32_t frame_now, unsigned pack_now, unsigned gen_now)
	{
		seq = 0;
		frame = frame_now;
		pack = pack_now;
		gen = gen_now;
		start = now;
		commands = 0;
		keys.clear();
		from.clear();
		at.clear();
		words.clear();
		memset(last, 0, sizeof(last));
	}
	void add(uint64_t key, int64_t draw, const ItpWant &want)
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
		from.push_back(draw);
		at.push_back(place);
	}
	void end(const ItpTexState &now) { commands = now.commands - start.commands; }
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
	unsigned found = 0, moved = 0, from_older = 0, missing = 0; // moved: of the found, those at another place
	uint32_t frame = 0;                     // the oldest one any of them drew in

	// The picture of the real tasks first to last, from the last 32 kept by number. All are of one pack and one history: a
	// task from before a state load, a pause or a gap in the recording is of another picture, however new. False: not all
	// are there.
	bool gather(const std::shared_ptr<ItpTexTask> (&kept)[32], uint64_t first_seq, uint64_t last_seq, unsigned pack, uint32_t frame_now, uint32_t max_age)
	{
		own.clear();
		older.clear();
		for (uint64_t s = first_seq; s <= last_seq; s++)
		{
			auto &t = kept[s % 32];
			if (!t || t->seq != s || t->pack != pack || (!own.empty() && t->gen != own[0]->gen))
				return false;
			own.push_back(t);
		}
		if (own.empty())
			return false;
		frame = own[0]->frame;
		for (uint64_t s = first_seq; s-- > 1 && first_seq - s <= 3;)
		{
			auto &t = kept[s % 32];
			if (t && t->seq == s && t->pack == pack && t->gen == own[0]->gen && frame_now - t->frame <= max_age)
			{
				older.push_back(t);
				frame = t->frame;
			}
		}
		return true;
	}
	void begin()
	{
		state = own[0]->start;
		first = state.commands;
		at = {};
		off = other = until = 0;
		have = false;
		found = moved = from_older = missing = 0;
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
		const int64_t raw = state.draw(first), draw = raw + off;
		if (have && key == last && draw < until)
			return false;
		have = true;
		last = key;
		until = ((draw >> 16) + 1) * 65536; // the next texture command
		bool here = go(draw, key);
		// Where the replay left commands out (a part out of view), every place after it is off by as many. `other` is by how
		// much the last draw found elsewhere was; it counts once a second draw is right there.
		if (!here && other != off && go(raw + other, key))
		{
			off = other;
			here = true;
		}
		if (here)
		{
			At next = at;
			until = step_on(next) ? place(next) : INT64_MAX;
		}
		else if (near(draw, key))
		{
			moved++;
			other = ((place(at) >> 16) - (raw >> 16)) * 65536;
		}
		else
		{
			for (auto &o : older)       // what it had last
				for (size_t i = o->keys.size(); i-- > 0;)
					if (o->keys[i] == key)
					{
						o->get(i, want);
						from_older++;
						return true;
					}
			missing++;
			memset(want, 0, sizeof(want));
			return true;
		}
		own[at.task]->get(at.entry, want);
		found++;
		return true;
	}

private:
	struct At { size_t task = 0, entry = 0; int64_t base = 0; }; // base: the task's first place in the picture
	static int64_t span(const ItpTexTask &t) { return int64_t(t.commands) * 65536; }
	bool step_on(At &a) const
	{
		At b = a;
		for (b.entry++; b.entry >= own[b.task]->keys.size(); b.entry = 0)
		{
			if (b.task + 1 >= own.size())
				return false;
			b.base += span(*own[b.task++]);
		}
		a = b;
		return true;
	}
	bool step_back(At &a) const
	{
		At b = a;
		while (b.entry == 0)
		{
			if (b.task == 0)
				return false;
			b.base -= span(*own[--b.task]);
			b.entry = own[b.task]->keys.size();
		}
		b.entry--;
		a = b;
		return true;
	}
	bool is(const At &a, uint64_t key) const { return a.entry < own[a.task]->keys.size() && own[a.task]->keys[a.entry] == key; }
	int64_t place(const At &a) const { return a.base + (a.entry < own[a.task]->from.size() ? own[a.task]->from[a.entry] : 0); }
	// To the entry in use at this place. False: it is another state's.
	bool go(int64_t draw, uint64_t key)
	{
		while (place(at) > draw && step_back(at)) {}
		for (At b = at; step_on(b) && place(b) <= draw;)
			at = b;
		return is(at, key);
	}
	// To this state's nearest entry around `at`, in texture commands. An entry goes on up to the next one.
	bool near(int64_t draw, uint64_t key)
	{
		At back = at, on = at;
		int64_t behind = INT64_MAX;
		for (int64_t end = place(back); behind == INT64_MAX && step_back(back); end = place(back))
			if (is(back, key))
				behind = (draw >> 16) - ((end - 1) >> 16);
		while (step_on(on) && (place(on) >> 16) - (draw >> 16) <= behind)
			if (is(on, key))
			{
				at = on;
				return true;
			}
		if (behind == INT64_MAX)
			return false;
		at = back;
		return true;
	}
	ItpTexState state;
	uint32_t first = 0;
	At at;                                  // the entry last looked at
	int64_t until = 0;                      // the last draw's replacements hold up to here
	int64_t off = 0, other = 0;
	uint64_t last = 0;
	bool have = false;
};

// Which pack's image a second processor has. It gets the images of one pack only, however often that one grows: it is made
// new when a pack ends, so an image on its way to it is never replaced by another pack's, and none stays behind in it.
struct ItpTexShare
{
	unsigned pack = 0, serial = 0;          // 0: none yet
	// The image `serial_now` of `pack_now` (0: no pack). give: hand it over. False: this processor belongs to another pack.
	bool take(unsigned pack_now, unsigned serial_now, bool &give)
	{
		give = false;
		if (pack && pack != pack_now)
			return false;
		if (!pack_now || serial == serial_now)
			return true;
		pack = pack_now;
		serial = serial_now;
		return give = true;
	}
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
