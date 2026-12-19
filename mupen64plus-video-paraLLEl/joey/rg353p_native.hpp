#pragma once
#include <atomic>

// The host opens this gate only for the first retro_run of an eligible launch.
// Renderer creation on later calls (including a scale change) falls back to stock.
extern std::atomic<bool> joey_rg353p_launch;
inline bool joey_rg353p_native(unsigned scale)
{
    return scale == 1 && joey_rg353p_launch.load(std::memory_order_acquire);
}
