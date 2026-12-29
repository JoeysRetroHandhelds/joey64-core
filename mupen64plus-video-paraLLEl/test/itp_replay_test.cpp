// g++ -std=c++17 -Wall -o itp_replay_test mupen64plus-video-paraLLEl/test/itp_replay_test.cpp && ./itp_replay_test
// The scissor each generated picture is drawn with, over state loads: always the one its real task was drawn with.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <vector>
#include "../itp_replay.h"

static const uint64_t A = 0xed000000005003c0ull, B = 0xed0a00a0003c0280ull;
static const uint64_t draw = 0xf600000000000000ull, sync = 0xe700000000000000ull;

struct Game                                         // the real processor's scissor (rdp.cpp scissor_now)
{
	uint64_t now = 0;
	itp_stream task(const std::vector<uint64_t> &commands, std::vector<uint8_t> &bytes)
	{
		itp_stream s{};
		s.scissor = now;                            // itp_task_begin
		bytes.clear();
		for (uint64_t c : commands)
		{
			for (int k = 56; k >= 0; k -= 8) bytes.push_back(uint8_t(c >> k));
			if ((c >> 56 & 63) == 0x2d) now = c;
		}
		s.data = bytes.data();
		s.size = bytes.size();
		return s;
	}
};
struct Second { uint64_t scissor = 0; std::vector<uint64_t> drawn; unsigned sent = 0; };

int main()
{
	{   // A board picture: the scene and four more tasks. The next blend starts at the scene.
		static_assert(ITP_MAX_TAIL >= 6);
		itp_history h{};
		assert(itp_link(&h, 1, 0, 1, 5) == 0);
		assert(itp_link(&h, 1, 5, 6, 10) == 1);
		assert(itp_link(&h, 1, 10, 12, 12) == 6); // flat task before the scene
		assert(itp_link(&h, 1, 13, 14, 14) == 0); // task 13 missing
		assert(itp_link(&h, 1, 14, 15, 15) == 14);
		assert(itp_link(&h, 2, 15, 16, 16) == 0); // state load
		assert(itp_link(&h, 2, 16, 17, 23) == 16); // longer picture
		assert(itp_link(&h, 2, 23, 24, 28) == 17);
	}
	unsigned len[64];
	for (unsigned &l : len) l = 1;
	auto play = [&](Second &p, const itp_stream &s) {
		return itp_replay(s, len, [&](unsigned n, const uint32_t *w) {
			assert(n == 2);
			const uint64_t c = uint64_t(w[0]) << 32 | w[1];
			p.sent++;
			if ((c >> 56 & 63) == 0x2d) p.scissor = c;
			if (c == draw) p.drawn.push_back(p.scissor);
		});
	};
	std::vector<uint8_t> b0, b1, b2;
	{   // sent once at boot, never again
		Game g; Second p;
		assert(play(p, g.task({A, draw}, b0)));
		assert(play(p, g.task({draw}, b1)));
		assert((p.drawn == std::vector<uint64_t>{A, A}));
	}
	{   // a replay with A, a state with B loaded, a replay without one of its own
		Game g; Second p;
		play(p, g.task({A, draw}, b0));
		g.now = B;                                  // state_scissor_load
		play(p, g.task({draw}, b1));
		assert((p.drawn == std::vector<uint64_t>{A, B}));
	}
	{   // the same, with a replay from before the load that finishes only after it
		Game g; Second p;
		play(p, g.task({A, draw}, b0));
		const itp_stream late = g.task({A, draw}, b1);
		g.now = B;
		const itp_stream after = g.task({draw}, b2);
		play(p, late);
		play(p, after);
		assert((p.drawn == std::vector<uint64_t>{A, A, B}));
	}
	{   // changed by a task that was not replayed
		Game g; Second p;
		play(p, g.task({A, draw}, b0));
		g.task({B, draw}, b1);
		play(p, g.task({draw}, b2));
		assert((p.drawn == std::vector<uint64_t>{A, B}));
	}
	{   // its own wins, and changes within a task stay in place
		Game g; Second p;
		g.now = A;
		play(p, g.task({draw, B, draw, sync}, b0));
		assert((p.drawn == std::vector<uint64_t>{A, B}));
	}
	{   // none known: nothing added; cut short: refused
		Game g; Second p;
		itp_stream s = g.task({draw}, b0);
		assert(play(p, s) && p.sent == 1);
		s.size -= 3;
		assert(!play(p, s));
	}
	puts("itp_replay: ok");
}
