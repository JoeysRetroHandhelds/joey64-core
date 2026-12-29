#pragma once

#include "rdp_data_structures.hpp"
#include <algorithm>

namespace RDP
{
// Only bias a conventional RGBA16 mip pyramid. A game can use LOD as a
// distance signal, even when the two textures happen to share a format.
inline bool ordinary_mip(const StaticRasterizationState &state, const TileInfo *tiles, unsigned packed)
{
	const unsigned levels = packed >> 3, first = packed & 7;
	if (levels < 2 || first + levels > 7 ||
	    !(state.flags & RASTERIZATION_TEX_LOD_ENABLE_BIT) ||
	    !(state.flags & RASTERIZATION_MULTI_CYCLE_BIT) ||
	    (state.flags & (RASTERIZATION_SHARPEN_LOD_ENABLE_BIT | RASTERIZATION_DETAIL_LOD_ENABLE_BIT |
	                    RASTERIZATION_COPY_BIT | RASTERIZATION_FILL_BIT | RASTERIZATION_TLUT_BIT | RASTERIZATION_CONVERT_ONE_BIT)))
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
	if (base.fmt != TextureFormat::RGBA || base.size != TextureSize::Bpp16 ||
	    base.mask_s < levels || base.mask_t < levels || base.mask_s > 6 || base.mask_t > 6)
		return false;
	unsigned offset = base.offset;
	for (unsigned i = 0; i <= levels; i++)
	{
		const auto &tile = tiles[first + i];
		const auto &m = tile.meta;
		const unsigned w = 1u << (base.mask_s - i), h = 1u << (base.mask_t - i);
		if (m.fmt != base.fmt || m.size != base.size || m.shift_s != i || m.shift_t != i ||
		    m.mask_s != base.mask_s - i || m.mask_t != base.mask_t - i ||
		    tile.size.shi - tile.size.slo != 4 * (w - 1) || tile.size.thi - tile.size.tlo != 4 * (h - 1) ||
		    m.offset != offset || m.stride != std::max(8u, w * 2))
			return false;
		offset += m.stride * h;
	}
	return offset <= 4096;
}
}
