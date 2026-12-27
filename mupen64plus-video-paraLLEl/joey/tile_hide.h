// tile_hide.h (dev N64_RDP_TILE_HIDE=1): drops an (8x8 tile, triangle) shading job when a nearer triangle drawn earlier in the same
// pass already covers the whole tile, so every pixel's depth test is certain to fail and depth_blend would throw the result away.
// Kept on the CPU while the triangles are recorded: per tile a depth B no pixel is behind and D, the largest dz code stored there.
// Conservative: anything unsure (alpha test, coverage times alpha, interlace, wild edges or depths) only ever widens B.
// Joey64 is GPL-3.0-or-later.
#pragma once
#include <algorithm>
#include <cmath>
#include <vector>
#include "rdp_data_structures.hpp"

namespace RDP
{
class TileHide
{
public:
	enum { MaxDz = 7 };
	struct Drop { uint16_t tile, prim; bool check; }; // tile = ty * 128 + tx; check: holds if the stored dz are <= MaxDz
	std::vector<Drop> drops;
	// With an upscaled pass beside the native one: samples also lie between the native pixels and scanlines, so the edges are
	// followed to the end of a tile's last scanline and the depth plane to its far edge. The drops then hold in both passes.
	bool between = false;

	void reset()
	{
		drops.clear();
		live0 = 128;
		live1 = -1;
		if (++stamp == 0)
		{
			for (auto &t : tiles)
				t.stamp = 0;
			stamp = 1;
		}
	}

