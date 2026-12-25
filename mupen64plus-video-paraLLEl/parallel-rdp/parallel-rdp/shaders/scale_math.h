#ifndef SCALE_MATH_H_
#define SCALE_MATH_H_

// Joey64: the upscaling arithmetic. Default build: one factor of 1, 2, 4 or 8 given as its log2, so shifts and masks.
// SCALE_ANY (joey/any_scale.py's modules, picked in sample_bank.hpp when the factor isn't one of those): any whole
// factor, across (SCALE_X) and down (SCALE_Y) apart. The including shader defines SCALING_LOG2 and SCALING_FACTOR, or
// with SCALE_ANY the constants SCALE_X and SCALE_Y.
//   SDX / SDY  floor(v / factor), across / down, for coordinates and other small values (under 2^20)
//   SLX / SLY  the same for slopes, right to 24 bits of the result; SZX exact
//   SMX / SMY  what SDX / SDY leave over, 0 to factor - 1
//   SCALE_SUB / SCALE_PIXEL(T, c)  a coordinate's sample inside its N64 pixel, and that pixel
//   SCALE_UP  drawn above 1x; SCALE_ABOVE_1 the same, as an if on the factor
//   SCALE_LOD_NATIVE  what the LOD's direction is multiplied by for steps of whole N64 pixels
//   SCALE_STEP_X(d, n)  n samples' worth of d per N64 pixel, across
#if SCALE_ANY
const bool SCALE_NATIVE = SCALE_X * SCALE_Y == 1;
const uint SCALE_SAMPLES = uint(SCALE_X * SCALE_Y);
const int SCALE_X_BITS = SCALE_X <= 1 ? 0 : SCALE_X <= 2 ? 1 : SCALE_X <= 4 ? 2 : SCALE_X <= 8 ? 3 : 4;

int scale_floor(int v, int f) { return v >= 0 ? v / f : ~(~v / f); }
ivec2 scale_floor(ivec2 v, int f) { return ivec2(scale_floor(v.x, f), scale_floor(v.y, f)); }
ivec3 scale_floor(ivec3 v, int f) { return ivec3(scale_floor(v.xy, f), scale_floor(v.z, f)); }
ivec4 scale_floor(ivec4 v, int f) { return ivec4(scale_floor(v.xy, f), scale_floor(v.zw, f)); }
uint scale_floor(uint v, int f) { return v / uint(f); }
// Per pixel an integer division costs several times what these do. The half keeps an exact multiple from rounding below
// itself, so a small value's floor is exact.
int scale_small(int v, int f) { return f == 1 ? v : int(floor(float(v) * (1.0 / float(f)) + 0.5 / float(f))); }
uint scale_small(uint v, int f) { return f == 1 ? v : uint(float(v) * (1.0 / float(f)) + 0.5 / float(f)); }
ivec2 scale_small(ivec2 v, int f) { return f == 1 ? v : ivec2(floor(vec2(v) * (1.0 / float(f)) + 0.5 / float(f))); }
ivec3 scale_small(ivec3 v, int f) { return f == 1 ? v : ivec3(floor(vec3(v) * (1.0 / float(f)) + 0.5 / float(f))); }
ivec4 scale_small(ivec4 v, int f) { return f == 1 ? v : ivec4(floor(vec4(v) * (1.0 / float(f)) + 0.5 / float(f))); }

#if SCALE_EXACT
#define SDX(v) scale_floor(v, SCALE_X)
#define SDY(v) scale_floor(v, SCALE_Y)
#define SLX(v) scale_floor(v, SCALE_X)
#define SLY(v) scale_floor(v, SCALE_Y)
#else
#define SDX(v) scale_small(v, SCALE_X)
#define SDY(v) scale_small(v, SCALE_Y)
#define SLX(v) scale_small(v, SCALE_X)
#define SLY(v) scale_small(v, SCALE_Y)
#endif
#define SZX(v) scale_floor(v, SCALE_X)
#define SMX(v) ((v) - SDX(v) * SCALE_X)
#define SMY(v) ((v) - SDY(v) * SCALE_Y)
// Whole pixels land where they do at 1x: a truncated step times n would drift below it, a texel off in point reads.
#define SCALE_STEP_X(d, n) ((d) * SDX(n) + SLX(d) * SMX(n))
#define SCALE_SUB(T, c) T(SMX((c).x), SMY((c).y))
#define SCALE_PIXEL(T, c) T(SDX((c).x), SDY((c).y))
#define SCALE_UP (!SCALE_NATIVE)
#define SCALE_ABOVE_1 (!SCALE_NATIVE)
#define SCALE_LOD_NATIVE 16 // not a factor, so a step of 1 across isn't taken for it
#else
#define SCALE_X SCALING_FACTOR
#define SCALE_Y SCALING_FACTOR
#define SCALE_NATIVE (SCALING_LOG2 == 0)
#define SCALE_SAMPLES (1u << (2u * uint(SCALING_LOG2)))
#define SCALE_X_BITS SCALING_LOG2
#define SDX(v) ((v) >> SCALING_LOG2)
#define SDY(v) ((v) >> SCALING_LOG2)
#define SLX(v) SDX(v)
#define SLY(v) SDY(v)
#define SZX(v) SDX(v)
#define SMX(v) ((v) & (SCALING_FACTOR - 1))
#define SMY(v) ((v) & (SCALING_FACTOR - 1))
#define SCALE_STEP_X(d, n) (((d) >> SCALING_LOG2) * (n))
#define SCALE_SUB(T, c) ((c) & (SCALING_FACTOR - 1))
#define SCALE_PIXEL(T, c) ((c) >> SCALING_LOG2)
#define SCALE_UP (SCALING_LOG2 != 0)
#define SCALE_ABOVE_1 (SCALING_FACTOR > 1)
#define SCALE_LOD_NATIVE SCALING_FACTOR
#endif

#endif
