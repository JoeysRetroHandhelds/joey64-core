/*
 * Joey64 - wide.h: automatic geometry widescreen on arMLEt's native F3D path (development prototype, off unless N64_WIDE is set)
 *
 * After Azahar's WideScreenPolicy (src/video_core/pica/wide_screen_policy.h, e405eaba5): find the game's perspective projection by its shape and squeeze clip-space X of what it draws,
 * so the 4:3 frame holds a wider view and a 16:9 picture shows it in proportion. On the N64 the projection is the G_MTX_PROJECTION matrix the microcode keeps in DMEM; the microcode
 * multiplies it into the combined matrix (MP = MV x P) that every G_VTX uses. Squeezing column 0 of MP (the clip X output, row-vector convention) by k = 4/3 / target is exactly
 * P' = P x diag(k, 1, 1, 1): the frustum widens, the RSP's own clipping and culling work on the widened frustum, Y, Z and W are untouched.
 *
 * Only a projection of the plain guPerspective shape whose aspect is 4:3 is widened: row/column zeros exact, column 3 = (0, 0, -s, 0), and P[1][1] / P[0][0] within RATIO_TOL of 4/3.
 * So a widescreen code (which makes the game call guPerspective at 16:9) never stacks with it, and orthographic draws (HUD, skybox, fades: column 3 = (0, 0, 0, s)) are left alone.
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

/* 1 when p is a perspective projection of guPerspective's shape (any scale, either sign of the W row), with no off-axis terms */
static inline int wide_is_perspective(const struct f3d_mtx *p)
{
    int32_t m00 = wide_mtx_get(p, 0, 0), m11 = wide_mtx_get(p, 1, 1), m23 = wide_mtx_get(p, 2, 3);
    if (m00 == 0 || m11 == 0 || m23 == 0)
        return 0;
    if (wide_mtx_get(p, 0, 1) || wide_mtx_get(p, 0, 2) || wide_mtx_get(p, 0, 3))
        return 0;
    if (wide_mtx_get(p, 1, 0) || wide_mtx_get(p, 1, 2) || wide_mtx_get(p, 1, 3))
        return 0;
    if (wide_mtx_get(p, 3, 3) || wide_mtx_get(p, 3, 0) || wide_mtx_get(p, 3, 1))
        return 0;
    return 1;
}

/* the aspect a perspective p was made for: P[1][1] / P[0][0] (> 0 for a normal projection) */
static inline double wide_aspect(const struct f3d_mtx *p)
{
    return (double)wide_mtx_get(p, 1, 1) / (double)wide_mtx_get(p, 0, 0);
}

/* 1 when p is a perspective made for `native` (4:3) */
static inline int wide_matches(const struct f3d_mtx *p, double native)
{
    double a;
    if (!wide_is_perspective(p))
        return 0;
    a = wide_aspect(p);
    return fabs(a - native) <= WIDE_RATIO_TOL * native;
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

#endif