	void add(const TriangleSetup &t, int64_t z, int64_t dzdx, int64_t dzde, int64_t dzdy, const DerivedSetup &d,
	         uint32_t raster_flags, const DepthBlendState &b, const ScissorState &sc, unsigned fb_width, unsigned prim)
	{
		if (raster_flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT))
			return;
		const bool zc = (b.flags & DEPTH_BLEND_DEPTH_TEST_BIT) != 0, zu = (b.flags & DEPTH_BLEND_DEPTH_UPDATE_BIT) != 0;
		if (!zc && !zu)
			return;
		const int W = std::min(128, int(fb_width + 7) >> 3);
		const bool flip = (t.flags & TRIANGLE_SETUP_FLIP_BIT) != 0, off = (t.flags & TRIANGLE_SETUP_DO_OFFSET_BIT) != 0;
		const int ylo = std::max(int(t.yh), int(sc.ylo)), yhi = std::min(int(t.yl), int(sc.yhi)), bh = t.yh & ~3;
		if (yhi <= ylo)
			return;
		const bool sure = zu && !(t.flags & TRIANGLE_SETUP_INTERLACE_FIELD_BIT) &&
		                  !(raster_flags & (RASTERIZATION_ALPHA_TEST_BIT | RASTERIZATION_CVG_TIMES_ALPHA_BIT | RASTERIZATION_KEY_ENABLE_BIT)) &&
		                  (!zc || b.z_mode == ZMode::Opaque || b.z_mode == ZMode::Transparent);
		// Nothing covered yet in the rows this one touches, and it can't cover a tile itself.
		if (!sure && ((yhi - 1) >> 5 < live0 || ylo >> 5 > live1))
			return;
		if (tiles.empty())
			tiles.resize(128 * 128);
		// The depth plane: along the major edge by row, then dzdx from the edge.
		const double sx = double(dzdx), sr = double(dzde) - sx * (double(t.dxhdy) * 4 / 32768.0);
		double x0f = double(t.xh), z0 = double(z);
		if (off)
		{
			const int64_t e = dzde & ~int64_t(0x1ff), q = dzdy & ~int64_t(0x1ff);
			x0f += 3.0 * t.dxhdy;
			z0 += double(e - (e >> 2) - q + (q >> 2));
		}
		z0 -= sx * (x0f / 32768.0);
		const double slack = std::abs(sx) * ((t.flags & TRIANGLE_SETUP_SKIP_XFRAC_BIT) ? 1.02 : 0.02) + (between ? 4096 : 2048);
		const double snap_lo = std::min(0.0, sx) + std::min(0.0, double(dzdy)), snap_hi = std::max(0.0, sx) + std::max(0.0, double(dzdy));
		const int slo = int(sc.xlo >> 2), shi = int(sc.xhi + 3) >> 2, sfull = int(sc.xhi >> 2);
		const int64_t lim = int64_t(2047) << 15;
		// From a tile's corner to the nearest and farthest z in it; whole numbers from here on, 2 added for the rounding.
		const double span = between ? 8 : 7;
		const double span_lo = std::min(0.0, sx * span) + std::min(0.0, sr * span), span_hi = std::max(0.0, sx * span) + std::max(0.0, sr * span);
		const int64_t near_off = int64_t(span_lo - slack + snap_lo) - 2, full_off = int64_t(span_hi + slack) + 2;
		const int64_t far_off = int64_t(span_hi + slack + snap_hi) + 2, step = dzdx * 8;
		const int dz = d.dz, dc = d.dz_compressed;
		for (int ty = ylo >> 5; ty <= (yhi - 1) >> 5 && ty < 128; ty++)
		{
			const int a = std::max(ylo, ty * 32), e = std::min(yhi - 1, ty * 32 + 31);
			const bool rows = a == ty * 32 && e == ty * 32 + 31;
			const bool live = ty >= live0 && ty <= live1;
			if (!live && !(sure && rows))
				continue;
			const int ys[4] = { a, e, std::min(std::max(int(t.ym) - 1, a), e), std::min(std::max(int(t.ym), a), e) };
			int64_t lmin = INT64_MAX, lmax = INT64_MIN, rmin = INT64_MAX, rmax = INT64_MIN;
			if (between)
			{
				// The last subscanline is a fraction before e + 1; the minor edges meet a fraction before ym.
				const int last = e + 1;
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
			}
			else for (int y : ys)
			{
				const int64_t h = t.xh + int64_t(t.dxhdy) * (y - bh);
				const int64_t l = y < t.ym ? t.xm + int64_t(t.dxmdy) * (y - bh) : t.xl + int64_t(t.dxldy) * (y - t.ym);
				const int64_t L = flip ? h : l, R = flip ? l : h;
				lmin = std::min(lmin, L); lmax = std::max(lmax, L);
				rmin = std::min(rmin, R); rmax = std::max(rmax, R);
			}
			Tile *row = &tiles[ty * 128];
			if (std::min(lmin, rmin) < -lim || std::max(lmax, rmax) > lim)
			{
				forget_row(row, W, zu);
				continue;
			}
			const int x0 = std::max(int(lmin >> 15), std::max(slo, 0)), x1 = std::min(int(rmax >> 15), std::min(shi, W * 8) - 1);
			if (x1 < x0)
				continue;
			int f0 = 1, f1 = 0; // the tiles it covers whole
			if (sure && rows && dc < 15)
			{
				f0 = std::max((int(lmax >> 15) >> 3) + 1, (int(sc.xlo) + 31) >> 5); // a clip within a pixel leaves part of it
				f1 = std::min((int(rmin >> 15) >> 3) - 1, (std::min(sfull, int(fb_width)) >> 3) - 1);
			}
			if (!live && f1 < f0)
				continue;
			const double zr = z0 + sr * (ty * 8 - (t.yh >> 2));
			const int first = x0 >> 3;
			const double zf = zr + sx * (first * 8);
			if (!(std::abs(zf) < 1.0e15))
				forget_row(row, W, zu);
			else
			{
			int64_t c = int64_t(zf);
			for (int tx = first; tx <= x1 >> 3; tx++, c += step)
			{
				Tile &q = row[tx];
				const bool have = q.stamp == stamp, full = tx >= f0 && tx <= f1;
				if (!have && !full)
					continue;
				const int64_t mn = c + near_off, mx = c + far_off;
				const bool wild = mn <= -1000000000 || mx >= 3200000000; // past this clamp_z wraps
				if (have && zc && !wild && int(mn >> 13) - 1 > reach(q.B, dz, q.D))
				{
					drops.push_back({ uint16_t(ty * 128 + tx), uint16_t(prim), q.assumed });
					continue;
				}
				if (!zu)
					continue;
				const auto up = [&](int64_t v) { return wild ? 0x3ffff : std::min(0x3ffff, std::max(0, int((v + 8191) >> 13) + 1)); };
				if (full && !wild)
				{
					// Full coverage takes z at the pixel itself. Where it passes, z is stored; where it fails, memory is nearer.
					const int zmax = up(c + full_off);
					if (zmax < 0x3ffff && (!have || zmax <= q.B))
					{
						// Where it fails the stored dz stays too: unknown at the pass's start, so MaxDz is assumed and the
						// binning shader checks it in memory before it drops anything (tile_binning_combined.comp, TILE_HIDE).
						q.D = uint8_t(!zc ? dc : have ? std::max(int(q.D), dc) : std::max(int(MaxDz), dc));
						q.assumed = zc && (!have || q.assumed);
						q.B = zmax;
						q.stamp = stamp;
						live0 = std::min(live0, ty);
						live1 = std::max(live1, ty);
						continue;
					}
				}
				if (have)
				{
					const int zmax = up(mx);
					if (!zc)
						q.B = std::max(q.B, zmax);
					else if (b.z_mode != ZMode::Transparent)
						q.B = std::max(q.B, std::min(zmax, reach(q.B, dz, q.D)));
					q.D = uint8_t(std::max(int(q.D), dc));
					if (q.B >= 0x3ffff || q.D >= 15)
						q.stamp = 0;
				}
			}
			}
		}
	}

private:
	struct Tile { int32_t B; uint32_t stamp; uint8_t D; bool assumed; };
	std::vector<Tile> tiles;
	uint32_t stamp = 1;
	int live0 = 128, live1 = -1; // rows with a covered tile this pass

	void forget_row(Tile *row, int W, bool zu)
	{
		if (zu)
			for (int tx = 0; tx < W; tx++)
				row[tx].stamp = 0;
	}

	static int top(int m) { return (1 << (31 - __builtin_clz(unsigned(m)))) << 3; }
	// The farthest z that can still pass in a tile with bound B, D. Memory nearer than 0x38000 keeps a coarser dz.
	static int reach(int B, int dz, int D)
	{
		return std::max(B + top((1 << D) | dz), std::min(B, 0x37fff) + top(std::max(2 << D, 16) | dz));
	}
};
}
