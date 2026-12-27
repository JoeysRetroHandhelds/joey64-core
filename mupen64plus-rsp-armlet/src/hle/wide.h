/*
 * Joey64 - wide.h: automatic geometry widescreen on arMLEt's native F3D path (development prototype, off unless N64_WIDE is set)
 *
 * After Azahar's WideScreenPolicy (src/video_core/pica/wide_screen_policy.h, e405eaba5): find the game's perspective projection by its shape and squeeze clip-space X of what it draws,
 * so the 4:3 frame holds a wider view and a 16:9 picture shows it in proportion. On the N64 the projection is the G_MTX_PROJECTION matrix the microcode keeps in DMEM; the microcode
 * multiplies it into the combined matrix (MP = MV x P) that every G_VTX uses. Squeezing column 0 of MP (the clip X output, row-vector convention) by k = 4/3 / target is exactly
 * P' = P x diag(k, 1, 1, 1): the frustum widens, the RSP's own clipping and culling work on the widened frustum, Y, Z and W are untouched.
 *
 * A projection is taken for a perspective when its W column depends on position (rows 0-2 of column 3 not zero) and columns 0, 1 and 3 are
 * orthogonal in rows 0-2; its aspect is |column 1| / |column 0| there. That is guPerspective's shape (column 3 = (0, 0, -s, 0)) and also a
 * perspective with a view matrix multiplied onto the projection stack (rotation, translation, uniform scale: many games load lookAt there),
 * since a rigid view keeps the columns' lengths and angles. Only a camera that fits its viewport is widened (wide_classify), so a widescreen
 * code (which makes the game call guPerspective at 16:9) never stacks with it, and orthographic draws (HUD, skybox, fades: no W dependence) are left alone.
 *
 * A frustum whose centre is moved up or down (F-Zero X: column 1 = Y + s x column 3) is one too, its aspect taken from the part of column 1 that
 * is at right angles to column 3: the squeeze doesn't touch Y. One moved sideways is left alone.
 *
 * Pure functions on struct f3d_mtx (no DMEM), unit-tested on the PC (tools/wide/test_wide.c).
 *
 * Copyright (C) 2026 Joey64 contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef JOEY64_ARMLET_WIDE_H
#define JOEY64_ARMLET_WIDE_H

#include <stdint.h>
#include <stdlib.h>
#include <math.h>

#include "f3d_fx.h"

#define WIDE_RATIO_TOL 0.006            /* relative, as Azahar's RATIO_TOLERANCE */

static inline int32_t wide_mtx_get(const struct f3d_mtx *m, int r, int c)
{
    return (int32_t)(((uint32_t)(uint16_t)m->i[r][c] << 16) | m->f[r][c]);
}
static inline void wide_mtx_set(struct f3d_mtx *m, int r, int c, int32_t v)
{
    m->i[r][c] = (int16_t)((uint32_t)v >> 16);
    m->f[r][c] = (uint16_t)((uint32_t)v & 0xffff);
}

#define WIDE_ORTHO_TOL 0.01             /* the normalized dot products of columns 0, 1, 3 (rows 0-2) a perspective may have */
#define WIDE_SHIFT_MAX 0.9              /* column 1 against column 3: how far a camera's centre may sit above or below the picture's (F-Zero X 0.35-0.56) */

