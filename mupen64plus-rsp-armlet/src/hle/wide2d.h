/*
 * Joey64 - wide2d.h: N64_WIDE's 2D proportion correction shared by the F3DEX and F3DEX2 paths (CX-1220-069; development prototype,
 * off unless N64_WIDE is set). The F3D path (f3d.c) has the same rules inline and owns the state; this header gives the other
 * microcodes the same behaviour through an emitter callback:
 *  - with a 4:3 perspective widened this task or the last one, an orthographic projection waits for its first G_VTX: a batch that
 *    reaches both sides (full-screen fades) or past an edge (backgrounds) keeps the whole frame, else clip X is squeezed by k;
 *  - texture rectangles are squeezed about the colour image's centre, the step times 1/k (copy mode through 1-cycle and back);
 *  - point sampling under a squeezed matrix or in a squeezed rectangle is drawn bilinear at native 1x only (wide_soften).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef WIDE2D_H
#define WIDE2D_H

#include <stdint.h>
#include "wide.h"

/* the state, defined in f3d.c */
extern int32_t g_wide_k;
extern int g_wide2d_cur, g_wide2d_prev, g_ortho_pending, g_cc_seen, g_om_seen, g_sq2d, g_om_restore, g_wide_down;
extern uint32_t g_cc0, g_cc1, g_omh, g_oml;
struct wide2d_counts { unsigned long ortho_sq, ortho_full, rect_sq, rect_copy, rect_full, rect_marked, rect_flip, rect_nocc, rect_relin, ortho_relin; };
extern struct wide2d_counts g_w2;

unsigned joey64_rdp_upscaling(void);
#pragma weak joey64_rdp_upscaling
static inline int wide_soften(void) { return !joey64_rdp_upscaling || joey64_rdp_upscaling() < 2; }
static inline uint32_t om_h_eff(void)
{
    return (g_sq2d && wide_soften() && ((g_omh >> 12) & 3) == 0 && ((g_omh >> 20) & 3) < 2) ? (g_omh | (2u << 12)) : g_omh;
}
static inline int wide2d_on(void) { return g_wide_k > 0 && !g_wide_down && (g_wide2d_cur || g_wide2d_prev); }

/* a point-sampled squeezed rectangle at 2x and up (native-resolution rectangles: one sample per N64 pixel, at its left corner) reads
 * texel floor(S + (x - xh) * nd): squeezed to 3/4 its samples sit half a pixel right of where the 1x bilinear draw (and the 4:3 picture
 * scaled by k) puts the texels, so glyphs land up to one N64 pixel right and their last column is drawn whole (SM64's HUD digits at 2x,
 * 3 screen px right and 6 px wider on the Odin 3 Portal). S moves on by half a step, so each pixel reads at its centre, but never so far
 * that the last drawn pixel reads past the rectangle's own texels (a wrap into the tile's other edge). As the texrect words carry them:
 * xh/nxh the right edge (w0), xl/nxl the left edge (w1), in 10.2; dsdx/nd in 5.10 (copy mode already as 1-cycle), the result in S's 10.5. */
static inline int32_t wide2d_s_shift(int64_t xh, int64_t xl, int64_t dsdx, int64_t nxh, int64_t nxl, int64_t nd)
{
    int64_t last_q, room, off;
    if (nd <= 0 || dsdx <= 0 || nxh <= nxl)
        return 0;
    last_q = (((nxh + 3) >> 2) - 1) * 4 - nxl;       /* the last drawn pixel's corner from the squeezed left edge, in quarters */
    room = (((xh - xl) * dsdx - last_q * nd) >> 2) - 32;
    off = nd >> 1;
    if (off > room) off = room;
    return off > 0 ? (int32_t)(off >> 5) : 0;
}
static inline uint32_t wide2d_shift_s(uint32_t h1, int32_t sh)
{
    return sh ? ((uint32_t)(uint16_t)((int16_t)(h1 >> 16) + sh) << 16) | (h1 & 0xffff) : h1;
}

typedef int (*wide_emit_fn)(void *ctx, uint32_t w0, uint32_t w1);     /* returns 0 (HLE_OK) or nonzero */

/* the colour image's width (G_SETCIMG), the frame centre for rectangles; per microcode file */
static unsigned w2_cw __attribute__((unused)) = 320;

