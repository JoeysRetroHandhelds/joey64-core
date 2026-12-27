// tile_cover.h (N64_RDP_TILE_COVER_AT=<scales>, or dev N64_RDP_TILE_COVER=8|4|2 at all; off by default): the reverse of tile_hide.h. When a later triangle of the pass
// is certain to replace colour, coverage and depth in a whole cell, everything drawn there before it in the pass is left out
// of the binning. The number is the cell's side in native pixels; at least one upscaled 8x8 tile (2 at 4x).
// Kept on the CPU while the triangles are recorded. What the depth buffer held before the pass isn't known here: a triangle
// with a depth test only counts once the binning shader has seen that all of it is farther (tile_binning_combined.comp).
// Conservative: blending with memory, alpha test, coverage times alpha, keying, interlace, coverage modes that keep or add to
// what is stored, wild edges or depths, fills and copies never cover anything.
// Joey64 is GPL-3.0-or-later.
#pragma once
#include <algorithm>
#include <cmath>
#include <vector>
#include "rdp_data_structures.hpp"

namespace RDP
{
class TileCover
{
public:
	struct Cell
	{
		uint32_t stamp;
		uint16_t sure, check; // primitives below this one go: surely, and if the depth from before the pass is all >= need
		uint16_t need;        // compressed z
		uint16_t jobs;        // primitives in the cell since the last cover, without those that neither cover nor write depth
		int32_t near_z;       // nearest z written there this pass (None: no depth written)
	};
	enum : int32_t { None = 0x7fffffff };
	unsigned log2 = 3;
	bool between = false; // as TileHide
	bool any = false;     // something to drop this pass
	uint64_t jobs = 0, sure_jobs = 0, check_jobs = 0;

	unsigned stride() const { return 1024u >> log2; }
	const Cell *cell(unsigned x, unsigned y) const
	{
		if (cells.empty())
			return nullptr;
		const Cell &c = cells[y * stride() + x];
		return c.stamp == stamp ? &c : nullptr;
	}

	void reset()
	{
		any = false;
		notes.clear();
		upto = 0;
		if (++stamp == 0)
		{
			for (auto &c : cells)
				c.stamp = 0;
			stamp = 1;
		}
	}

	static int unpack(int e)
	{
		const int x = e >> 11, m = e & 0x7ff;
		return (m << std::max(6 - x, 0)) + 0x40000 - (0x40000 >> x);
	}
	static int pack(int z)
	{
		const int inv = std::max(0x3ffff - z, 1);
		const int x = std::min(std::max(17 - (31 - __builtin_clz(unsigned(inv))), 0), 7);
		return (x << 11) + ((z >> std::max(6 - x, 0)) & 0x7ff);
	}

	// Colour and coverage don't depend on what is stored, given full coverage of the pixel.
	static bool opaque(uint32_t raster_flags, const DepthBlendState &b)
	{
		if (raster_flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT | RASTERIZATION_ALPHA_TEST_BIT |
		                    RASTERIZATION_CVG_TIMES_ALPHA_BIT | RASTERIZATION_KEY_ENABLE_BIT))
			return false;
		if (b.coverage_mode != CoverageMode::Clamp && b.coverage_mode != CoverageMode::Zap)
			return false;
		const bool two = (b.flags & DEPTH_BLEND_MULTI_CYCLE_BIT) != 0, force = (b.flags & DEPTH_BLEND_FORCE_BLEND_BIT) != 0;
		const auto reads = [](const BlendModes &m) {
			return m.blend_1a == BlendMode1A::MemoryColor || m.blend_2a == BlendMode2A::MemoryColor || m.blend_2b == BlendMode2B::MemoryAlpha;
		};
		if (two && reads(b.blend_cycles[0]))
			return false;
		// With full coverage the last cycle only blends when forced to; else it passes its first input on.
		const BlendModes &last = b.blend_cycles[two ? 1 : 0];
		return force ? !reads(last) : last.blend_1a != BlendMode1A::MemoryColor;
	}