/* 1 when p is a perspective (see the top), its aspect in *aspect */
static inline int wide_persp_aspect(const struct f3d_mtx *p, double *aspect)
{
    double c[3][3], n[3], shift = 0;
    static const int col[3] = { 0, 1, 3 };
    for (int k = 0; k < 3; k++) {
        n[k] = 0;
        for (int r = 0; r < 3; r++) {
            c[k][r] = wide_mtx_get(p, r, col[k]) / 65536.0;
            n[k] += c[k][r] * c[k][r];
        }
        n[k] = sqrt(n[k]);
        if (!(n[k] > 1e-6))
            return 0;
    }
    for (int a = 0; a < 3; a++)
        for (int b = a + 1; b < 3; b++) {
            double d = c[a][0] * c[b][0] + c[a][1] * c[b][1] + c[a][2] * c[b][2];
            if (a == 1 && b == 2) {
                shift = d / (n[1] * n[2]);              /* the picture's centre moved up or down */
                if (fabs(shift) > WIDE_SHIFT_MAX)
                    return 0;
            } else if (fabs(d) > WIDE_ORTHO_TOL * n[a] * n[b])
                return 0;
        }
    if (aspect)
        *aspect = n[1] * (fabs(shift) > WIDE_ORTHO_TOL ? sqrt(1 - shift * shift) : 1) / n[0];
    return 1;
}

static inline int wide_is_perspective(const struct f3d_mtx *p) { return wide_persp_aspect(p, 0); }

/* the aspect a perspective p was made for: |column 1| / |column 0| (rows 0-2) */
static inline double wide_aspect(const struct f3d_mtx *p)
{
    double a = 0;
    wide_persp_aspect(p, &a);
    return a;
}

/* 1 when p is a perspective made for `native` (4:3) */
static inline int wide_matches(const struct f3d_mtx *p, double native)
{
    double a;
    if (!wide_persp_aspect(p, &a))
        return 0;
    return fabs(a - native) <= WIDE_RATIO_TOL * native;
}

/* What a perspective of aspect a is in a viewport of half extents sx, sy (the microcode's scale words; 0 = not set yet). Games make their
 * camera from their own viewport (Banjo-Kazooie 1.352 in 292x216, Super Smash Bros. 1.364 in 300x220, GoldenEye 1.455 in 320x220, half
 * a split screen 2.667 in 320x120), so the camera is compared with that viewport, d = a / (sx / sy):
 *  - an aspect of 4:3 is WIDE_NORMAL whatever the viewport (512x240, 640x240, 384x224: the pixels are not square there);
 *  - d near 16:9 / 4:3: a widescreen camera drawn in a 4:3 viewport (a widescreen code, or the game's own option): WIDE_ALREADY;
 *    also an aspect of 1.70-1.85 from d 1.15 up: codes put 16:9 whatever the viewport (GoldenEye 1.773 in 320x220 is d 1.22), and
 *    one of 1.74-1.82 from d 1.02 up (Mario Tennis 1.784 in 384x224 is d 1.04; a game's own wide view, a letterbox such as 320x180,
 *    is made from its viewport: d within 0.001 of 1 in every one of the ROM set's);
 *  - d 0.74-1.29 otherwise: made for this viewport, the game's own 4:3 picture, WIDE_NORMAL. Above 1.10: PAL builds that keep the NTSC
 *    picture's shape in more lines (Mario Kart 64 1.6 in 320x240, Pilotwings 64 1.694 in 310x224), Hexen 1.63. Down to 0.75: Shadowgate 64,
 *    1.0 in 320x240.
 * A viewport of 400 or more by 300 or less, or 400 or less by 300 or more, may be a 640x240 or a 320x480 picture's (Star Wars Episode I: Racer
 * 1.357 in 612x228 and in 308x452, Top Gear Overdrive's half screens 2.667 in 580x120): d is also taken with its pixels twice as high or as
 * wide, and widescreen by either is WIDE_ALREADY.
 * Dolphin compares projection and viewport the same way (VideoCommon/VertexManagerBase.cpp). Anything else: WIDE_OTHER, left alone. */
