// g++ -std=c++14 test/upscale_growth_test.cpp -o upscale_growth_test
#include "../parallel-rdp/parallel-rdp/upscale_growth.hpp"
#include <cassert>

int main()
{
	RDP::UpscaleGrowth state;
	// Normal growth never holds the picture.
	state.grew();
	assert(!state.hold() && !state.deferred() && !state.recovering());
	assert(!state.failed(132, false));
	assert(state.hold() && state.reclaim());
	assert(state.take_retry() == 132);
	state.grew();
	assert(!state.hold() && !state.recovering());

	// Shortage cleared during a draw. Show the following redraw.
	state.failed(160, false);
	assert(state.take_retry() == 160);
	state.failed(160, true);
	state.tick();
	assert(state.recovering() && !state.hold());
	state.grew();
	assert(state.hold() && !state.reclaim());
	assert(state.take_retry() == 0 && !state.hold());

	// Force continuous allocation failure for six seconds. The draw and
	// video fetch can both request a page in the same frame.
	unsigned holds = 0, drains = 0, warnings = 0, attempts = 0;
	for (unsigned frame = 0; frame < 360; ++frame)
	{
		state.tick();
		for (unsigned pass = 0; pass < 2; ++pass)
		{
			if (state.pending() || state.deferred())
				continue;
			++attempts;
			warnings += state.failed(180, false);
		}
		if (state.hold())
		{
			++holds;
			drains += state.reclaim();
			if (auto retry = state.take_retry())
				warnings += state.failed(retry, true);
		}
		assert(!state.pending());
	}
	assert(holds == 6 && drains == 1 && warnings == 1 && attempts == 18);
	assert(state.deferred());
	for (unsigned i = 0; i < 7; ++i)
		state.tick();
	assert(!state.deferred() && state.recovering());
	state.grew();
	assert(state.hold() && !state.reclaim());
	assert(state.take_retry() == 0 && !state.hold());
	assert(!state.recovering());

	// Changing scale resets the recovery state.
	state.failed(190, false);
	state = {};
	assert(!state.hold() && !state.deferred() && !state.recovering());
}
