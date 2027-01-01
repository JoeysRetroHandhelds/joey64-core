#pragma once

#include <cstdint>

namespace RDP
{
// A short shortage can clear after spare images and command buffers are released.
// Limit the hold to six scanouts (100 ms at 60 Hz), then keep presenting with the
// existing pool and try the minimum allocation once per 30 scanouts on demand.
class UpscaleGrowth
{
public:
	bool pending() const { return needed != 0; }
	bool hold() const { return pending() || refilled; }
	bool reclaim() const { return pending() && !recovering(); }
	bool recovering() const { return held != 0; }
	bool deferred() const { return cooldown != 0; }

	void tick()
	{
		if (cooldown)
			--cooldown;
	}

	// Called after both sizes failed, or after an exact-size retry failed.
	// Return true once when switching to shared pages.
	bool failed(uint32_t slots, bool after_reclaim)
	{
		if (held >= MaxHeld)
		{
			cooldown = 30;
			if (held > MaxHeld)
				return false;
			++held;
			return true;
		}
		if (!after_reclaim)
			needed = slots;
		if (after_reclaim || recovering())
			++held;
		return false;
	}

	void grew()
	{
		if (recovering())
			refilled = true;
		held = cooldown = 0;
	}

	// Only the first failure warrants an idle wait and an immediate retry.
	uint32_t take_retry()
	{
		const uint32_t slots = reclaim() ? needed : 0;
		needed = 0;
		refilled = false;
		return slots;
	}

private:
	static constexpr unsigned MaxHeld = 6;
	uint32_t needed = 0;
	unsigned held = 0;
	unsigned cooldown = 0;
	bool refilled = false;
};
}
