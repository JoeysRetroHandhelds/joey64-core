// From this directory: c++ -std=c++17 auto_texture_lod_test.cpp -o lod_test
#include "../parallel-rdp/parallel-rdp/auto_texture_lod.hpp"
#include <algorithm>
#include <cassert>

using namespace RDP;

int main()
{
    AttributeSetup a = {};
    a.w = 1 << 28;
    a.dsdx = a.dtdy = 1 << 20;
    assert(balanced_footprint(a, true));
    a.dtdy *= -3;
    assert(balanced_footprint(a, true));
    a.dtdy = -4 * a.dsdx;
    assert(!balanced_footprint(a, true));
    a.t = a.w;
    a.dwdy = -3 * a.dsdx;
    assert(balanced_footprint(a, true));
    assert(!balanced_footprint(a, false));
    a.w = 0;
    assert(!balanced_footprint(a, true));
    assert(!balanced_footprint(AttributeSetup{}, false));
    a = {};
    a.dsdy = a.dtdx = 1 << 20;
    assert(balanced_footprint(a, false));
    a.dsdx = a.dtdy = a.dtdx;
    assert(!balanced_footprint(a, false));

    StaticRasterizationState state = {};
    state.flags = RASTERIZATION_TEX_LOD_ENABLE_BIT | RASTERIZATION_MULTI_CYCLE_BIT;
    state.combiner[1].alpha.mul = AlphaMul::ShadeAlpha;
    auto &c = state.combiner[0];
    c.rgb = { RGBMulAdd::Texel1, RGBMulSub::Texel0, RGBMul::LODFrac, RGBAdd::Texel0 };
    c.alpha = { AlphaAddSub::Texel1Alpha, AlphaAddSub::Texel0Alpha, AlphaMul::LODFrac, AlphaAddSub::Texel0Alpha };

    TileInfo tiles[8] = {};
    unsigned offset = 0;
    for (unsigned i = 0; i < 6; ++i)
    {
        auto &tile = tiles[i];
        const unsigned w = 32u >> i;
        tile.size.slo = tile.size.tlo = 2;
        tile.size.shi = tile.size.thi = 4 * w - 2;
        auto &m = tile.meta;
        m.mask_s = m.mask_t = 5 - i;
        m.shift_s = m.shift_t = i;
        m.stride = std::max(8u, 2 * w);
        m.offset = offset;
        offset += w * m.stride;
    }
    auto sharp = [&]() { return ordinary_mip(state, tiles, 5 << 3); };
    assert(sharp());
    assert(ordinary_mip(state, tiles, 3 << 3));
    assert(!ordinary_mip(state, tiles, 1 << 3));
    assert(!ordinary_mip(state, tiles, (5 << 3) | 4));
    for (auto flag : { RASTERIZATION_SHARPEN_LOD_ENABLE_BIT, RASTERIZATION_DETAIL_LOD_ENABLE_BIT,
                       RASTERIZATION_TLUT_BIT, RASTERIZATION_MULTI_CYCLE_BIT, RASTERIZATION_TEX_LOD_ENABLE_BIT })
    {
        state.flags ^= flag;
        assert(!sharp());
        state.flags ^= flag;
    }
    c.rgb.add = RGBAdd::Texel1;
    assert(!sharp());
    c.rgb.add = RGBAdd::Texel0;
    c.alpha.add = AlphaAddSub::Texel1Alpha;
    assert(!sharp());
    c.alpha.mul = AlphaMul::Zero;
    c.rgb.mul = RGBMul::Texel0;
    assert(sharp());
    state.combiner[1].rgb.mul = RGBMul::LODFrac;
    assert(!sharp());
    state.combiner[1].rgb.mul = RGBMul::Texel0;
    for (unsigned i = 0; i < 6; ++i)
    {
        auto &m = tiles[i].meta;
        m.shift_s++;
        assert(!sharp());
        m.shift_s--;
        m.offset += 8;
        assert(!sharp());
        m.offset -= 8;
        tiles[i].size.thi += 4;
        assert(!sharp());
        tiles[i].size.thi -= 4;
        assert(sharp());
    }

    // CI4 uses the upper half of TMEM as a palette. A different palette
    // on a smaller tile can change the image instead of just its detail.
    offset = 0;
    for (unsigned i = 0; i < 6; ++i)
    {
        auto &m = tiles[i].meta;
        m.fmt = TextureFormat::CI;
        m.size = TextureSize::Bpp4;
        m.stride = i == 0 ? 16 : 8;
        m.offset = offset;
        offset += (32u >> i) * m.stride;
    }
    assert(!sharp());
    state.flags |= RASTERIZATION_TLUT_BIT;
    assert(sharp());
    tiles[2].meta.palette = 1;
    assert(!sharp());
    tiles[2].meta.palette = 0;
    for (auto &tile : tiles)
        tile.meta.offset += 1536;
    assert(!sharp());
    for (auto &tile : tiles)
    {
        tile.meta.fmt = TextureFormat::IA;
        tile.meta.offset -= 1536;
    }
    assert(!sharp());
    state.flags &= ~RASTERIZATION_TLUT_BIT;
    assert(sharp());
    tiles[1].meta.fmt = TextureFormat::I;
    assert(!sharp());
}
