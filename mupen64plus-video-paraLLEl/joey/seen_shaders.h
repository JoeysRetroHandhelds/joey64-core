// seen_shaders.h: what a play has drawn with, as far as it picks the rasterizer and depth blend programs' variants, without
// the scale. A resolution changed in play builds the same states' variants for the new size before it comes up (rdp.cpp's
// SwitchWait). Filled by the thread that records passes, read by the emulation thread. Checked by tests/seen_shaders_test.sh.
#ifndef JOEY_SEEN_SHADERS_H
#define JOEY_SEEN_SHADERS_H

#include <stdint.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <tuple>
#include <vector>

namespace RDP
{
// A rasterizer state: constants 2 to 7 less the scale's bits. [grouped]: the program that shades once an N64 pixel was due
// for its pass, [native]: all its primitives are of the native size.
struct SeenRaster
{
	uint32_t flags, combiner[4], dither;
	bool grouped, native;
	bool operator<(const SeenRaster &o) const
	{
		return std::tie(flags, combiner[0], combiner[1], combiner[2], combiner[3], dither, grouped, native) <
		       std::tie(o.flags, o.combiner[0], o.combiner[1], o.combiner[2], o.combiner[3], o.dither, o.grouped, o.native);
	}
};

// A pass's depth blend. [fine]: constant 7's fine dither bits. [no_depth]: nothing in it compares depth.
struct SeenBlend
{
	uint32_t fmt, fine;
	bool same_addr, no_depth, grouped;
	bool operator<(const SeenBlend &o) const
	{
		return std::tie(fmt, fine, same_addr, no_depth, grouped) < std::tie(o.fmt, o.fine, o.same_addr, o.no_depth, o.grouped);
	}
};

// Whether a pass shades its native-size primitives once an N64 pixel at some larger scale. [native] and [total]: its tiles
// at [samples] a pixel. The draw itself asks for 256 such tiles and an eighth of the pass. [no] and [yes]: which of the two
// a scale of 2x to 8x can make of it.
inline void seen_grouping(uint64_t native, uint64_t total, unsigned samples, bool &no, bool &yes)
{
	const bool share = native && native * 8 >= total;
	yes = share && native * 64 >= uint64_t(256) * samples;
	no = !share || native * 4 < uint64_t(256) * samples;
}

class SeenShaders
{
public:
	static constexpr size_t Most = 1024; // of each kind. A game has a few dozen

	// Off until a resolution can change in play: then one frame in eight is noted.
	std::atomic<bool> on{false};

	template <typename Rasters>
	void pass(const Rasters &rasters, size_t count, const SeenBlend *blends, size_t num_blends, uint32_t now_ms)
	{
		std::lock_guard<std::mutex> holder{lock};
		for (size_t i = 0; i < count; i++)
			note(raster_uses, rasters[i], now_ms);
		for (size_t i = 0; i < num_blends; i++)
			note(blend_uses, blends[i], now_ms);
	}

	// Those drawn with in the last [recent_ms] first, the most used ones in front. Returns how many those are.
	size_t rasters(std::vector<SeenRaster> &out, uint32_t now_ms, uint32_t recent_ms) { return list(raster_uses, out, now_ms, recent_ms); }
	size_t blends(std::vector<SeenBlend> &out, uint32_t now_ms, uint32_t recent_ms) { return list(blend_uses, out, now_ms, recent_ms); }

	void clear()
	{
		std::lock_guard<std::mutex> holder{lock};
		raster_uses.clear();
		blend_uses.clear();
	}

private:
	struct Use
	{
		uint32_t last, times;
	};
	std::mutex lock;
	std::map<SeenRaster, Use> raster_uses;
	std::map<SeenBlend, Use> blend_uses;

	template <typename Map, typename T>
	static void note(Map &uses, const T &what, uint32_t now_ms)
	{
		auto it = uses.find(what);
		if (it == uses.end())
		{
			if (uses.size() >= Most)
				return;
			it = uses.emplace(what, Use{ now_ms, 0 }).first;
		}
		it->second.last = now_ms;
		it->second.times++;
	}

	template <typename Map, typename T>
	size_t list(Map &uses, std::vector<T> &out, uint32_t now_ms, uint32_t recent_ms)
	{
		std::lock_guard<std::mutex> holder{lock};
		std::vector<std::pair<Use, T>> all;
		for (auto &u : uses)
			all.push_back({ u.second, u.first });
		const auto recent = [&](const std::pair<Use, T> &a) { return uint32_t(now_ms - a.first.last) <= recent_ms; };
		std::stable_sort(all.begin(), all.end(), [&](const std::pair<Use, T> &a, const std::pair<Use, T> &b) {
			return recent(a) != recent(b) ? recent(a) : a.first.times > b.first.times;
		});
		out.clear();
		size_t n = 0;
		for (auto &a : all)
		{
			n += recent(a);
			out.push_back(a.second);
		}
		return n;
	}
};

extern SeenShaders seen_shaders; // the running play's
}
#endif