	// While the pass is recorded a primitive is only noted; finish() works the cells out, up to the last primitive that could
	// cover a whole one. colour_fb: 16-bit or 32-bit RGBA; the other formats never have anything covered.
	void note(const TriangleSetup &t, int32_t z, int32_t dzdx, int32_t dzde, int32_t dzdy,
	          uint32_t raster_flags, const DepthBlendState &b, const ScissorState &sc, bool colour_fb, unsigned prim)
	{
		const int ylo = std::max(int(t.yh), int(sc.ylo)), yhi = std::min(int(t.yl), int(sc.yhi)), rs = 4 << log2;
		if (yhi <= ylo)
			return;
		const bool plain = (raster_flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT)) != 0;
		const bool zc = !plain && (b.flags & DEPTH_BLEND_DEPTH_TEST_BIT) != 0, zu = !plain && (b.flags & DEPTH_BLEND_DEPTH_UPDATE_BIT) != 0;
		const bool covers = ((ylo + rs - 1) & -rs) + rs <= yhi && !(t.flags & TRIANGLE_SETUP_INTERLACE_FIELD_BIT) && colour_fb &&
		                    opaque(raster_flags, b) && (!zc || b.z_mode == ZMode::Opaque || b.z_mode == ZMode::Transparent);
		if (!covers && !zu && !plain)
			return; // nothing it draws matters to what covers the cell later
		notes.push_back({ t, sc, z, dzdx, dzde, dzdy, uint16_t(prim), covers, plain, zc, zu });
		if (covers)
			upto = notes.size();
	}

	void finish(unsigned fb_width)
	{
		if (upto > 1)
			for (size_t i = 0; i < upto; i++)
				add(notes[i], fb_width);
		notes.clear();
		upto = 0;
	}

