// switch_wait.h: when a resolution changed in play may change over, while its shaders are built on a thread of their own.
// Only the order of things: what builds them, the clock and the log come from the caller (rdp.cpp's SwitchWait). Everything
// runs on one thread. Checked by tests/switch_wait_test.sh.
//
// At most one builder at a time, however fast the choices come: the one before stops and has to be done with the pipeline in
// its hand, then the newest choice starts. A builder that isn't needed any more is never waited for, except by clear().
//
// Builder: ready() the shaders the game needs were tried, enough() those every game needs were (the others go on past the
// change then), failed() how many of those couldn't be built, stop() take nothing
// more off the list, done() nothing in hand or on the list, so its end takes no time.
#ifndef JOEY_SWITCH_WAIT_H
#define JOEY_SWITCH_WAIT_H

#include <memory>
#include <utility>

namespace RDP
{
enum class SwitchNote
{
	Dropped, // another choice, or none any more
	Built,   // every needed one was tried
	NotAll   // the time ran out: the rest of the list is dropped, what's missing is built as it's drawn with
};

// For the log. "Built" only when every one of them was.
inline const char *switch_note_words(SwitchNote what, unsigned failed)
{
	if (what == SwitchNote::Dropped)
		return "were dropped";
	if (what == SwitchNote::NotAll)
		return "weren't all built";
	return failed ? "were tried" : "were built";
}

template <typename Builder, typename Key>
class SwitchWaiter
{
public:
	// May the renderer for [key] be made now? [now] and [limit] in ms. [make](key) gives a Builder, or null when there's
	// nothing to build. [note](SwitchNote, ms since the choice, failed).
	template <typename Make, typename Note>
	bool poll(const Key &key, double now, double limit, Make &&make, Note &&note)
	{
		sweep();
		if (asked && !(key == wanted))
			cancel(now, note);
		if (!asked)
		{
			asked = true;
			wanted = key;
			since = now;
		}
		if (decided)
			return true;
		if (!building)
		{
			if (ending)
			{
				ending->stop(); // it may still be on the rest for the resolution before
				sweep();
			}
			if (!ending)
			{
				building = make(key);
				if (!building)
					return decided = true;
			}
		}
		const bool ready = building && building->ready();
		if (!ready && now - since < limit)
			return false;
		note(ready ? SwitchNote::Built : SwitchNote::NotAll, now - since, building ? building->failed() : 0u);
		if (building)
		{
			if (!ready && !building->enough())
				building->stop();
			ending = std::move(building); // the ones a game can wait for go on
		}
		return decided = true;
	}

	// The choice is gone: the resolution the game has, or a change that doesn't wait.
	template <typename Note>
	void cancel(double now, Note &&note)
	{
		sweep();
		if (asked && !decided)
			note(SwitchNote::Dropped, now - since, 0u);
		if (building)
		{
			building->stop();
			ending = std::move(building); // there's never one ending while one builds
		}
		asked = decided = false;
	}

	// The renderer was made.
	void switched() { asked = decided = false; }

	// At the end of a game: waits for the pipeline in hand.
	void clear()
	{
		if (building)
			building->stop();
		if (ending)
			ending->stop();
		building.reset();
		ending.reset();
		asked = decided = false;
	}

	void sweep()
	{
		if (ending && ending->done())
			ending.reset();
	}

	bool waiting() const { return asked && !decided; }
	unsigned builders() const { return unsigned(!!building) + unsigned(!!ending); }

private:
	std::unique_ptr<Builder> building, ending;
	Key wanted{};
	double since = 0.0;
	bool asked = false, decided = false;
};

// Where the change itself may happen: at a frame the game keeps, with a new picture, which is when the next one is least
// drawn. A frame run ahead is taken back with the RDP state kept before it, which only the renderer that kept it has. Its new
// picture counts for the next kept frame, which shows the same one again.
class SwitchPoint
{
public:
	bool at(bool taken_back, bool new_picture)
	{
		if (taken_back)
		{
			ahead |= new_picture;
			return false;
		}
		const bool here = new_picture || ahead;
		ahead = false;
		return here;
	}
	void reset() { ahead = false; }

private:
	bool ahead = false;
};
}

#endif
