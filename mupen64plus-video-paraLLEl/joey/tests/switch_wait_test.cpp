// switch_wait_test.cpp: switch_wait.h against builders on a made-up clock. Run by switch_wait_test.sh.
#include "../switch_wait.h"
#include <stdio.h>
#include <algorithm>
#include <string>
#include <vector>

static double now = 0.0;
static int bad = 0, checks = 0;
static int made = 0, stopped = 0, busy = 0, most_busy = 0, waited = 0;
#define CHECK(c) do { checks++; if (!(c)) { bad++; printf("line %d: %s\n", __LINE__, #c); } } while (0)

static double each = 700.0; // ms a pipeline takes
static int needed = 3, general = 3, rest = 2; // needed: the general ones and the game's own
static unsigned failing = 0;

// Works through its list one pipeline at a time; stop() lets it finish the one in hand.
struct Fake
{
	double start = now, stop_at = -1.0;
	int key;
	bool counted = true;
	explicit Fake(int k) : key(k) { made++; busy++; most_busy = std::max(most_busy, busy); }
	~Fake()
	{
		waited += !done();
		busy--;
	}
	int tried() const { return int((now - start) / each); }
	bool ready() const { return tried() >= needed; }
	bool enough() const { return tried() >= general; }
	unsigned failed() const { return failing; }
	void stop() { if (stop_at < 0.0) { stop_at = now; stopped++; } }
	bool done() const
	{
		if (tried() >= needed + rest)
			return true;
		return stop_at >= 0.0 && now >= start + each * (int((stop_at - start) / each) + 1);
	}
};

using Waiter = RDP::SwitchWaiter<Fake, int>;
static std::vector<int> keys;
static std::vector<RDP::SwitchNote> notes;
static unsigned last_failed = 0;
static std::unique_ptr<Fake> make(int k) { keys.push_back(k); return std::unique_ptr<Fake>(new Fake(k)); }
static void note(RDP::SwitchNote n, double, unsigned f) { notes.push_back(n); last_failed = f; }
static void begin() { keys.clear(); notes.clear(); made = stopped = busy = most_busy = waited = 0; failing = last_failed = 0; }