/* a task's start. A squeezed orthographic matrix left by the last task (F3DEX2 has no end hook: the outermost G_ENDDL hands over)
 * is no longer current: the game's own othermode goes back to the RDP at this task's first command. */
static inline void wide2d_task_begin(void)
{
    g_wide2d_prev = g_wide2d_cur;
    g_wide2d_cur = 0;
    if (g_sq2d) {
        g_sq2d = 0;
        g_om_restore = 1;
    }
}

/* after an MVP recompute (wide_mvp done): an orthographic projection is decided at its first batch */
static inline void wide2d_recompute_(int persp)
{
    if (g_wide_k <= 0)
        return;
    g_ortho_pending = 0;
    if (g_sq2d) {
        g_sq2d = 0;
        g_om_restore = 1;
    }
    if (!persp)
        g_ortho_pending = 1;
}
#define wide2d_recompute(pj) wide2d_recompute_(wide_is_perspective((const struct f3d_mtx *)(const void *)(pj)))

/* the first batch after an orthographic recompute: 1 when the product mp is to be squeezed (then g_sq2d is set); v = model x y z */
static inline int wide2d_batch_(const struct f3d_mtx *mp, const double (*v)[3], unsigned n)
{
    double mn = 1e30, mx = -1e30;
    int past = 0;
    unsigned i;
    if (!g_ortho_pending)
        return 0;
    g_ortho_pending = 0;
    if (!wide2d_on())
        return 0;
    for (i = 0; i < n; i++) {
        double cx = 0, cw = 0;
        for (int r = 0; r < 4; r++) {
            double c = r < 3 ? v[i][r] : 1.0;
            cx += c * wide_mtx_get(mp, r, 0) / 65536.0;
            cw += c * wide_mtx_get(mp, r, 3) / 65536.0;
        }
        if (cw <= 0) { past = 1; continue; }
        cx /= cw;
        if (cx < mn) mn = cx;
        if (cx > mx) mx = cx;
        if (cx < -1.001 || cx > 1.001) past = 1;
    }
    if (past || (mn < -0.9 && mx > 0.9)) {
        g_w2.ortho_full++;
        return 0;
    }
    g_w2.ortho_sq++;
    g_sq2d = 1;
    return 1;
}
#define wide2d_batch(mp, v, n) wide2d_batch_((const struct f3d_mtx *)(const void *)(mp), (v), (n))

/* after the squeeze: the RDP gets the effective othermode (point sampling drawn bilinear at 1x) */
static inline int wide2d_after_squeeze(void *ctx, wide_emit_fn emit)
{
    if (g_om_seen && om_h_eff() != g_omh) {
        if (emit(ctx, 0xe7000000u, 0) || emit(ctx, om_h_eff(), g_oml))
            return 1;
        g_w2.ortho_relin++;
    }
    return 0;
}

/* at the head of every command: the game's own othermode back after a squeezed orthographic matrix */
static inline int wide2d_before_cmd(void *ctx, wide_emit_fn emit)
{
    if (!g_om_restore)
        return 0;
    g_om_restore = 0;
    return g_om_seen && (emit(ctx, 0xe7000000u, 0) || emit(ctx, g_omh, g_oml));
}

/* at the task's end */
static inline void wide2d_task_end(void *ctx, wide_emit_fn emit)
{
    if (g_om_seen && ((g_sq2d && om_h_eff() != g_omh) || g_om_restore)) {
        emit(ctx, 0xe7000000u, 0);
        emit(ctx, g_omh, g_oml);
    }
    g_sq2d = g_om_restore = 0;
}

/* an RDP command passed through (not a rectangle): tracking; returns the first word to send */
static inline uint32_t wide2d_rdp(uint32_t w0, uint32_t w1)
{
    unsigned op = w0 >> 24;
    if (g_wide_k <= 0)
        return w0;
    if (op == 0xff)
        w2_cw = (w0 & 0xfff) + 1;
    else if (op == 0xef) {
        g_omh = w0; g_oml = w1; g_om_seen = 1;
        return om_h_eff();
    } else if (op == 0xfc) {
        g_cc0 = w0; g_cc1 = w1; g_cc_seen = 1;
    }
    return w0;
}

/* the othermode pair the microcode sends (G_SETOTHERMODE_H / _L): tracking; returns the first word to send */
static inline uint32_t wide2d_om(uint32_t omh, uint32_t oml)
{
    if (g_wide_k <= 0)
        return omh;
    g_omh = omh; g_oml = oml; g_om_seen = 1;
    return om_h_eff();
}

