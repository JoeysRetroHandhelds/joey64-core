// build_parts.h: which part of a list of shaders is done, when more than one thread builds them. A count of all that are done
// can't say so: with one thread at a long one the others go past it, and what they build further down the list counted for
// it. So each one counts for its own part. Filled before the first is handed out, then asked and told from any thread.
// Checked by tests/build_parts_test.sh.
#ifndef JOEY_BUILD_PARTS_H
#define JOEY_BUILD_PARTS_H

#include <stddef.h>
#include <stdint.h>
#include <atomic>
#include <unordered_map>

namespace RDP
{
class BuildParts
{
public:
	enum Part : uint8_t
	{
		Known, // needed whatever a play draws
		Seen,  // the play's own variants, which the general programs stand in for
		Rest
	};

	// The same one twice in a list is two jobs, both of the part it came in first.
	void add(uint64_t hash, Part part)
	{
		left[parts.emplace(hash, part).first->second].fetch_add(1, std::memory_order_relaxed);
	}

	// Built, refused by the driver or dropped: nobody is at it any more.
	void done(uint64_t hash)
	{
		const auto it = parts.find(hash);
		if (it != parts.end())
			left[it->second].fetch_sub(1, std::memory_order_acq_rel);
	}

	bool known(uint64_t hash) const
	{
		const auto it = parts.find(hash);
		return it != parts.end() && it->second == Known;
	}

	bool enough() const { return left[Known].load(std::memory_order_acquire) == 0; }
	bool ready() const { return enough() && left[Seen].load(std::memory_order_acquire) == 0; }
	bool all() const { return ready() && left[Rest].load(std::memory_order_acquire) == 0; }

private:
	std::unordered_map<uint64_t, Part> parts;
	std::atomic<unsigned> left[3] = {};
};
}
#endif