enum wide_kind { WIDE_OTHER, WIDE_NORMAL, WIDE_ALREADY };
#define WIDE_VP_LO 0.74
#define WIDE_VP_HI 1.29
static inline int wide_d_wide(double a, double d)
{
    return (d >= 1.30 && d <= 1.37) || (a >= 1.70 && a <= 1.85 && d >= 1.15) || (a >= 1.74 && a <= 1.82 && d >= 1.02);
}
static inline int wide_d_normal(double d) { return d >= WIDE_VP_LO && d <= WIDE_VP_HI; }
static inline enum wide_kind wide_classify(double a, int sx, int sy)
{
    double d, d2;
    if (sx < 0) sx = -sx;
    if (sy < 0) sy = -sy;
    if (fabs(a - 4.0 / 3.0) <= WIDE_RATIO_TOL * 4.0 / 3.0)
        return WIDE_NORMAL;
    if (!sx || !sy)
        return WIDE_OTHER;
    d = d2 = a * sy / sx;
    if (sx >= 800 && sy <= 600)                         /* (half extents in quarter pixels: 800 = 400 pixels) */
        d2 = d * 2;
    else if (sx <= 800 && sy >= 600)
        d2 = d / 2;
    if (wide_d_wide(a, d) || wide_d_wide(a, d2))
        return WIDE_ALREADY;
    return wide_d_normal(d) || wide_d_normal(d2) ? WIDE_NORMAL : WIDE_OTHER;
}

/* How much lower the VI shows the picture than the game draws it, 1 when it doesn't: a letterbox made by the VI (Jet Force Gemini's cutscenes:
 * 236 lines, drawn by a 16:9 camera, shown in 177 of the screen's 240). A picture of about the screen's lines, in 85% of them or less. */
static inline double wide_vi_box(uint32_t v_start, uint32_t y_scale, uint32_t v_sync)
{
    const int from = (v_start >> 16) & 0x3ff, to = v_start & 0x3ff;
    const double full = (v_sync & 0x3ff) > 560 ? 288 : 240, shown = (to - from) * 0.5, q = (y_scale & 0xfff) / 1024.0;
    if (to <= from || q < 1.12 || shown > 0.85 * full || shown * q > 1.15 * full || shown * q < 0.7 * full)
        return 1;
    return 1 / q;
}
/* the VI shows something at all */
static inline int wide_vi_on(uint32_t h_start, uint32_t v_start)
{
    return (h_start & 0x3ff) > (h_start >> 16 & 0x3ff) && (v_start & 0x3ff) > (v_start >> 16 & 0x3ff);
}
/* The shape a letterbox has on a 4:3 screen, 0 when the picture has all the screen's lines (85% or more of them): Ken Griffey Jr.'s Slugfest draws its
 * stadium 600x334 with a camera of that shape and shows it in 167 of the 240 lines. */
static inline double wide_vi_shape(uint32_t h_start, uint32_t v_start, uint32_t v_sync)
{
    const int from = (v_start >> 16) & 0x3ff, to = v_start & 0x3ff, l = (h_start >> 16) & 0x3ff, r = h_start & 0x3ff;
    const double full = (v_sync & 0x3ff) > 560 ? 288 : 240, h = (to - from) * 0.5 / full, w = (r - l) / 640.0;
    if (to <= from || r <= l || h > 0.85 || h < 0.4 || w < 0.8)
        return 0;
    return 4.0 / 3.0 * w / h;
}
/* The VI's width that stands for the drawn pictures (was: the one so far, 0 none), for a refresh with a graphics task behind it. The game can go
 * over to an image of its CPU's before that refresh (Rayman 2's title after a demo): one the last task didn't draw, by the width it drew into
 * (0 not known), leaves it as it was. */
static inline uint32_t wide_task_width(uint32_t was, uint32_t width, int drawn)
{
    const uint32_t d = drawn > 0 ? (uint32_t)drawn : 0;
    return d && (was == d || was == 2 * d) && width != d && width != 2 * d ? was : width;     /* (twice: interlaced) */
}
/* the same camera with that known: one that has the letterbox's shape is the game's own 4:3 picture. A widescreen code's or option's picture has all the lines. */
static inline enum wide_kind wide_classify_box(double a, int sx, int sy, double box)
{
    const enum wide_kind k = wide_classify(a, sx, sy);
    const double d = sx ? fabs(a * box * sy / sx) : 0;
    return k == WIDE_ALREADY && box < 1 && d >= 0.9 && d <= 1.1 ? WIDE_NORMAL : k;
}

