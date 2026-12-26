#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace RDP
{
// One sample per five seconds. The command thread, timeline worker and device
// recycle thread can cross a sample boundary. Never drain or wait for a sample.
// Each delta belongs to exactly one window, including delayed GPU timestamps.
struct DrawWindow
{
	enum Field
	{
		SyncFull, Signal, FlushAll, PrimitivesFull, StateFull, SpansFull, TilesFull,
		Framebuffer, Texture, Idle, Other,
		Primitives, TileBound, Native, Upscaled, Grid, NativeNs, UpscaledNs, Timed,
		Waits, ReadBytes, SlotWaits, SlotWaitNs, Count
	};

	struct Sample
	{
		uint64_t value[Count];
		uint64_t operator[](Field field) const { return value[field]; }

		void format(char *out, size_t size, unsigned ms, unsigned vi, unsigned pictures,
		            unsigned triangles, unsigned smart) const
		{
			auto u = [&](Field f) { return static_cast<unsigned long long>(value[f]); };
			std::snprintf(out, size,
			              "RDP work %ums vi=%u scanned=%u end(sync/signal/all/prim/state/span/tile/fb/tex/idle/other)="
			              "%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu "
			              "draw(1x/up)=%llu/%llu gpu_us(1x/up)=%llu/%llu timed=%llu tri=%u prim=%llu "
			              "grid=%llu tileBound=%llu pending=%llu smart=%u readB=%llu slotwait(n/us)=%llu/%llu",
			              ms, vi, pictures, u(SyncFull), u(Signal), u(FlushAll), u(PrimitivesFull),
			              u(StateFull), u(SpansFull), u(TilesFull), u(Framebuffer), u(Texture), u(Idle), u(Other),
			              u(Native), u(Upscaled), u(NativeNs) / 1000, u(UpscaledNs) / 1000, u(Timed),
			              triangles, u(Primitives), u(Grid), u(TileBound), u(Waits), smart, u(ReadBytes), u(SlotWaits), u(SlotWaitNs) / 1000);
		}
	};

	void add(Field f, uint64_t n = 1) { counts[f].fetch_add(n, std::memory_order_relaxed); }

	// Logical passes, counted once even when the renderer draws both scales.
	// The grid is the actual binning dispatch area. The conservative tile list
	// bound is not a GPU occupancy counter. No new GPU queries or buffer reads.
	void end(int tag, bool sync, unsigned primitives, unsigned bound)
	{
		static constexpr Field tags[] = {
			Other, Signal, FlushAll, Other, Other, Framebuffer, Framebuffer,
			PrimitivesFull, StateFull, SpansFull, TilesFull, Idle, Texture, Texture, Texture
		};
		add(sync ? SyncFull : (unsigned(tag) < sizeof(tags) / sizeof(tags[0]) ? tags[tag] : Other));
		add(Primitives, primitives);
		add(TileBound, bound);
	}

	Sample take()
	{
		Sample s;
		for (unsigned i = 0; i < Count; ++i)
			s.value[i] = counts[i].exchange(0, std::memory_order_relaxed);
		return s;
	}

private:
	std::atomic<uint64_t> counts[Count]{};
};

inline DrawWindow &draw_window()
{
	static DrawWindow counters{};
	return counters;
}
}
