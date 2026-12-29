#include "../parallel-rdp/parallel-rdp/pack_start.hpp"
#include <cassert>
#include <cstdio>
int main()
{
    using RDP::pack_start_rows;
    constexpr size_t row = 16384 * 4;
    auto wide = [](size_t bytes) { return pack_start_rows(16384, 16384, 2048, bytes, true); };
    assert(wide(0) >= 18 + 36 + 72 + 144 + 288 + 576 + 1152);
    assert(wide(0) == 2304 && wide(128u << 20) == 2304);
    assert(wide(row * 2304) == 2304);
    assert(wide(row * 2304 + 1) == 4096);
    assert(wide(row * 4096) == 4096);
    assert(wide(row * (2304 + 2048)) == 2304 + 2048);
    assert(wide(row * 20000) == 16384);
    assert(pack_start_rows(8192, 16384, 4096, 0, true) == 4096);
    assert(pack_start_rows(16384, 16384, 2048, 0, false) == 2048);
    assert(pack_start_rows(16384, 2100, 2048, 0, true) == 2100);
    puts("pack_start: ok");
}