/* the squeeze for a target aspect, in 0.16 (16:9 from 4:3: 0.75 = 49152) */
static inline int32_t wide_factor_q16(double native, double target)
{
    return (int32_t)lround(65536.0 * native / target);
}

/* column 0 of mp (clip X) times k (0.16), rounded to nearest; s15.16 wraps as the microcode's stores would not, so the result is clamped */
static inline void wide_squeeze_x(struct f3d_mtx *mp, int32_t k_q16)
{
    for (int r = 0; r < 4; r++) {
        int64_t v = (int64_t)wide_mtx_get(mp, r, 0) * k_q16;
        v = (v + 32768) >> 16;
        if (v > INT32_MAX) v = INT32_MAX;
        if (v < INT32_MIN) v = INT32_MIN;
        wide_mtx_set(mp, r, 0, (int32_t)v);
    }
}

/* and back, to within one unit of the last place */
static inline void wide_unsqueeze_x(struct f3d_mtx *mp, int32_t k_q16)
{
    for (int r = 0; r < 4; r++) {
        int64_t v = (int64_t)wide_mtx_get(mp, r, 0) * 65536;
        v = (v + (v < 0 ? -k_q16 / 2 : k_q16 / 2)) / k_q16;
        if (v > INT32_MAX) v = INT32_MAX;
        if (v < INT32_MIN) v = INT32_MIN;
        wide_mtx_set(mp, r, 0, (int32_t)v);
    }
}

/* Words a game writes over the combined matrix (gSPInsertMatrix: Super Smash Bros.' shield and other effects that face the camera). They come from
 * the game's own 4:3 camera, but mp is squeezed by then: a word that holds half of a clip X entry gives that entry anew, from the product as the game
 * made it (col, kept by wide_keep_x before the squeeze). mp has the word already. 1: mp changed. */
static inline void wide_keep_x(const struct f3d_mtx *mp, int32_t col[4])
{
    for (int r = 0; r < 4; r++)
        col[r] = wide_mtx_get(mp, r, 0);
}
static inline int wide_insert_x(struct f3d_mtx *mp, int32_t col[4], unsigned off, uint32_t w, int32_t k_q16)
{
    const unsigned r = off / 8 % 4;
    int64_t v;
    if (off >= 64 || off % 8 >= 4)                      /* (columns 2 and 3) */
        return 0;
    col[r] = (int32_t)(off < 32 ? (w & 0xffff0000u) | ((uint32_t)col[r] & 0xffff) : ((uint32_t)col[r] & 0xffff0000u) | w >> 16);
    v = ((int64_t)col[r] * k_q16 + 32768) >> 16;
    wide_mtx_set(mp, (int)r, 0, (int32_t)(v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : v));
    return 1;
}

/* A 64-byte block a microcode copies from RDRAM (words as the RSP's memory holds them), for the microcodes without a native build: a camera
 * matrix of about 4:3 is squeezed in place. The viewport isn't known here, so only an aspect of 1.25-1.50 counts. 1: squeezed, 2: a 16:9 camera
 * (a widescreen code's), 0: anything else (model matrices have no perspective column, vertices don't fit the shape). */
#define WIDE_DMA_LO 1.25
#define WIDE_DMA_HI 1.50
static inline int wide_words_squeeze_in(uint32_t w[16], int32_t k_q16, double lo, double hi)
{
    struct f3d_mtx m;
    double a;
    if (!((w[1] | w[3] | w[5]) & 0xffff) && !((w[9] | w[11] | w[13]) & 0xffff))
        return 0;                                       /* (column 3 of rows 0-2 is zero: no perspective, the common case) */
    for (int i = 0; i < 8; i++) {
        m.i[i / 2][i % 2 * 2] = (int16_t)(w[i] >> 16);
        m.i[i / 2][i % 2 * 2 + 1] = (int16_t)w[i];
        m.f[i / 2][i % 2 * 2] = (uint16_t)(w[8 + i] >> 16);
        m.f[i / 2][i % 2 * 2 + 1] = (uint16_t)w[8 + i];
    }
    if (!wide_persp_aspect(&m, &a))
        return 0;
    if (a >= 1.70 && a <= 1.85 && !(a >= lo && a <= hi))
        return 2;
    if (a < lo || a > hi)
        return 0;
    wide_squeeze_x(&m, k_q16);
    for (int i = 0; i < 8; i += 2) {
        w[i] = (uint32_t)(uint16_t)m.i[i / 2][0] << 16 | (w[i] & 0xffff);
        w[8 + i] = (uint32_t)m.f[i / 2][0] << 16 | (w[8 + i] & 0xffff);
    }
    return 1;
}