/* a texture rectangle (w0 w1: G_TEXRECT / FLIP, h1: s t, h2: dsdx dtdy) while wide2d_on(): squeezed about the frame centre, or as it
 * is (flipped, marked by a code's hook, fill mode, 90% of the frame wide, copy mode without a known combiner). dm_omh / dm_oml: the
 * microcode's othermode copy, used until a mode has been seen going to the RDP. Same rules as f3d.c's wide_rect. */
static inline int wide2d_rect(void *ctx, wide_emit_fn emit, uint32_t w0, uint32_t w1, uint32_t h1, uint32_t h2, uint32_t dm_omh, uint32_t dm_oml)
{
    unsigned xh = (w0 >> 12) & 0xfff, yh = w0 & 0xfff, xl = (w1 >> 12) & 0xfff;
    uint32_t omh = g_om_seen ? g_omh : dm_omh, oml = g_om_seen ? g_oml : dm_oml;
    int copy = ((omh >> 20) & 3) == 2, fill = ((omh >> 20) & 3) == 3;
    int32_t dsdx = (int16_t)(h2 >> 16), c = (int32_t)w2_cw * 2;          /* the centre in 10.2 */
    if ((w0 >> 24) == 0xe5) { g_w2.rect_flip++; goto as_is; }
    if (w1 & 0x80000000u) { g_w2.rect_marked++; goto as_is; }
    if (fill || (int)(xh - xl) >= (int)w2_cw * 4 * 9 / 10) { g_w2.rect_full++; goto as_is; }
    if (copy && !g_cc_seen) { g_w2.rect_nocc++; goto as_is; }
    if (copy) {
        xh += 4;                                        /* copy mode's lower-right edge is inclusive, 1-cycle's is not */
        yh += 4;
        dsdx /= 4;                                      /* copy mode's 4.0 = one texel a pixel = 1-cycle's 1.0 */
    }
    {
        int64_t nxl = c + ((int64_t)((int32_t)xl - c) * g_wide_k >> 16), nxh = c + ((int64_t)((int32_t)xh - c) * g_wide_k >> 16);
        int64_t nd = ((int64_t)dsdx << 16) / g_wide_k;
        int relin = !copy && ((omh >> 12) & 3) != 2 && wide_soften();
        uint32_t nw0, nw1, nh2;
        if (nxl < 0) nxl = 0;
        if (nxh > 0xfff) nxh = 0xfff;
        if (nd > 32767) nd = 32767;
        if (nd < -32768) nd = -32768;
        nw0 = (w0 & 0xff000000u) | ((uint32_t)nxh << 12) | (yh & 0xfff);
        nw1 = (w1 & 0xff000fffu) | ((uint32_t)nxl << 12);
        nh2 = ((uint32_t)(uint16_t)nd << 16) | (h2 & 0xffff);
        if (!wide_soften() && (copy || ((omh >> 12) & 3) == 0))
            h1 = wide2d_shift_s(h1, wide2d_s_shift((int32_t)xh, (int32_t)xl, dsdx, nxh, nxl, nd));
        if (copy) {
            uint32_t h = (omh & ~((3u << 20) | (3u << 12) | (1u << 19))) | (wide_soften() ? (2u << 12) : 0);
            if (emit(ctx, 0xe7000000u, 0) || emit(ctx, h, 0x00504240u) || emit(ctx, 0xfcffffffu, 0xfffcf279u))
                return 1;
        } else if (relin) {
            if (emit(ctx, 0xe7000000u, 0) || emit(ctx, (omh & ~(3u << 12)) | (2u << 12), oml))
                return 1;
        }
        if (emit(ctx, nw0, nw1) || emit(ctx, h1, nh2))
            return 1;
        if (g_om_seen)
            omh = om_h_eff();
        if (copy && (emit(ctx, 0xe7000000u, 0) || emit(ctx, omh, oml) || emit(ctx, g_cc0, g_cc1)))
            return 1;
        if (relin && (emit(ctx, 0xe7000000u, 0) || emit(ctx, omh, oml)))
            return 1;
        if (relin) g_w2.rect_relin++;
        g_w2.rect_sq++;
        if (copy) g_w2.rect_copy++;
        return 0;
    }
as_is:
    return emit(ctx, w0, w1) || emit(ctx, h1, h2);
}

#endif
