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
// Off too when the game itself falls behind (paced): on a weak GPU the generated pictures took so long that Cruis'n USA ran at a third of its
// speed, every refresh filled. A new try there costs seconds of slow motion, so there is one, after eight minutes and only at full speed.
// At 120 it goes down to 60 first, for the rest of the play, and sooner than it goes off: that costs little if it was wrong.
struct FramegenFill {
    enum Why : unsigned { None, Waits, Behind, Unfilled };
    bool two = false;           // set by the host: two pictures a refresh now
    unsigned down = None;       // why 120 became 60 in this play
    void to60(Why why) { down = why; two = false; tries = 0; clear(); }
    unsigned firstWait = 3600;
    bool off = false;
    unsigned up = 0, lastReal = 0, lastMade = 0, seen = 0, slots = 0, spare = 0, made = 0, bad = 0, wait = 0, tries = 0;
    uint32_t slow = 0;
    bool behind = false, atSpeed = false;       // off because the game fell behind; the last stretch while off ran at full speed
    unsigned frames = 0, late = 0, behinds = 0;
    int64_t from = 0, last = 0;

    // Every frame of normal play, at its time: 120 frames (or 3 s of them, 2.2 at 120) that took over 30% longer than the game's rate, three times in a row, are too
    // slow; over 8% longer, six times; over 2.5%, which is still sound that breaks up, twelve. 120 at full speed take one of the twelve steps back.
    // With two pictures a refresh eight steps are enough. A gap over 250 ms (loading, a compile) starts the stretch over. True when it turned off or went to 60.
    bool paced(int64_t now, double hz) {
        if (!last || now - last > 250000000 || hz < 1) { from = last = now; frames = 0; return false; }
        last = now;
        if (++frames < 120 && (frames < 30 || now - from < (two ? 2200000000ll : 3000000000ll))) return false;
        const double took = double(now - from) * hz / (1e9 * frames);
        const bool tooSlow = took > 1.025;
        from = now; frames = 0;
        atSpeed = !tooSlow;
        if (off) late = 0;
        else if (tooSlow) late += took > 1.3 ? 4 : took > 1.08 ? 2 : 1;
        else if (late) --late;
        if (late < (two ? 8u : 12u)) return false;
        if (two) { to60(Behind); return true; }
        off = behind = true;
        atSpeed = false;
        wait = firstWait * 8;
        ++behinds;
        clear();
        return true;
    }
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
            if (wait || seen < 32 || __builtin_popcount(slow) < 24 || (behind && (behinds > 1 || !atSpeed))) return false;
            off = behind = false;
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
        if (two) { to60(Unfilled); return true; }
        off = true;
        wait = firstWait << (tries < 3 ? tries : 3);
        ++tries;
        clear();
        return true;
    }
    // Paused, fast-forward, slow motion: what was seen so far does not count.
    void skip(unsigned real, unsigned generated) { up = slots = spare = made = frames = late = 0; last = 0; lastReal = real; lastMade = generated; }
    void clear() { slots = spare = made = bad = seen = frames = late = 0; slow = 0; last = 0; }
};