int main()
{
	{ // twelve choices 22 ms apart, each pipeline 700 ms: one builder at a time, the newest choice next
		begin();
		Waiter w;
		for (int i = 0; i < 12; i++, now += 22.0)
			CHECK(!w.poll(i, now, 8000.0, make, note));
		CHECK(made == 1 && w.builders() == 1);
		double from = now;
		while (!w.poll(11, now, 8000.0, make, note))
			now += 16.0;
		CHECK(made == 2 && most_busy == 1 && waited == 0);
		CHECK(keys.size() == 2 && keys[0] == 0 && keys[1] == 11);
		CHECK(now - from < 700.0 + 3 * 700.0 + 32.0);
		CHECK(notes.back() == RDP::SwitchNote::Built && std::count(notes.begin(), notes.end(), RDP::SwitchNote::Dropped) == 11);
		w.switched();
		// the rest go on, and the next choice stops them first
		CHECK(w.builders() == 1);
		CHECK(!w.poll(3, now, 8000.0, make, note) && made == 2 && stopped == 2);
		now += 700.0;
		CHECK(!w.poll(3, now, 8000.0, make, note) && made == 3 && most_busy == 1);
		w.clear();
		CHECK(busy == 0);
	}
	{ // the time limit: nothing more off the list, and one end only
		begin();
		each = 3000.0;
		Waiter w;
		CHECK(!w.poll(1, now, 8000.0, make, note));
		now += 7999.0;
		CHECK(!w.poll(1, now, 8000.0, make, note) && stopped == 0);
		now += 1.0;
		CHECK(w.poll(1, now, 8000.0, make, note) && stopped == 1 && notes.back() == RDP::SwitchNote::NotAll);
		CHECK(w.poll(1, now, 8000.0, make, note) && notes.size() == 1); // decided stays so until the change
		w.switched();
		now += 1000.0;
		w.sweep();
		CHECK(w.builders() == 0 && waited == 0);
	}
	{ // the time limit with the general ones built: the game's own go on after the change
		begin();
		each = 1000.0;
		needed = 12;
		Waiter w;
		CHECK(!w.poll(1, now, 8000.0, make, note));
		now += 7999.0;
		CHECK(!w.poll(1, now, 8000.0, make, note));
		now += 1.0;
		CHECK(w.poll(1, now, 8000.0, make, note) && stopped == 0 && notes.back() == RDP::SwitchNote::NotAll);
		w.switched();
		w.sweep();
		CHECK(w.builders() == 1);
		now += 6000.0;
		w.sweep();
		CHECK(w.builders() == 0 && waited == 0 && stopped == 0);
		needed = 3;
	}
	{ // the one before never lets go: the limit still counts from the choice, with no builder of its own
		begin();
		each = 20000.0;
		Waiter w;
		w.poll(1, now, 8000.0, make, note);
		now += 100.0;
		CHECK(!w.poll(2, now, 8000.0, make, note));
		now += 8000.0;
		CHECK(w.poll(2, now, 8000.0, make, note) && made == 1);
		w.clear();
		each = 700.0;
	}
	{ // taken back, failures, nothing to build
		begin();
		Waiter w;
		w.poll(1, now, 8000.0, make, note);
		w.cancel(now, note);
		CHECK(!w.waiting() && stopped == 1 && notes.back() == RDP::SwitchNote::Dropped);
		w.cancel(now, note);
		CHECK(notes.size() == 1);
		now += 5000.0;
		w.poll(2, now, 8000.0, make, note);
		failing = 2;
		now += 2100.0;
		CHECK(w.poll(2, now, 8000.0, make, note) && last_failed == 2);
		w.clear();
		CHECK(w.poll(5, now, 8000.0, [](int) { return std::unique_ptr<Fake>(); }, note));
	}
	{ // a still picture: the wait ends without the change, which comes with the next new picture
		begin();
		Waiter w;
		RDP::SwitchPoint p;
		bool changed = false;
		for (int i = 0; i < 200; i++, now += 16.0)
		{
			const bool here = p.at(false, false);
			changed |= w.poll(1, now, 8000.0, make, note) && here;
		}
		CHECK(!changed && !w.waiting() && notes.size() == 1 && notes[0] == RDP::SwitchNote::Built);
		CHECK(p.at(false, true) && w.poll(1, now, 8000.0, make, note));
	}
	{ // run-ahead: never in the frame that's taken back; its new picture counts for the kept frame after it
		RDP::SwitchPoint p;
		CHECK(!p.at(false, false)); // kept, hidden
		CHECK(!p.at(true, true));   // ahead, shown
		CHECK(p.at(false, false));  // kept: the same picture again
		CHECK(!p.at(false, false));
		CHECK(!p.at(true, true) && !p.at(true, false)); // two ahead
		CHECK(p.at(false, false));
		CHECK(!p.at(true, true));
		p.reset();
		CHECK(!p.at(false, false));
	}
	{ // Same resolution, pack hidden mid-build, then shown after ready on a repeat.
		begin();
		using Target = std::pair<unsigned, bool>;
		RDP::SwitchWaiter<Fake, Target> w;
		auto choose = [](Target t) { return make(int(t.first * 2 + t.second)); };
		CHECK(!w.poll({4, true}, now, 8000, choose, note));
		now += 100;
		CHECK(!w.poll({4, false}, now, 8000, choose, note));
		CHECK(stopped == 1 && made == 1 && w.builders() == 1);
		now += 700;
		CHECK(!w.poll({4, false}, now, 8000, choose, note));
		now += 2100;
		CHECK(w.poll({4, false}, now, 8000, choose, note));
		CHECK(!w.poll({4, true}, now, 8000, choose, note));
		now += 700;
		CHECK(!w.poll({4, true}, now, 8000, choose, note));
		CHECK((keys == std::vector<int>{9, 8, 9}));
		now += 2100;
		CHECK(w.poll({4, true}, now, 8000, choose, note));
		CHECK(most_busy == 1 && waited == 0);
		w.switched();
		now += 1400;
		w.sweep();
		CHECK(!w.waiting() && w.builders() == 0 && waited == 0);
	}
	{ // the log's words: "built" only when every one was
		const auto words = [](RDP::SwitchNote what, unsigned failed) { return std::string(RDP::switch_note_words(what, failed)); };
		CHECK(words(RDP::SwitchNote::Built, 0) == "were built");
		CHECK(words(RDP::SwitchNote::Built, 127) == "were tried");
		CHECK(words(RDP::SwitchNote::NotAll, 0) == "weren't all built" && words(RDP::SwitchNote::NotAll, 3) == "weren't all built");
	}
	printf("%d checks, %d failed\n", checks, bad);
	return bad != 0;
}
