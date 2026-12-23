#ifndef JOEY64_INTERP_CADENCE_H
#define JOEY64_INTERP_CADENCE_H
#include <stdint.h>

/* Private 20->60 trial. The aggregate covers both processors. Credit at
 * most one observed extra per source, even when both extras were drawn. */
static inline uint64_t itp_observed_price(uint64_t aggregate, unsigned samples,
                                          unsigned held3, unsigned shown)
{
    if (!samples || !aggregate) return 0;
    uint64_t divisor = samples;
    if (samples == 8 && held3 == samples && shown <= 2 * samples)
        divisor += shown < samples ? shown : samples;
    return aggregate / divisor + (aggregate % divisor != 0);
}

/* Integer VI holds, 60 Hz emulation. Never interpolate across a pause or unknown clock.
 * 59.94 and 119.88 panels qualify by rounded refresh. Reserve 15% for timing jitter.
 * One extra frame can be used to sample cost at 60, but no multi-point guess at 120. */
static inline unsigned itp_count(unsigned held, unsigned target, unsigned panel,
                                 uint64_t real_ns, uint64_t gen_ns)
{
    if (!held || held > 3 || (target != 60 && target != 120) || panel < target)
        return 0;
    const unsigned wanted = held * (target / 60) - 1;
    if (!wanted) return 0;
    if (!real_ns || !gen_ns) return target == 60 ? 1 : 0;
    const uint64_t budget = held * UINT64_C(850000000) / 60;
    if (real_ns >= budget) return 0;
    const uint64_t affordable = (budget - real_ns) / gen_ns;
    return affordable < wanted ? (unsigned)affordable : wanted;
}

/* At 120 the final VI still has one spare slot before the real picture.
 * At 60 the final VI itself must carry the real picture. */
static inline int itp_spare_vi(unsigned vi, unsigned held, int doubled)
{
    return vi > 1 && held <= 3 && (vi < held || (doubled && vi == held));
}

/* No-hold slots: slot 0 is the real picture, 1..slots-1 the ones up to the next. The point (0-based) whose time has come at
 * `slot`, -1 for none yet. Never runs backwards, and stays on the last point when the next picture is late. */
static inline int itp_slot_point(unsigned slot, unsigned slots, unsigned count)
{
    unsigned i;
    if (!slots || !count || !slot)
        return -1;
    i = slot * (count + 1) / slots;
    if (i > count)
        i = count;
    return (int)i - 1;
}

static inline double itp_fraction(unsigned index, unsigned count)
{
    return index < count && count <= 5 ? (double)(index + 1) / (double)(count + 1) : 0.0;
}
#endif
