#pragma once
// The app has the same file (app/src/main/cpp/framegen_hold.h) for its picture engine.
#include <cstdint>

// Frame generation: does this game finish its pictures early enough to show generated ones before its swap (no delay),
// or does the real picture have to wait a little for them? Decided from the last 32 pictures, one step at a time:
// hold when most were on screen for two slots or more and half of them or fewer were ready early (a mix shows uneven
// motion); back once nearly all are ready early again. A stretch at the screen's rate changes nothing: with no refresh to fill, the hold delays nothing.
struct FramegenHold {
    uint32_t slow = 0, early = 0;
    unsigned seen = 0, switches = 0;
    bool hold = false;

    // One new picture of the game: how many of the screen's slots (two a refresh at 120) the one before it was up, and whether it was handed over ahead of its swap.
    // True when the choice changed.
    bool picture(unsigned slots, bool wasEarly) {
        slow = slow << 1 | (slots >= 2 && slots <= 12);
        early = early << 1 | (wasEarly ? 1u : 0u);
        if (seen < 32) ++seen;
        if (seen < 32) return false;
        const int s = __builtin_popcount(slow), e = __builtin_popcount(slow & early);
        const bool now = hold ? e < 28 : s >= 24 && e <= 16;
        if (now == hold) return false;
        hold = now;
        seen = 0;       // a full window before the next change
        ++switches;
        return true;
    }
    void reset() { *this = {}; }
};