private:
	struct Note
	{
		TriangleSetup t;
		ScissorState sc;
		int32_t z, dzdx, dzde, dzdy;
		uint16_t prim;
		bool covers, plain, zc, zu;
	};
	std::vector<Note> notes;
	size_t upto = 0;

	void add(const Note &p, unsigned fb_width)
	{
		const TriangleSetup &t = p.t;
		const ScissorState &sc = p.sc;
		const int64_t z = p.z, dzdx = p.dzdx, dzde = p.dzde, dzdy = p.dzdy;
		const bool covers = p.covers, zc = p.zc, zu = p.zu;
		const unsigned prim = p.prim;
		const bool flip = (t.flags & TRIANGLE_SETUP_FLIP_BIT) != 0, off = (t.flags & TRIANGLE_SETUP_DO_OFFSET_BIT) != 0;
		const int ylo = std::max(int(t.yh), int(sc.ylo)), yhi = std::min(int(t.yl), int(sc.yhi)), bh = t.yh & ~3;
		if (cells.empty())
			cells.resize(size_t(stride()) * stride());
		const int C = 1 << log2, rl = int(log2) + 2, rs = 1 << rl, W = std::min(int(stride()), int(fb_width + C - 1) >> log2);
		const bool depth = zc || zu;
		double sx = 0, sr = 0, z0 = 0;
		int64_t near_off = 0, full_off = 0, snap_hi = 0;
		if (depth)
		{
			sx = double(dzdx);
			sr = double(dzde) - sx * (double(t.dxhdy) * 4 / 32768.0);
			double x0f = double(t.xh);
			z0 = double(z);
			if (off)
			{
				const int64_t e = dzde & ~int64_t(0x1ff), q = dzdy & ~int64_t(0x1ff);
				x0f += 3.0 * t.dxhdy;
				z0 += double(e - (e >> 2) - q + (q >> 2));
			}
			z0 -= sx * (x0f / 32768.0);
			const double slack = std::abs(sx) * ((t.flags & TRIANGLE_SETUP_SKIP_XFRAC_BIT) ? 1.02 : 0.02) + (between ? 4096 : 2048);
			const double snap_lo = std::min(0.0, sx) + std::min(0.0, double(dzdy));
			const double span = between ? C : C - 1;
			snap_hi = std::max<int64_t>(0, dzdx) + std::max<int64_t>(0, dzdy); // a partly covered pixel's sample
			near_off = int64_t(std::min(0.0, sx * span) + std::min(0.0, sr * span) - slack + snap_lo) - 2;
			full_off = int64_t(std::max(0.0, sx * span) + std::max(0.0, sr * span) + slack) + 2;
		}
		const int slo = int(sc.xlo >> 2), shi = int(sc.xhi + 3) >> 2, sfull = int(sc.xhi >> 2);
		const int64_t lim = int64_t(2047) << 15, step = dzdx * C;
		for (int ty = ylo >> rl; ty <= (yhi - 1) >> rl && ty < int(stride()); ty++)
		{
			const int a = std::max(ylo, ty * rs), e = std::min(yhi - 1, ty * rs + rs - 1), last = e + 1;
			const bool rows = a == ty * rs && last == ty * rs + rs;
			int64_t lmin = INT64_MAX, lmax = INT64_MIN, rmin = INT64_MAX, rmax = INT64_MIN;
			const auto side = [&](int64_t h, int64_t l) {
				const int64_t L = flip ? h : l, R = flip ? l : h;
				lmin = std::min(lmin, L); lmax = std::max(lmax, L);
				rmin = std::min(rmin, R); rmax = std::max(rmax, R);
			};
			const auto major = [&](int y) { return t.xh + int64_t(t.dxhdy) * (y - bh); };
			if (a < t.ym)
			{
				const int m = std::min(last, int(t.ym));
				side(major(a), t.xm + int64_t(t.dxmdy) * (a - bh));
				side(major(m), t.xm + int64_t(t.dxmdy) * (m - bh));
			}
			if (last >= t.ym)
			{
				const int m = std::max(a, int(t.ym));
				side(major(m), t.xl + int64_t(t.dxldy) * (m - t.ym));
				side(major(last), t.xl + int64_t(t.dxldy) * (last - t.ym));
			}
			Cell *row = &cells[size_t(ty) * stride()];
			const bool wild_row = std::min(lmin, rmin) < -lim || std::max(lmax, rmax) > lim ||
			                      (depth && !(std::abs(z0 + sr * (ty * C - (t.yh >> 2))) + std::abs(sx) * 1024 < 1.0e15));
			if (wild_row)
			{
				for (int tx = 0; tx < W; tx++)
				{
					Cell &q = fresh(row[tx]);
					q.jobs++;
					if (zu)
						q.near_z = -1;
				}
				continue;
			}
			// One pixel more on each side than the edges say: a cell that only might be touched counts as touched.
			const int x0 = std::max(int(lmin >> 15) - 1, std::max(slo, 0)), x1 = std::min(int(rmax >> 15) + 1, std::min(shi, W * C) - 1);
			if (x1 < x0)
				continue;
			int f0 = 1, f1 = 0;
			if (covers && rows)
			{
				f0 = std::max((int(lmax >> 15) >> int(log2)) + 1, (int(sc.xlo) + rs - 1) >> rl); // a clip within a pixel leaves part of it
				f1 = std::min((int(rmin >> 15) >> int(log2)) - 1, (std::min(sfull, int(fb_width)) >> log2) - 1);
			}
			const int first = x0 >> log2;
			int64_t c = depth ? int64_t(z0 + sr * (ty * C - (t.yh >> 2)) + sx * (first * C)) : 0;
			jobs += uint64_t((x1 >> log2) - first + 1);
			for (int tx = first; tx <= x1 >> int(log2); tx++, c += step)
			{
				Cell &q = fresh(row[tx]);
				int zmin = 0;
				bool wild = false;
				if (depth)
				{
					const int64_t mn = c + near_off, mx = c + full_off;
					wild = mn <= -1000000000 || mx + snap_hi >= 3200000000; // past this clamp_z wraps
					zmin = wild ? -1 : unpack(pack(std::min(0x3ffff, std::max(0, int(mn >> 13) - 1))));
					// The colour goes for good; the depth of what is dropped must go with it. A depth test then meets what was
					// there before the pass, even where something dropped had replaced it: only the shader can tell.
					if (tx >= f0 && tx <= f1 && !wild && (zu || q.near_z == None))
					{
						const int zmax = std::min(0x3ffff, std::max(0, int((mx + 8191) >> 13) + 1));
						if (!zc || zmax < q.near_z || q.near_z >= 0x3ffff)
						{
							// The shader reads the stored depths two pixels a word, which only holds in every row of an even width.
							if (q.jobs && (!zc || !(fb_width & 1)))
							{
								if (!zc)
								{
									q.sure = uint16_t(prim);
									sure_jobs += q.jobs;
								}
								else
								{
									int need = std::min(pack(zmax), 0x3fff);
									while (need < 0x3fff && unpack(need) <= zmax)
										need++;
									q.check = uint16_t(prim);
									q.need = uint16_t(need);
									check_jobs += q.jobs;
								}
								any = true;
							}
							if (!zc && zu)
								q.near_z = None;
							q.jobs = 0;
						}
					}
				}
				else if (tx >= f0 && tx <= f1 && q.near_z == None)
				{
					if (q.jobs)
					{
						q.sure = uint16_t(prim);
						sure_jobs += q.jobs;
						any = true;
					}
					q.jobs = 0;
				}
				q.jobs++;
				if (zu)
					q.near_z = std::min(q.near_z, zmin);
			}
		}
	}

	std::vector<Cell> cells;
	uint32_t stamp = 1;
	Cell &fresh(Cell &q)
	{
		if (q.stamp != stamp)
			q = { stamp, 0, 0, 0, 0, None };
		return q;
	}
};
}