static inline int wide_words_squeeze(uint32_t w[16], int32_t k_q16) { return wide_words_squeeze_in(w, k_q16, WIDE_DMA_LO, WIDE_DMA_HI); }

/* N64_WIDE: unset, empty or "0" = off; "1" = 16:9; "W:H" = that aspect (W/H > 4/3, at most 4:1). Returns the 0.16 factor, or 0 when off. */
static inline int32_t wide_parse_env(const char *e)
{
    double w, h;
    char *end;
    if (!e || !*e || (e[0] == '0' && !e[1]))
        return 0;
    if (e[0] == '1' && !e[1])
        return wide_factor_q16(4.0 / 3.0, 16.0 / 9.0);
    w = strtod(e, &end);
    if (end == e || *end != ':')
        return 0;
    h = strtod(end + 1, &end);
    if (*end || !(w > 0) || !(h > 0) || w / h <= 4.0 / 3.0 + 1e-9 || w / h > 4.0)
        return 0;
    return wide_factor_q16(4.0 / 3.0, w / h);
}

/* N64_WIDE across the microcodes (f3d.c holds the state and the counters): given the projection pj and the viewport's scale and translation, squeeze
 * the product mp when pj is the game's own camera (wide_classify). The F3DEX / F3DEX2 matrices have f3d_mtx's layout (wide_mvp_any). A
 * viewport loaded after the matrix makes the caller recompute the product. */
int wide_camera(const struct f3d_mtx *pj, int sx, int sy);      /* 1: wide_mvp squeezes a product of pj in this viewport */
enum wide_kind wide_kind_of(double a, int sx, int sy);         /* wide_classify for the game being played: its own camera (N64_WIDE_OWN) and a letterbox the VI makes (wide_vi_box) known */
extern int32_t g_wide_on;                                       /* the game has N64_WIDE on, whatever the picture being drawn has (f3d.c) */
unsigned long armlet_wide_dma_hits(void);                       /* cameras squeezed as they were loaded, since the start */
void wide_mvp(const struct f3d_mtx *pj, struct f3d_mtx *mp, int sx, int sy, int tx, int ty);
int wide_product(struct f3d_mtx *mp, int sx, int sy, int tx, int ty);   /* the same where the product is all there is */
int wide_force(struct f3d_mtx *mp, int sx, int sy, int tx, int ty);     /* and where the game put it over the microcode's (gSPForceMatrix) */
int wide_insert(struct f3d_mtx *mp, unsigned off, uint32_t w);          /* a word w was written at off of it (gSPInsertMatrix); 1: mp changed */
#define wide_mvp_any(pj, mp, sx, sy, tx, ty) do { \
        _Static_assert(sizeof(*(pj)) == sizeof(struct f3d_mtx) && sizeof(*(mp)) == sizeof(struct f3d_mtx), "matrix layout"); \
        wide_mvp((const struct f3d_mtx *)(const void *)(pj), (struct f3d_mtx *)(void *)(mp), (sx), (sy), (tx), (ty)); \
    } while (0)

