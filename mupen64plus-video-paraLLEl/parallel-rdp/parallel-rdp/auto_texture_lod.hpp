#pragma once

#include "rdp_data_structures.hpp"
#include <cmath>

namespace RDP
{
// Estimate the texture footprint at the triangle setup point. A steeply
// foreshortened surface can shimmer when the long axis loses its filtering.
// The perspective Jacobian is proportional to w * d(st) - st * dw.
// Its common scale cancels, so no reciprocal or per-pixel work is needed.
inline bool balanced_footprint(const AttributeSetup &a, bool perspective)
{
	float sx = float(a.dsdx), tx = float(a.dtdx), sy = float(a.dsdy), ty = float(a.dtdy);
	if (perspective)
	{
		if (a.w <= 0)
			return false;
		// Remove the fixed-point scale before squaring the products.
		const float w = a.w / 65536.f, s = a.s / 65536.f, t = a.t / 65536.f;
		sx = sx * w - s * a.dwdx;
		tx = tx * w - t * a.dwdx;
		sy = sy * w - s * a.dwdy;
		ty = ty * w - t * a.dwdy;
	}
	// Squared Frobenius norm / absolute determinant = r + 1/r,
	// where r is the major/minor axis ratio. Keep native above about 3.2:1.
	const float area = std::abs(sx * ty - sy * tx);
	return area > 0.f && sx * sx + tx * tx + sy * sy + ty * ty <= 3.5f * area;
}

// Only bias a conventional mip pyramid. A game can use LOD as a
// distance signal, even when the two textures happen to share a format.
inline bool ordinary_mip(const StaticRasterizationState &state, const TileInfo *tiles, unsigned packed)
{
	const unsigned levels = packed >> 3, first = packed & 7;
	if (levels < 2 || first + levels > 7 ||
	    !(state.flags & RASTERIZATION_TEX_LOD_ENABLE_BIT) ||
	    !(state.flags & RASTERIZATION_MULTI_CYCLE_BIT) ||
	    (state.flags & (RASTERIZATION_SHARPEN_LOD_ENABLE_BIT | RASTERIZATION_DETAIL_LOD_ENABLE_BIT |
	                    RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT | RASTERIZATION_CONVERT_ONE_BIT)))
		return false;
	// A fraction may interpolate adjacent levels in cycle zero only.
	const auto &c = state.combiner[0];
	if (state.combiner[1].rgb.mul == RGBMul::LODFrac || state.combiner[1].alpha.mul == AlphaMul::LODFrac)
		return false;
	if (c.rgb.mul == RGBMul::LODFrac &&
	    !(c.rgb.muladd == RGBMulAdd::Texel1 && c.rgb.mulsub == RGBMulSub::Texel0 && c.rgb.add == RGBAdd::Texel0))
		return false;
	if (c.alpha.mul == AlphaMul::LODFrac &&
	    !(c.alpha.muladd == AlphaAddSub::Texel1Alpha && c.alpha.mulsub == AlphaAddSub::Texel0Alpha && c.alpha.add == AlphaAddSub::Texel0Alpha))
		return false;

	// Require at least three levels, halved masks and dimensions, matching
	// shifts and contiguous TMEM with each row padded to a 64-bit word.
	const auto &base = tiles[first].meta;
	const bool palette = (state.flags & RASTERIZATION_TLUT_BIT) != 0;
	if (palette != (base.fmt == TextureFormat::CI))
		return false;
	// Reject split-bank 32-bit layouts, YUV and unconventional size/format pairs.
	if (!((base.fmt == TextureFormat::RGBA && base.size == TextureSize::Bpp16) ||
	      ((base.fmt == TextureFormat::CI || base.fmt == TextureFormat::I) && base.size <= TextureSize::Bpp8) ||
	      (base.fmt == TextureFormat::IA && base.size <= TextureSize::Bpp16)))
		return false;
	const unsigned bits = 4u << unsigned(base.size);
	if (base.mask_s < levels || base.mask_t < levels || base.mask_s > 6 || base.mask_t > 6)
		return false;
	unsigned offset = base.offset;
	for (unsigned i = 0; i <= levels; i++)
	{
		const auto &tile = tiles[first + i];
		const auto &m = tile.meta;
		const unsigned w = 1u << (base.mask_s - i), h = 1u << (base.mask_t - i);
		if (m.fmt != base.fmt || m.size != base.size || (palette && m.palette != base.palette) ||
		    m.shift_s != i || m.shift_t != i ||
		    m.mask_s != base.mask_s - i || m.mask_t != base.mask_t - i ||
		    tile.size.shi - tile.size.slo != 4 * (w - 1) || tile.size.thi - tile.size.tlo != 4 * (h - 1) ||
		    m.offset != offset || m.stride != 8 * ((w * bits + 63) / 64))
			return false;
		offset += m.stride * h;
	}
	// A color lookup table occupies the upper half of TMEM.
	return offset <= (palette ? 2048u : 4096u);
}
}
