#pragma once
#include <cstdint>

// The app has the same file (app/src/main/cpp/framegen_hold.h) for its picture engine.
// Frame generation: does this game finish its pictures early enough to show generated ones before its swap (no delay),
// or does the real picture have to wait a little for them? Decided from the last 32 pictures, one step at a time:
// hold when most were on screen for two slots or more and half of them or fewer were ready early (a mix shows uneven
// motion); back once nearly all are ready early again. A stretch at the screen's rate changes nothing: with no refresh to fill, the hold delays
// nothing. 300 pictures of a mix that is mostly at the screen's rate (GoldenEye, 48 fps) end the hold: it could never see 28 early there.
struct FramegenHold {
    uint32_t slow = 0, early = 0;
    unsigned seen = 0, switches = 0, mixed = 0;
    bool hold = false;

    // One new picture of the game: how many of the screen's slots (two a refresh at 120) the one before it was up, and whether it was handed over ahead of its swap.
    // True when the choice changed.
    bool picture(unsigned slots, bool wasEarly) {
        slow = slow << 1 | (slots >= 2 && slots <= 12);
        early = early << 1 | (wasEarly ? 1u : 0u);
        if (seen < 32) ++seen;
        if (seen < 32) return false;
        const int s = __builtin_popcount(slow), e = __builtin_popcount(slow & early);
        mixed = hold && s && s < 16 ? mixed + 1 : 0;
        const bool now = hold ? e < 28 && mixed < 300 : s >= 24 && e <= 16;
        if (now == hold) return false;
        hold = now;
        mixed = 0;
        seen = 0;       // a full window before the next change
        ++switches;
        return true;
    }
    void reset() { *this = {}; }
};

// Frame generation: does it fill this game at all? Off when fewer than half of the refreshes between the game's pictures got a generated
// one, over two windows of 300 refreshes in a row (one alone may be the start, or the hold being chosen); a game it cannot fill then runs
// as without it, with no delay and no cost. Tried again after a minute, then 2, 4 and 8, and only while the game draws at a steady rate with
// refreshes to fill, so a menu does not decide for the whole game.
struct FramegenFill {
    unsigned firstWait = 3600;
    bool off = false;
    unsigned up = 0, lastReal = 0, lastMade = 0, seen = 0, slots = 0, spare = 0, made = 0, bad = 0, wait = 0, tries = 0;
    uint32_t slow = 0;

    // Every refresh of normal play: the pictures the screen takes a refresh (2 at 120), and the real and generated ones shown so far.
    // True when the choice changed.
    bool refresh(unsigned perRefresh, unsigned real, unsigned generated) {
        ++up;
        if (wait) --wait;
        if (real == lastReal) return false;
        const unsigned u = up, pics = real - lastReal, gen = generated - lastMade;
        up = 0; lastReal = real; lastMade = generated;
        slow = slow << 1 | (u >= 2 && u <= 6);
        if (seen < 32) ++seen;
        if (off) {
            if (wait || seen < 32 || __builtin_popcount(slow) < 24) return false;
            off = false;
            clear();
            return true;
        }
        if (u > 6) return false;                    // loading, or a still picture: nothing to judge
        const unsigned n = u * perRefresh;
        slots += n;
        spare += n > pics ? n - pics : 0;
        made += gen;
        if (slots < 300 * perRefresh) return false;
        if (spare * 10 >= slots) {                  // fewer than a tenth to fill: a game at the screen's rate, nothing to judge
            if (made * 2 < spare) ++bad;
            else bad = tries = 0;
        }
        slots = spare = made = 0;
        if (bad < 2) return false;
        off = true;
        wait = firstWait << (tries < 3 ? tries : 3);
        ++tries;
        clear();
        return true;
    }
    // Paused, fast-forward, slow motion: what was seen so far does not count.
    void skip(unsigned real, unsigned generated) { up = slots = spare = made = 0; lastReal = real; lastMade = generated; }
    void clear() { slots = spare = made = bad = seen = 0; slow = 0; }
};