/* the combiner gives the shade's colour alone, in both cycles */
static inline int wide_shade_cc(uint32_t a, uint32_t b) { return (a & 0xffffff) == 0xffffff && b == 0xfffe793cu; }
#define WIDE_SHADE_N 9                                  /* corners in use, at least: a grid, not a card */
/* n corners through c (rows of clip X Y Z W, X as in the 4:3 picture) lie at one distance and end at the picture's sides, top and bottom, or just inside or past them,
 * and the triangles right after their load (at pc; gbi 0 F3D, 1 F3DEX, 2 F3DEX2), before any other command, leave no hole between those ends */
static inline int wide_shade_grid(const double (*c)[4], const double (*v)[3], unsigned n, uint32_t (*rd)(void *t, uint32_t a), void *t, uint32_t pc, int gbi)
{
    double q[32][2];
    unsigned char tr[96][3];
    int nt = 0, nu = 0;
    uint32_t used = 0;
    if (n < WIDE_SHADE_N || n > 32)
        return 0;
    double lo[2] = { 1e9, 1e9 }, hi[2] = { -1e9, -1e9 }, w0 = 0;
    for (unsigned i = 0; i < n; i++) {
        const double w = c[3][3] + v[i][0] * c[0][3] + v[i][1] * c[1][3] + v[i][2] * c[2][3];
        if (w <= 0 || (i && fabs(w - w0) > 0.005 * w0))
            return 0;
        if (!i) w0 = w;
        for (int k = 0; k < 2; k++) {
            const double p = (c[3][k] + v[i][0] * c[0][k] + v[i][1] * c[1][k] + v[i][2] * c[2][k]) / w;
            q[i][k] = p;
            if (p < lo[k]) lo[k] = p;
            if (p > hi[k]) hi[k] = p;
        }
    }
    if (!(lo[0] <= -0.93 && lo[0] >= -1.3 && hi[0] >= 0.93 && hi[0] <= 1.3 && fabs(lo[0] + hi[0]) < 0.03 && lo[1] <= -0.93 && hi[1] >= 0.93))
        return 0;
    const uint32_t ld = rd(t, pc);
    if (ld >> 24 != (gbi == 2 ? 0x01u : 0x04u))
        return 0;
    const int v0 = gbi == 2 ? (int)(ld & 0xff) / 2 - (int)n : gbi ? (int)(ld >> 16 & 0xff) / 2 : (int)(ld >> 16 & 15);
    while (nt <= 94) {
        pc += 8;
        const uint32_t a = rd(t, pc), b = rd(t, pc + 4), op = a >> 24;
        const int two = gbi == 2 ? op == 0x06 || op == 0x07 : gbi && op == 0xb1;
        if (!two && op != (gbi == 2 ? 0x05u : 0xbfu))
            break;
        for (int j = 0; j <= two; j++, nt++)
            for (int k = 0; k < 3; k++) {
                const int x = (int)((two ? j ? b : a : gbi == 2 ? a : b) >> (16 - 8 * k) & 0xff) / (gbi ? 2 : 10) - v0;
                if (x < 0 || x >= (int)n)
                    return 0;
                tr[nt][k] = (unsigned char)x;
                nu += !(used >> x & 1); used |= 1u << x;
            }
    }
    if (nu < WIDE_SHADE_N)
        return 0;
    for (int s = 0; s < 256; s++) {                     /* (16 x 16 places) */
        const double x = lo[0] + (hi[0] - lo[0]) * (s % 16 + 0.5) / 16, y = lo[1] + (hi[1] - lo[1]) * (s / 16 + 0.5) / 16;
        int in = 0;
        for (int i = 0; i < nt && !in; i++) {
            int side = 0;
            for (int k = 0; k < 3; k++) {
                const double *f = q[tr[i][k]], *g = q[tr[i][(k + 1) % 3]], e = (g[0] - f[0]) * (y - f[1]) - (g[1] - f[1]) * (x - f[0]);
                side |= (e > 1e-6) | (e < -1e-6) << 1;
            }
            in = side == 1 || side == 2;                /* (inside, or on an edge; a triangle without an area has neither) */
        }
        if (!in)
            return 0;
    }
    return 1;
}
#endif
