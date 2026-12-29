#include <cstdint>
#include "../parallel-rdp/parallel-rdp/rdp_common.hpp"
#include <cassert>
#include <initializer_list>

int main()
{
    using namespace RDP;
    for (unsigned x = 1; x <= MaxUpscale; x++)
    for (unsigned y = 1; y <= MaxUpscale; y++)
    {
        Upscale scale(x | (y << 4));
        for (unsigned flags : {0u, 1u, 0x100u, 0x27e0101u})
        {
            assert(!other_blend_scale(flags, scale));
            assert(!other_blend_scale(flags | (0x11u << 9), scale));
            assert(!other_blend_scale(flags | (scale.bits() << 9), scale));
            for (unsigned shift = 1; shift <= 3; shift++)
            {
                const unsigned factor = 1u << shift;
                const bool other = factor != x || factor != y;
                assert(other_blend_scale(flags | (shift << 1), scale) == other);
                assert(other_blend_scale(flags | ((factor * 17) << 9), scale) == other);
            }
            assert(other_blend_scale(flags | (0x23u << 9), scale) == (x != 3 || y != 2));
        }
    }
}
