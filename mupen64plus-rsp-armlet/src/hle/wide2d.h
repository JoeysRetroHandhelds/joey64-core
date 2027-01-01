/*
 * Joey64 - wide2d.h: N64_WIDE's 2D proportion correction shared by the F3DEX and F3DEX2 paths (CX-1220-069; development prototype,
 * off unless N64_WIDE is set). The F3D path (f3d.c) has the same rules inline and owns the state; this header gives the other
 * microcodes the same behaviour through an emitter callback:
 *  - once a 4:3 perspective has been widened, an orthographic projection waits for its first G_VTX: a batch that
 *    reaches both sides (full-screen fades) or past an edge (backgrounds) keeps the whole frame, else clip X is squeezed by k;
 *  - texture rectangles are squeezed about the colour image's centre, the step times 1/k (copy mode through 1-cycle and back);
 *  - point sampling under a squeezed matrix or in a squeezed rectangle is drawn bilinear at native 1x only (wide_soften; upscaled, WIDE2D_FINE);
 *  - one layout: what reaches the picture's edge stays there, everything else moves with the squeeze about the picture's centre, so
 *    parts drawn in different ways keep their places against each other. That covers fill rectangles, scissors and small viewports too;
 *  - left alone: images drawn into something other than the picture (shadows, read-backs), copies of the picture itself, and rectangles
 *    that tile a whole picture between them (backgrounds, a frozen frame behind a pause menu).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef WIDE2D_H
#define WIDE2D_H

#include <stdint.h>
#include <string.h>
#include "wide.h"

/* the state, defined in f3d.c */
extern int32_t g_wide_k;
extern int g_ws_img, g_ws_img_new;      /* the widest image a task draws into (f3d.c) */
extern int g_wide2d_cur, g_ortho_pending, g_cc_seen, g_om_seen, g_sq2d, g_om_restore, g_wide_down;
extern uint32_t g_cc0, g_cc1, g_omh, g_oml;
struct wide2d_counts { unsigned long ortho_sq, ortho_full, rect_sq, rect_copy, rect_full, rect_marked, rect_flip, rect_nocc, rect_relin, rect_ink, ortho_relin, rect_off, rect_layer, rect_frame, rect_side, fill_sq, fill_kept, scissor_sq, vp_moved, cover3d, edge, tri_ink; };
extern struct wide2d_counts g_w2;

unsigned joey64_rdp_upscaling(void);
#pragma weak joey64_rdp_upscaling
unsigned joey64_rdp_upscaling_down(void);              /* (more than across at 2.5x and 3.5x: 2 by 3, 3 by 4) */
#pragma weak joey64_rdp_upscaling_down
int joey64_rdp_pack(void);                              /* a texture pack is loaded */
#pragma weak joey64_rdp_pack
static inline int wide_soften(void) { return !joey64_rdp_upscaling || joey64_rdp_upscaling() < 2; }
static inline uint32_t om_h_eff(void)
{
    return (g_sq2d && wide_soften() && ((g_omh >> 12) & 3) == 0 && ((g_omh >> 20) & 3) < 2) ? (g_omh | (2u << 12)) : g_omh;
}
/* From the first frame on, with or without a camera so far: the picture is shown at 16:9 either way, and a screen has to look the same when a
 * save state brings it up as when it was played to (nothing of this is in a state: Mario Kart 64's player select). */
static inline int wide2d_on(void) { return g_wide_k > 0 && !g_wide_down; }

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

/* a squeezed rectangle that starts inside a pixel: that pixel's S lies before the rectangle's own texels (a wrap into the tile's other
 * edge: a line beside Paper Mario's icons). It starts at the next whole one, S moved on with it; a piece on its left covers the pixel.
 * span: the texels it covers (quarters x 5.10) where it is drawn bilinear, so the last pixel, when there is room,
 * doesn't blend with the texel after them. */
static inline uint32_t wide2d_whole_px(uint32_t h1, int64_t *nxl, int64_t nxh, int64_t nd, int64_t span)
{
    int64_t up = (*nxl + 3) & ~(int64_t)3, s = (up - *nxl) * nd, over;
    if (up >= nxh)                                      /* (all of it in one pixel) */
        return h1;
    if (span && nd > 0) {
        over = (((nxh + 3) >> 2) - 1) * 4 - *nxl;
        over = over * nd - (span - 4096);
        if (over > 0) s -= over < s ? over : s;
    }
    *nxl = up;
    return wide2d_shift_s(h1, (int32_t)(s / 128));
}

/* Upscaled, texture rectangles are still sampled once per N64 pixel (the native-tex-rect option), so point sampling loses a texel in four
 * of a squeezed one. Those carry this bit of the second word, which the RDP ignores: rdp_device.cpp samples them once per upscaled pixel,
 * at its centre. Such a rectangle starts at a whole upscaled pixel, S moved on with it, and its last centre stays in its own texels.
 * span: the texels it covers (quarters x 5.10). u: the upscaled pixels in an N64 one, across (4 for 4 and 8). It starts and ends at multiples of
 * wide2d_unit quarters. Where those are more than one upscaled pixel (3x, 5x, 6x, 7x, 9x) its step is made to fit: its texels fill exactly
 * the pixels it has. */
#define WIDE2D_FINE 0x40000000u
static inline int wide2d_up(void) { const int u = (int)joey64_rdp_upscaling(); return u > 4 && !(u & 3) ? 4 : u; }
static inline int wide2d_down(void) { return joey64_rdp_upscaling_down ? (int)joey64_rdp_upscaling_down() : (int)joey64_rdp_upscaling(); }
static inline int wide2d_unit(int u) { return u & 1 ? 4 : u == 4 ? 1 : 2; }
static inline uint32_t wide2d_fine_px(uint32_t h1, int64_t *nxl, int64_t nxh, int64_t *ndp, int64_t span, int u)
{
    const int q = wide2d_unit(u);
    const int64_t nd = *ndp, up = (*nxl + q - 1) & ~(int64_t)(q - 1), end = (nxh + q - 1) & ~(int64_t)(q - 1);
    int64_t s = (up - *nxl) * nd, over;
    if (nd <= 0 || up >= nxh)
        return h1;
    if (q * u != 4) {
        if (span / (end - up) <= 0x7fff) *ndp = span / (end - up);
        *nxl = up;
        return h1;
    }
    over = ((end - *nxl) * 2 * u - 4) * nd / (2 * u) - (span - 128);
    if (over > 0) s -= over < s + 2 * nd / u ? over : s + 2 * nd / u;
    *nxl = up;
    return wide2d_shift_s(h1, (int32_t)(s / 128));
}

/* Its last upscaled row stays in the texel row its last N64 one shows: a rectangle a quarter of a row down whose T starts a quarter of a texel up
 * showed the row past it (Wipeout 64's energy meter: a dashed line below it). Not when the first row would then show the one before its first.
 * An image stored upside down (T goes up a texel a row): from the end of its first texel row, or each upscaled row showed the next one and the
 * last the row past the image (Rush 2's menu panels: thin dashed lines beside and between them) */
static inline uint32_t wide2d_fine_t(uint32_t h1, int yl, int yh, int dt)
{
    const int u = wide2d_down(), y0 = yl >> 2, t = (int16_t)h1;
    if (dt == -1024 && u > 1)
        return (h1 & 0xffff0000u) | (uint16_t)(t | 31);
    const int last = t + (int)((int64_t)(2 * ((yh * u + 3) / 4 - y0 * u) - 1) * dt / (64 * u)), own = ((t + ((yh - 1) / 4 - y0) * dt / 32) | 31), over = last - own;
    return dt > 0 && yh > yl && over > 0 && over <= dt / (64 * u) + 1 && t + dt / (64 * u) - over >= (t & ~31) ? (h1 & 0xffff0000u) | (uint16_t)(t - over) : h1;
}
/* The same for a filtered one with more texels than pixels. Its first and last upscaled pixels, both ways, read what the first and the last N64
 * pixel read at 4:3, so nothing beside it in its texture shows. The renderer moves S and T back by (u - 1) / 2u of a step (u: across for S, down for T) (a filtered texel's
 * centre is at its whole S), which is put back here. range: S from the first N64 pixel to the last (5.10). h: its height (10.2) */
static inline uint32_t wide2d_small_px(uint32_t h1, int64_t *nxl, int64_t nxh, int64_t *ndp, int *dtp, int64_t range, int h)
{
    const int u = (int)joey64_rdp_upscaling(), v = wide2d_down(), q = wide2d_unit(wide2d_up());
    const int64_t up = (*nxl + q - 1) & ~(int64_t)(q - 1), end = (nxh + q - 1) & ~(int64_t)(q - 1), n = (end - up) * u / 4, m = ((int64_t)h * v + 3) / 4;
    int64_t t;
    if (up >= nxh || n < 2 || m < 2)
        return h1;
    *nxl = up;
    if (range * u / (n - 1) <= 0x7fff) *ndp = range * u / (n - 1);
    t = (int64_t)((h + 3) / 4 - 1) * *dtp * v / (m - 1);
    if (t > 0 && t <= 0x7fff) *dtp = (int)t;
    t = (int16_t)h1 + (int64_t)*dtp * (v - 1) / (64 * v);
    return (wide2d_shift_s(h1, (int32_t)(*ndp * (u - 1) / (64 * u))) & 0xffff0000u) | (uint16_t)(t > 32767 ? 32767 : t);
}

typedef int (*wide_emit_fn)(void *ctx, uint32_t w0, uint32_t w1);     /* returns 0 (HLE_OK) or nonzero */

/* Where the picture is. The colour image is not always the picture (a 64x64 shadow, an 8x8 read-back) and not always as wide as it
 * (Mario Tennis shows 304 of its 384 columns): the picture's image is the widest one of this task and the last, and the picture in it is
 * what the scissors used there cover. Positions in 10.2, as the RDP's. */
/* A run of 2D read ahead in the display list: its pieces (10.2) in drawing order, and which rectangles or matrices (id) are background. */
#define W2_PIECES 2048
/* WIDE_TRACE (dev, never in a build for players): what the rule sees and does, two tasks of every 40, to the log */
#ifdef WIDE_TRACE
extern int g_wide_tr;
void wide_trace(const char *f, ...);
#define WIDE_TR(...) do { if (g_wide_tr % 40 >= 38) wide_trace(__VA_ARGS__); } while (0)
#else
#define WIDE_TR(...) ((void)0)
#endif
struct wide2d_piece { int16_t l, t, r, b; uint16_t id; };
struct wide2d_run {
    int i, n, np;                       /* the next id, how many, how many pieces */
    uint8_t keep[W2_PIECES / 8];
    uint32_t at[W2_PIECES];             /* where each matrix's first G_VTX is */
    int col[3];                         /* wide2d_column's last answer: the column's sides (right 0: none yet), and whether it is one */
    struct wide2d_piece p[W2_PIECES];
};
struct wide2d_state {
    int cw;                             /* the colour image's width, 0 before the first G_SETCIMG */
    uint32_t ca, world;                 /* its address; the image the last camera's view was drawn into, in an earlier task (0: none) */
    uint32_t za; int zs[2];             /* the depth image (bit 31: set), and the corner of it last drawn into as scratch memory: right, bottom */
    int fw[2];                          /* the widest colour image a picture can have: this task, the last one */
    int win[2][4];                      /* the scissors drawn under in it, their union: left, top, right, bottom (right 0: none) */
    int bar[2][2];                      /* the game's own bars at the sides (fills as high as the picture): the left one's right edge, the right one's left edge (0: none), this task and the last */
    uint32_t sc0, sc1, se0, se1;        /* the game's scissor, and the one the RDP has */
    int have_sc;
    int sc_out, sc_l, sc_r;            /* the scissor as the game set it goes past the picture on a side: that far (wide2d_outside) */
    int sc_as;                         /* the scissor is in the wide picture's own coordinates: marked by a code (bit 31 of its second word) */
    int past;                           /* there was such a scissor: the code lets rectangles begin left of the picture too (from 0xc00 on: 12-bit two's complement) */
    struct { uint32_t at; float x0, x1, y0, y1, w, q[4][2]; int age, pair; } pn[2];  /* the last panel of a sky (wide2d_panel), in many vertices and in 4; pair: tasks left in which two of it count as side by side */
    int sm[4], bx[4];                   /* this task's last squeezed scissor clear of both sides, and its last squeezed box of a fill (right 0: none) */
    uint32_t bdo;                       /* the othermode bd was drawn with */
    int lr[4];                          /* this task's last squeezed rectangle over the picture's middle column (right 0: none) */
    int ln, lny; uint32_t lna;          /* this task's lines drawn from side to side, each a rectangle, into one image; the last one's top, the image: a picture drawn again line by line */
    int lt[3];                          /* this task's last letter of two triangles that went out by column: its size and top (0: none) */
    uint32_t lto;                       /* the othermode it was drawn with */
    int sky[3];                         /* the last thin line behind the 3D: its sides and bottom */
    int bd[2];                          /* the last band filled from side to side: its top and bottom */
    int vw[4], scr;                     /* the viewport as loaded: its sides (right 0: not seen in this task); it is scratch memory (wide2d_scratch) */
    uint32_t fx;                        /* the picture an effect in that corner is mixed with (wide2d_mix; 0: none) */
    int vp_sx, vp_tx;                   /* the viewport's scale and translation, x (the last product's) */
    uint32_t ti_w0;                     /* the last G_SETTIMG's first word */
    uint32_t ti_w1, tl_a;               /* its address; the last palette loaded: its address, entries, and whether it is keyed (-1: not looked at yet) */
    int tl_n, tl_key;
    uint32_t td[8][2], tz[8], ld[5];    /* tiles (G_SETTILE), their upper left corners, and the last load: G_LOADBLOCK / TILE, its G_SETTIMG, its tile (N64_WIDE_INK) */
    int vp_sy, vp_ty;
    int psq;                            /* the last product was a camera's, and squeezed */
    uint32_t cov;                       /* of the batch that comes: the 4 vertices of a sky that go back to the picture's sides (wide2d_cover4) */
    int32_t bk;                         /* what the first batch's matrix is to be multiplied by (wide2d_batch) */
    int mask;                           /* the current orthographic matrix's triangles are a mask over the whole picture with a hole in it (wide2d_is_mask) */
    struct {
        int n, dx, marker, left, cover, hearts, buttons, map, ammo, anchor, split;
        struct wide2d_piece bounds, next[10];
    } hud;
    int eb[4], edx;                     /* N64_WIDE_EDGE: the item at the picture's side, and how far it moves (0: none yet) */
    int bdl, bdr, bdw;                  /* the picture's sides while a painted board was last shown whole, and the image's width (0: not seen) */
    int mv_n, mv_keep;                  /* wide2d_modxy: corners left of the run read ahead, and whether it stays as it is */
    int pz;                             /* the primitive's depth + 1 (0: not set yet) */
    struct wide2d_run rr, fr;           /* what was read ahead: rectangles, flat (orthographic) triangles by matrix */
};
extern struct wide2d_state g_w2s;
extern int g_wide_bd;                   /* a painted board is shown (wide_board.h) */
/* N64_WIDE_HUD selects an optional layout. Zero leaves all positions alone. */
enum wide_hud_profile {
    W2_HUD_CENTER, W2_HUD_MARIO, W2_HUD_KART, W2_HUD_OCARINA, W2_HUD_GOLDENEYE,
    W2_HUD_BANJO, W2_HUD_DIDDY, W2_HUD_AEROGAUGE, W2_HUD_SMASH
};
extern int g_wide_hud;
extern int g_wide_edge;                 /* N64_WIDE_EDGE=1 or 2, set for a game: wide2d_edge */
extern int g_wide_panel;                /* N64_WIDE_PANEL=1, set for a game (wide_jit.h) */
extern int g_wide_bar;                  /* N64_WIDE_BAR=1, set for a game: a low band from side to side is its status bar and moves as one item with what is on it (Goemon); 2: so does a frame drawn in low strips over the 3D (Excitebike 64) */
extern int g_wide_ink;                  /* N64_WIDE_INK: letters drawn column by column at native 1x (wide2d_ink): 1 every one (set for a game), 2 (unset) those with strokes one pixel wide, 0 none; 3: as 2, and digits up to 4 pixels wide keep their width at any scale; 4/5: as 1/2 with small label spacing */
extern int g_wide_tiny;
extern int g_wide_park;                 /* N64_WIDE_PARK=1, set for a game: a 2D item that waits wholly beside the 4:3 picture stays out of sight (Body Harvest's empty gauge) */
extern int g_wide_wall;                 /* N64_WIDE_WALL=1, set for a game: what is hung on a background behind the scene belongs to it (Fighters Destiny: wide2d_wall) */
extern int g_wide_vt;                   /* added to the viewport's x translation as the vertex code reads it (a small viewport moved with the squeeze) */

#define W2_FW_MIN 256
#define W2_FW_MAX 640
static inline int wide2d_fw(void) { return g_w2s.fw[0] > g_w2s.fw[1] ? g_w2s.fw[0] : g_w2s.fw[1]; }
/* drawing into something other than the picture */
static inline int wide2d_offscreen(void) { return g_w2s.scr || (g_w2s.cw && (g_w2s.cw * 10 < wide2d_fw() * 9 || g_w2s.cw > W2_FW_MAX)); }
struct wide2d_win { int l, t, r, b, c; };
static inline struct wide2d_win wide2d_window(void)
{
    int cw = (g_w2s.cw && !wide2d_offscreen() ? g_w2s.cw : wide2d_fw() ? wide2d_fw() : 320) * 4;
    struct wide2d_win w = { 0, 0, 0, 0, 0 };
    for (int i = 0; i < 2; i++) {
        const int *u = g_w2s.win[i];
        if (!u[2])
            continue;
        if (!w.r) { w.l = u[0]; w.t = u[1]; w.r = u[2]; w.b = u[3]; continue; }
        if (u[0] < w.l) w.l = u[0];
        if (u[1] < w.t) w.t = u[1];
        if (u[2] > w.r) w.r = u[2];
        if (u[3] > w.b) w.b = u[3];
    }
    /* (Mario Party opens a board from one side, the scissor going across the picture: its sides are those of the whole board, or as far
     * in on both as on the side it begins at) */
    if (g_wide_bd && w.r) {
        if ((w.r - w.l) * 100 >= cw * 88) { g_w2s.bdl = w.l; g_w2s.bdr = w.r; g_w2s.bdw = cw; }
        else if (g_w2s.bdw == cw) { w.l = g_w2s.bdl; w.r = g_w2s.bdr; }
        else { const int in = w.l < cw - w.r ? w.l : cw - w.r; w.l = in > 0 && in * 12 <= cw ? in : 0; w.r = cw - w.l; }
    }
    if (w.r > cw)
        w.r = cw;
    if ((w.r - w.l) * 10 < cw * 6 && !(w.l == 0 && w.r * 2 == cw) && !(w.l * 24 <= cw && w.r * 2 <= cw && abs((w.l + w.r) * 2 - cw) <= 32 && (w.b - w.t) * 10 >= cw * 6)) {    /* (nothing drawn yet but a small part; half the columns from the left: an interlaced picture) */
        w.l = 0; w.r = cw;
        w.t = 0; w.b = cw * 3 / 4;
    }
    if (w.b - w.t < 400) { w.t = 0; w.b = (w.r - w.l) * 3 / 4; }
    if (g_w2s.have_sc && !wide2d_offscreen()) {                         /* (the scissor in use, set in evenly by up to a twelfth: Hey You, Pikachu's 20 .. 300, its frame lines drawn outside it; not a text box's) */
        int l = (g_w2s.sc0 >> 12) & 0xfff, r = (g_w2s.sc1 >> 12) & 0xfff, W = w.r - w.l, h = (int)(g_w2s.sc1 & 0xfff) - (int)(g_w2s.sc0 & 0xfff);
        if (h * 5 >= (w.b - w.t) * 2 && l > w.l && r < w.r && abs((l - w.l) - (w.r - r)) <= 16 && (l - w.l) * 12 <= W && (w.r - r) * 12 <= W) { w.l = l; w.r = r; }
    }
    w.c = (w.l + w.r) / 2;
    if (abs(w.c - cw / 2) * 50 <= cw)                                    /* (a border drawn on one side only) */
        w.c = cw / 2;
    return w;
}
/* N64_WIDE_PART=1: the scissor in use is a player's part of a split picture, half as wide as it and at one side: the 2D drawn in it belongs to that
 * part and is squeezed about its centre, as its 3D is (GoldenEye's pause texts and radars with 3 or 4 players) */
static int g_wide_part;
static inline void wide2d_part(struct wide2d_win *w)
{
    const int l = (int)(g_w2s.sc0 >> 12 & 0xfff), r = (int)(g_w2s.sc1 >> 12 & 0xfff), W = w->r - w->l;
    if (!g_wide_part || !g_w2s.have_sc || (r - l) * 100 < W * 46 || (r - l) * 100 > W * 51)
        return;
    if ((l > w->l + W / 50 || abs(r - w->c) * 50 > W) && (r < w->r - W / 50 || abs(l - w->c) * 50 > W))
        return;
    w->l = l; w->r = r; w->c = (l + r) / 2;
}
/* a draw uses the scissor: it is part of the picture */
static inline void wide2d_commit(void)
{
    int *u = g_w2s.win[0], l = (g_w2s.sc0 >> 12) & 0xfff, t = g_w2s.sc0 & 0xfff, r = (g_w2s.sc1 >> 12) & 0xfff, b = g_w2s.sc1 & 0xfff;
    if (!g_w2s.have_sc || !g_w2s.cw || wide2d_offscreen() || r <= l || b <= t)
        return;
    if (!u[2]) { u[0] = l; u[1] = t; u[2] = r; u[3] = b; return; }
    if (l < u[0]) u[0] = l;
    if (t < u[1]) u[1] = t;
    if (r > u[2]) u[2] = r;
    if (b > u[3]) u[3] = b;
}
static inline int wide2d_x(int x, int c) { return c + (int)(((int64_t)(x - c) * g_wide_k) >> 16); }

/* What a viewport is (scale sx = 4 x half its width, translation tx = 4 x its centre): 0 the picture or a player's part of it (its own
 * centre stays), 1 a view placed in the picture (an item, a map, a car set to one side: *d moves its centre with the squeeze), -1 a
 * corner of the picture used as scratch memory. A view wider than its part is cut to it by the scissor. */
static inline int wide2d_inset(int sx, int tx, int *d)
{
    struct wide2d_win w = wide2d_window();
    int W = w.r - w.l, vw = abs(sx) * 2, off = abs(tx - w.c), l = tx - vw / 2, r = tx + vw / 2;
    if (!sx)
        return 0;
    /* (half as wide again as the picture, and shown across it: the game scrolls by moving the view, so it moves with the squeeze from the first pixel; Mario Party's boards) */
    if (off && vw * 2 >= W * 3 && g_w2s.have_sc && (g_wide_bd || ((int)(g_w2s.sc1 >> 12 & 0xfff) - (int)(g_w2s.sc0 >> 12 & 0xfff)) * 10 >= W * 9)) {
        *d = wide2d_x(tx, w.c) - tx;
        return 1;
    }
    if (off * 100 <= 3 * W || (vw * 10 >= W * 9 && off * 10 <= W))
        return 0;
    for (int i = 0; i < 2; i++) {
        if (l >= w.l - W / 50 && r <= w.r + W / 50) {
            if ((r - l) * 5 >= W * 2 && (l <= w.l + W / 10 || r >= w.r - W / 10))
                return 0;
            if (!i && (r - l) * 4 < W && (l <= w.l + 4 || r >= w.r - 4))
                return -1;
        }
        if (!i && g_w2s.have_sc) {                      /* (again with the scissor) */
            int sl = (int)(g_w2s.sc0 >> 12 & 0xfff), sr = (int)(g_w2s.sc1 >> 12 & 0xfff);
            if ((sr - sl) * 10 >= W * 9 || sl >= r - 4 || sr <= l + 4)
                break;
            if (l < sl) l = sl;
            if (r > sr) r = sr;
        }
    }
    *d = wide2d_x(tx, w.c) - tx;
    return 1;
}

/* The viewport is the whole picture drawn smaller, about the same centre and in the same shape (Mario Kart 64's race view as it closes): its
 * 3D is squeezed inside it, and what reaches its sides is as wide as it is. */
static inline int wide2d_inner(const struct wide2d_win *w)
{
    int W = w->r - w->l, H = w->b - w->t, vw = abs(g_w2s.vp_sx) * 2, vh = abs(g_w2s.vp_sy) * 2;
    return vw > 0 && vh > 0 && vw * 100 < W * 97 && abs(g_w2s.vp_tx - w->c) * 100 <= 3 * W && abs(g_w2s.vp_ty * 2 - w->t - w->b) * 100 <= 6 * H
        && abs(vw * H - vh * W) * 20 <= vw * H;
}

/* The viewport lies at the picture's upper left corner, neither as wide as it nor half (a player's part), and the scissor is inside it: an
 * image drawn there to be read back (Pokemon Snap's photos, 280x210 and 104x78 in an image as wide as the picture). It is shown later as a
 * piece of 2D, and squeezed there. */
static inline void wide2d_scratch(void)
{
    const int *v = g_w2s.vw;
    struct wide2d_win w;
    g_w2s.scr = 0;
    /* (a small corner of the depth image, no clear: an effect is put together there, the fire of Mario Tennis's ball) */
    if (g_w2s.have_sc && g_w2s.cw && g_w2s.za == (g_w2s.ca | 0x80000000u) && !(g_w2s.sc0 & 0xffffff) && (g_omh >> 20 & 3) != 3) {
        const int r = (int)(g_w2s.sc1 >> 12 & 0xfff), b = (int)(g_w2s.sc1 & 0xfff);
        w = wide2d_window();
        if (r > 0 && b > 0 && r * 20 < w.r * 9 && b * 20 < w.b * 9) {
            g_w2s.scr = 1; g_w2s.zs[0] = r; g_w2s.zs[1] = b;
            return;
        }
    }
    if (v[2] <= 0 || abs(v[0]) > 2 || abs(v[1]) > 2 || !g_w2s.have_sc
        || (int)(g_w2s.sc1 >> 12 & 0xfff) > v[2] + 4 || (int)(g_w2s.sc1 & 0xfff) > v[3] + 4
        || (int)(g_w2s.sc0 >> 12 & 0xfff) > 8 || (int)(g_w2s.sc0 & 0xfff) > 8)     /* (cut on the left or at the top: a picture smaller than its image, Castlevania - Legacy of Darkness' 497x369 in 640) */
        return;
    w = wide2d_window();
    g_w2s.scr = v[2] * 20 < w.r * 19 && abs(v[2] * 2 - w.r) > 8 && v[3] * 20 < w.b * 19;
}

/* The display list, read ahead: pc is the next command's address, gbi the commands (0 Fast3D, 1 F3DEX, 2 F3DEX2). */
struct wide2d_src {
    void *t;
    uint32_t pc;
    int gbi, no_dl;                     /* no_dl: G_DL has another form (Rare's), stop there */
    uint32_t (*rd)(void *t, uint32_t a);
    uint32_t (*seg)(void *t, uint32_t a);
    const struct f3d_mtx *mv, *pj;      /* the matrices now, for flat triangles */
    uint32_t msp;                       /* the matrix stack's top, 0 unknown */
    int depth;                          /* the lists to go back to: how many, and where (ret) */
    uint32_t ret[18];
    int raw;                            /* a texture rectangle is one 16-byte command, not one with two halves after it */
};
#define W2_GX 80
#define W2_GY 60
struct wide2d_grid { uint64_t row[W2_GY][2], now[W2_GY][2]; int l, t, r, b, n, minw, cells, id, m0, m1; };   /* now: the current id's (rows m0..m1) */
static inline void wide2d_merge(struct wide2d_grid *g)
{
    for (int y = g->m0; y < g->m1; y++)
        for (int k = 0; k < 2; k++) {
            g->cells += __builtin_popcountll(g->now[y][k] & ~g->row[y][k]);
            g->row[y][k] |= g->now[y][k];
            g->now[y][k] = 0;
        }
    g->m0 = W2_GY;
    g->m1 = 0;
}
static inline void wide2d_grid0(struct wide2d_grid *g) { memset(g, 0, sizeof(*g)); g->id = -1; g->m0 = W2_GY; }
/* a piece taken: 0 when a quarter of it lies on others' already taken, or it covers a quarter of those (it is drawn on top of them; the
 * pieces of one id are one piece) */
static inline int wide2d_cover(struct wide2d_grid *g, const struct wide2d_win *w, const struct wide2d_piece *p, int force)
{
    int W = w->r - w->l, H = w->b - w->t, c0, c1, r0, r1, n = 0, hit = 0;
    if (p->r <= p->l || p->b <= p->t)
        return 1;
    if (p->id != g->id) {
        wide2d_merge(g);
        g->id = p->id;
    }
    c0 = ((p->l - w->l) * W2_GX + W / 2) / W; c1 = ((p->r - w->l) * W2_GX + W / 2) / W;
    r0 = ((p->t - w->t) * W2_GY + H / 2) / H; r1 = ((p->b - w->t) * W2_GY + H / 2) / H;
    if (c0 < 0) c0 = 0;
    if (r0 < 0) r0 = 0;
    if (c1 > W2_GX) c1 = W2_GX;
    if (r1 > W2_GY) r1 = W2_GY;
    if (!force) {
        for (int y = r0; y < r1; y++)
            for (int x = c0; x < c1; x++, n++)
                hit += (int)(g->row[y][x >> 6] >> (x & 63) & 1);
        if (!n && p->l >= w->l && p->r <= w->r && p->l > g->l + 4 && p->r < g->r - 4 && p->t > g->t + 4 && p->b < g->b - 4 && c0 < W2_GX && r0 < W2_GY && (g->row[r0][c0 >> 6] >> (c0 & 63) & 1))
            return 0;                                   /* (a line thinner than a cell) */
        if (hit * 4 > n || (hit > 2 && hit * 4 > g->cells))
            return 0;
    }
    for (int y = r0; y < r1; y++)
        for (int x = c0; x < c1; x++)
            g->now[y][x >> 6] |= (uint64_t)1 << (x & 63);
    if (r0 < g->m0) g->m0 = r0;
    if (r1 > g->m1) g->m1 = r1;
    if (!g->n || p->l < g->l) g->l = p->l;
    if (!g->n || p->t < g->t) g->t = p->t;
    if (!g->n || p->r > g->r) g->r = p->r;
    if (!g->n || p->b > g->b) g->b = p->b;
    if (!g->n || (p->r - p->l < g->minw && c1 > c0)) g->minw = p->r - p->l;
    g->n++;
    return 1;
}
static inline void wide2d_keep(struct wide2d_run *q, int id) { q->keep[id >> 3] |= (uint8_t)(1 << (id & 7)); }
/* a camera's view is already in the picture being drawn, and this task, which has none, draws on it */
static inline int wide2d_over(void) { return !g_wide2d_cur && g_w2s.world && g_w2s.world == g_w2s.ca; }
/* The pieces k0..k1, which don't cover each other: background are those that fill a band across the picture, rows covered over 0.9 of its
 * width one after the other, half its height or pieces 16 pixels wide at least (a line of text is neither). Text above or below is not
 * background; a low band with a step in it is one item and none is (Paper Mario's status bar: all of it moves). 1 when there is one. */
/* A smaller piece that the pieces from side to side in k0..k1 cover: an item under them (the last digit of F-Zero X's counter, drawn right
 * before the strips of one line that darken the picture). lines: from where to where the wide one of each line goes, from the picture's top. */
#define W2_LINES 320
static inline void wide2d_lines(const struct wide2d_run *q, const struct wide2d_win *w, int k0, int k1, int16_t (*lines)[2])
{
    memset(lines, 0, W2_LINES * sizeof(*lines));
    for (int k = k0; k < k1; k++) {
        const struct wide2d_piece *o = &q->p[k];
        if ((o->r - o->l) * 10 >= (w->r - w->l) * 9)
            for (int y = (o->t - w->t) >> 2; y < (o->b - w->t) >> 2; y++)
                if (y >= 0 && y < W2_LINES) { lines[y][0] = o->l; lines[y][1] = o->r; }
    }
}
static inline int wide2d_beneath(const struct wide2d_piece *p, const struct wide2d_win *w, int16_t (*lines)[2])
{
    int t = p->t > w->t ? (p->t - w->t) >> 2 : 0, b = ((p->b < w->b ? p->b : w->b) - w->t) >> 2;
    if ((p->r - p->l) * 10 >= (w->r - w->l) * 9 || p->l <= w->l || p->r >= w->r || b <= t || b > W2_LINES)      /* (one at the side is the band's edge) */
        return 0;
    while (t < b && lines[t][0] <= p->l && lines[t][1] >= p->r) t++;
    return t == b;
}
/* covered along all four sides of the picture */
static inline int wide2d_rim(const struct wide2d_grid *g)
{
    const uint64_t hi = ((uint64_t)1 << (W2_GX - 64)) - 1;
    for (int y = 0; y < W2_GY; y++)
        if (y == 0 || y == W2_GY - 1 ? g->row[y][0] != ~(uint64_t)0 || (g->row[y][1] & hi) != hi : !(g->row[y][0] & 1) || !(g->row[y][1] >> (W2_GX - 65) & 1))
            return 0;
    return 1;
}
static inline int wide2d_whole(struct wide2d_run *q, struct wide2d_grid *g, const struct wide2d_win *w, int k0, int k1)
{
    int W = w->r - w->l, H = w->b - w->t, l = g->l > w->l ? g->l : w->l, r = g->r < w->r ? g->r : w->r, found = 0;
    int16_t lines[W2_LINES][2];
    wide2d_merge(g);
    if (!g->n || (r - l) * 10 < W * 9)
        return 0;
    if (g->n >= 24 && l <= w->l && r >= w->r && g->t <= w->t && g->b >= w->b && g->cells * 10 >= W2_GX * W2_GY * 8 && wide2d_rim(g)) {
        for (int k = k0; k < k1; k++)                   /* (tiles all around, those behind a box in the middle left out: Mini Racers' pause picture) */
            if (q->p[k].r - q->p[k].l >= 64 && q->p[k].b - q->p[k].t >= 64) {
                wide2d_keep(q, q->p[k].id);
                found = 1;
            }
    }
#define W2_FULL(y) ((__builtin_popcountll(g->row[y][0]) + __builtin_popcountll(g->row[y][1]) + 1) * 10 * W >= 9 * W2_GX * (r - l))
#define W2_ROW(o) (((o)->t + (o)->b) / 2 <= w->t ? 0 : ((o)->t + (o)->b) / 2 >= w->b ? W2_GY - 1 : (((o)->t + (o)->b) / 2 - w->t) * W2_GY / H)
    for (int y0 = 0, y1; y0 < W2_GY; y0 = y1 + 1) {
        int t = 0x7fff, b = -0x7fff, bl = 0x7fff, br = -0x7fff, minw = 0x7fff, low;
        for (y1 = y0; y1 < W2_GY && W2_FULL(y1); y1++) { }
        if (y1 == y0)
            continue;
        low = (y1 - y0) * 2 < W2_GY;
        for (int k = k0; k < k1; k++) {
            const struct wide2d_piece *o = &q->p[k];
            int y = W2_ROW(o);
            if (o->r <= o->l || o->b <= o->t || y < y0 || y >= y1)
                continue;
            if (o->t < t) t = o->t;
            if (o->b > b) b = o->b;
            if (o->l < bl) bl = o->l;
            if (o->r > br) br = o->r;
            if (o->r - o->l < minw && o->l >= w->l && o->r <= w->r) minw = o->r - o->l;
        }
        if (low && g_wide_bar)
            continue;
        if ((bl - w->l) * 24 > W || (w->r - br) * 24 > W)                           /* (a panel, not what is behind it: Paper Mario's pause menu) */
            continue;
        /* (small tiles from side to side, a fifth of its height: the band behind Pokemon Snap's scores) */
        if (low && bl <= w->l && br >= w->r && (b - t) * 5 >= H)
            minw = 64;
        if (low && bl > w->l && br < w->r) {            /* (a face with lines of text beside it, clear of both sides: Batman Beyond's messages) */
            int hi = 0, lo = 0x7fff;
            for (int k = k0; k < k1; k++) {
                const struct wide2d_piece *o = &q->p[k];
                if (o->r <= o->l || o->b <= o->t || W2_ROW(o) < y0 || W2_ROW(o) >= y1)
                    continue;
                if (o->b - o->t > hi) hi = o->b - o->t;
                if (o->b - o->t < lo) lo = o->b - o->t;
            }
            if (hi >= lo * 3)
                continue;
        }
        if (low && (minw < 64 || (bl - w->l) * 32 > W || (w->r - br) * 32 > W))     /* (a low one goes from side to side: a row of buttons does not) */
            continue;
        for (int k = 0; k < k1 && low; k++) {          /* (a wide piece on the band, or through it, that goes on past it) */
            const struct wide2d_piece *o = &q->p[k];
            int y = W2_ROW(o);
            if (k < k0 && q->keep[o->id >> 3] >> (o->id & 7) & 1)
                continue;
            if (o->l <= w->l && o->r >= w->r)           /* (one from side to side is no step: the ground under Cruis'n USA's sky) */
                continue;
            if (o->r - o->l >= 64 && o->b > o->t && (k < k0 || y < y0 || y >= y1) && o->t <= b + 4 && o->b >= t - 4 && (o->b > b + 16 || o->t < t - 16))
                low = -1, k = k1;
        }
        if (low < 0)
            continue;
        if (low && t > w->t + 16 && b < w->b - 16 && wide2d_over())                 /* (a banner over the world, clear of the top and the bottom: Snowboard Kids 2's logo) */
            continue;
        wide2d_lines(q, w, k0, k1, lines);
        for (int k = k0; k < k1; k++)
            if (W2_ROW(&q->p[k]) >= y0 && W2_ROW(&q->p[k]) < y1 && !wide2d_beneath(&q->p[k], w, lines)) {
                wide2d_keep(q, q->p[k].id);
                found = 1;
            }
        for (int more = found; more;) {                 /* what is cut from the same picture above and below it: tiles that touch */
            more = 0;
            for (int k = k0; k < k1; k++) {
                const struct wide2d_piece *o = &q->p[k];
                if (o->r - o->l < 32 || o->b - o->t < 32 || q->keep[o->id >> 3] >> (o->id & 7) & 1)
                    continue;
                for (int j = k0; j < k1; j++) {
                    const struct wide2d_piece *e = &q->p[j];
                    if ((q->keep[e->id >> 3] >> (e->id & 7) & 1) && e->r - e->l >= 32 && e->b - e->t >= 32
                        && ((o->l == e->l && o->r == e->r && (abs(o->t - e->b) <= 1 || abs(e->t - o->b) <= 1)) || (o->t == e->t && o->b == e->b && (abs(o->l - e->r) <= 1 || abs(e->l - o->r) <= 1)))) {
                        wide2d_keep(q, o->id);
                        more = 1;
                        break;
                    }
                }
            }
        }
    }
#undef W2_FULL
#undef W2_ROW
    return found;
}
/* Layers on top of each other that make a picture between them, each half as high as it at least, without holes and at one of its sides
 * (Shadows of the Empire: the stars from the left, a planet over them from the right): background. x: where they reach, k: the first. */
struct wide2d_side { int k, e, l, r; };
static inline void wide2d_layers(struct wide2d_run *q, struct wide2d_grid *g, const struct wide2d_win *w, struct wide2d_side *s, int k0, int k1)
{
    int W = w->r - w->l, H = w->b - w->t, l = g->l > w->l ? g->l : w->l, r = g->r < w->r ? g->r : w->r, t = g->t > w->t ? g->t : w->t, b = g->b < w->b ? g->b : w->b;
    wide2d_merge(g);
    if (!g->n || (b - t) * 2 < H || (r - l) * 4 < W || g->minw < 16 || (l > w->l + 4 && r < w->r - 4)
        || (double)g->cells / (W2_GX * W2_GY) < 0.9 * (r - l) / W * (b - t) / H - 1.0 / W2_GY)
        return;
    if (s->k < 0 || l > s->r + 4 || r < s->l - 4) {
        s->k = k0; s->e = k1; s->l = l; s->r = r;
        return;
    }
    if (l < s->l) s->l = l;
    if (r > s->r) s->r = r;
    if ((s->r - s->l) * 100 >= W * 97) {
        for (int k = s->k; k < s->e; k++) wide2d_keep(q, q->p[k].id);
        for (int k = k0; k < k1; k++) wide2d_keep(q, q->p[k].id);
    }
}
/* the same when the next one goes across alone: what it doesn't cover of them must stay under it */
static inline void wide2d_under(struct wide2d_run *q, const struct wide2d_grid *g, const struct wide2d_win *w, struct wide2d_side *s)
{
    if (s->k >= 0 && (g->b - g->t) * 2 >= w->b - w->t)
        for (int k = s->k; k < s->e; k++) wide2d_keep(q, q->p[k].id);
    s->k = -1;
}
/* Which of a run's pieces are background. What is drawn on top of others starts anew: after the last of those, or after the background
 * when they are one. */
static inline void wide2d_judge(struct wide2d_run *q, const struct wide2d_win *w)
{
    struct wide2d_grid g;
    struct wide2d_side side = { -1, 0, 0, 0 };
    int W = w->r - w->l, k0 = 0, left = 8192, c0 = 0, cl = 0, cr = 0, cw = 0;
    wide2d_grid0(&g);
    for (int k = 0; k < q->np; k++) {
        const struct wide2d_piece *p = &q->p[k];
        if (!wide2d_cover(&g, w, p, 0)) {
            int j = k - 1;
            if (wide2d_whole(q, &g, w, k0, k)) {
                wide2d_under(q, &g, w, &side);
                k0 = k;
            }
            else
                wide2d_layers(q, &g, w, &side, k0, k);
            for (; j >= k0; j--) {                      /* the last one under it */
                const struct wide2d_piece *o = &q->p[j];
                int x = (o->r < p->r ? o->r : p->r) - (o->l > p->l ? o->l : p->l), y = (o->b < p->b ? o->b : p->b) - (o->t > p->t ? o->t : p->t);
                float a = (float)(o->r - o->l) * (float)(o->b - o->t), c = (float)(p->r - p->l) * (float)(p->b - p->t);
                if (o->id != p->id && x > 0 && y > 0 && (float)x * (float)y * 8 > (a < c ? a : c))
                    break;
            }
            k0 = j < k0 ? k : j + 1;
            while (k0 < k && k0 && q->p[k0].id == q->p[k0 - 1].id) k0++;
            if ((left -= k - k0) < 0) k0 = k;
            wide2d_grid0(&g);
            for (j = k0; j <= k; j++) wide2d_cover(&g, w, &q->p[j], 1);
        }
    }
    if (wide2d_whole(q, &g, w, k0, q->np))
        wide2d_under(q, &g, w, &side);
    else
        wide2d_layers(q, &g, w, &side, k0, q->np);
    for (int k = 0; k < q->np; k++) {                   /* strips: touching pieces of one height across the picture, 16 pixels wide at least */
        const struct wide2d_piece *p = &q->p[k], *o = k ? p - 1 : p;
        if (p->r <= p->l || p->b <= p->t)
            continue;
        if (k && cr > cl && p->t == o->t && p->b == o->b && abs(p->l - cr) <= 4) {
            cr = p->r;
            if (p->r - p->l < cw && p->l < w->r - 64 && p->r > w->l + 64) cw = p->r - p->l;
        } else {
            c0 = k; cl = p->l; cr = p->r;
            cw = p->l <= w->l || p->r >= w->r ? 0x7fff : p->r - p->l;       /* (one cut by the picture's edge can be any width) */
        }
        if (!(g_wide_bar && (p->b - p->t) * 2 < w->b - w->t) && ((cr < w->r ? cr : w->r) - (cl > w->l ? cl : w->l)) * 10 >= W * 9 && cw >= 64 && (cl - w->l) * 24 <= W && (w->r - cr) * 24 <= W
            && !(p->t > w->t + 16 && p->b < w->b - 16 && (p->b - p->t) * 2 < w->b - w->t && wide2d_over()))
            for (int j = c0; j <= k; j++) wide2d_keep(q, q->p[j].id);
    }
}
static inline struct wide2d_piece wide2d_box(uint32_t w0, uint32_t w1, int excl, int id)
{
    struct wide2d_piece p = { (int16_t)(w1 >> 12 & 0xfff), (int16_t)(w1 & 0xfff), (int16_t)((int)(w0 >> 12 & 0xfff) + excl), (int16_t)((int)(w0 & 0xfff) + excl), (uint16_t)id };
    return p;
}
/* N64_WIDE_WALL: the background is a wall of tiles, and the panels on it are drawn after it in the same run, over holes left for them. They
 * stay where the wall is: what is as high as a tile (32 pixels; a line of text is lower), or cut off by the picture's top and 48 wide, after the first piece of background. */
static inline void wide2d_wall(struct wide2d_run *q)
{
    const struct wide2d_win v = wide2d_window();
    int on = 0;
    for (int k = 0; k < q->np; k++) {                   /* a row of tiles that reaches from side to side, in whatever order they come (each layer goes out in two parts, either side of its image's seam) */
        const struct wide2d_piece *p = &q->p[k];
        int x = v.l, more = p->l <= v.l + 4 && p->r - p->l >= 4;
        while (more && x < v.r - 72) {
            more = 0;
            for (int j = 0; j < q->np; j++) {
                const struct wide2d_piece *o = &q->p[j];
                if (o->t == p->t && o->b == p->b && o->l <= x + 4 && o->r > x) { x = o->r; more = 1; }
            }
        }
        if (more && x >= v.r - 72)
            for (int j = 0; j < q->np; j++)
                if (q->p[j].t == p->t && q->p[j].b == p->b) wide2d_keep(q, q->p[j].id);
    }
    for (int k = 0; k < q->np; k++) {
        const struct wide2d_piece *p = &q->p[k];
        if (q->keep[p->id >> 3] >> (p->id & 7) & 1)
            on = 1;
        else if (on && (p->b - p->t >= 128 || (p->t <= 0 && p->r - p->l >= 192)))
            wide2d_keep(q, p->id);
    }
    for (int k = 0, e; k < q->np; k = e) {              /* a column of lower tiles, a third of the picture high: in a run of its own, after the lights between them and the wall */
        const struct wide2d_win w = wide2d_window();
        for (e = k + 1; e < q->np && q->p[e].l == q->p[k].l && q->p[e].r == q->p[k].r && abs(q->p[e].t - q->p[e - 1].b) <= 1; e++) { }
        if (e - k >= 4 && (q->p[e - 1].b - q->p[k].t) * 3 >= w.b - w.t)
            for (; k < e; k++) wide2d_keep(q, q->p[k].id);
    }
    for (int again = 1; again; ) {                      /* a lower tile right over or under one of the wall's, as wide (a row cut off by the picture's edge) */
        again = 0;
        for (int k = 0; k < q->np; k++) {
            const struct wide2d_piece *p = &q->p[k];
            if (q->keep[p->id >> 3] >> (p->id & 7) & 1)
                continue;
            for (int j = 0; j < q->np; j++) {
                const struct wide2d_piece *o = &q->p[j];
                if (o->l == p->l && o->r == p->r && (abs(o->t - p->b) <= 1 || abs(p->t - o->b) <= 1) && (q->keep[o->id >> 3] >> (o->id & 7) & 1)) {
                    wide2d_keep(q, p->id);
                    again = 1;
                    break;
                }
            }
        }
    }
}
/* 1 when this rectangle is a piece of a background. The run is read ahead in the display list from the rectangle on, up to the first
 * command that draws or changes anything else. */
static inline int wide2d_layer(const struct wide2d_src *s, uint32_t w0, uint32_t w1, int excl)
{
    struct wide2d_run *q = &g_w2s.rr;
    struct wide2d_win w;
    uint32_t st[26], pc;
    int sp = 0, ex2;
    if (q->i < q->n) {
        struct wide2d_piece p = wide2d_box(w0, w1, excl, q->i);
        if (!memcmp(&p, &q->p[q->i], sizeof(p))) {
            int n = q->i++;
            return q->keep[n >> 3] >> (n & 7) & 1;
        }
    }
    q->i = q->n = q->col[1] = 0;
    if (!s)
        return 0;
    w = wide2d_window();
    {                                                   /* (between the game's own bars: Mischief Makers' pages, 14 .. 302) */
        int l = g_w2s.bar[0][0] ? g_w2s.bar[0][0] : g_w2s.bar[1][0], r = g_w2s.bar[0][1] ? g_w2s.bar[0][1] : g_w2s.bar[1][1];
        if (l > w.l) w.l = l;
        if (r && r < w.r) w.r = r;
    }
    ex2 = s->gbi == 2;
    for (sp = 0; sp < s->depth && sp < 18; sp++) st[sp] = s->ret[sp];
    memset(q->keep, 0, sizeof(q->keep));
    pc = s->pc;
    const int deep = g_om_seen && (g_oml & 0x14) == 0x14 ? g_w2s.pz : 0;     /* (compared by the primitive's depth) */
    for (int i = 0; i < 20000 && q->n < W2_PIECES; i++) {
        uint32_t a = w0, b = w1;
        unsigned op;
        if (i) { a = s->rd(s->t, pc); b = s->rd(s->t, pc + 4); pc += 8; }
        op = a >> 24;
        if (op == 0xe4 || op == 0xe5) {
            q->p[q->n] = wide2d_box(a, b, excl, q->n);
            q->n++;
            if (s->raw) pc += 8;
        } else if (op == 0xf6 || op == 0xff || (op >= 0xc8 && op <= 0xcf) || (op == 0xee && deep && (int)(b >> 16 & 0x7fff) + 1 > deep))
            break;                                                      /* (what lies further back is another layer, though it is drawn later: Road Rash 64's sky after its health bars) */
        else if (op == (ex2 ? 0xdeu : 0x06u)) {
            if (s->no_dl)
                break;
            if (!(a >> 16 & 0xff)) {
                if (sp == 26)
                    break;
                st[sp++] = pc;
            }
            pc = s->seg(s->t, b);
        } else if (op == (ex2 ? 0xdfu : 0xb8u)) {
            if (!sp)
                break;
            pc = st[--sp];
        } else if (ex2 ? (op != 0 && op < 0xd7) || op == 0xda || op == 0xdb || op == 0xdc || op == 0xdd
                       : (op != 0 && op < 0xb2) || op == 0xbc || op == 0xbd || op == 0xbe || op == 0xbf || op == 0xb5)
            break;                                                      /* (vertices, triangles, matrices, a segment, a viewport) */
    }
    q->np = q->n;
    q->i = 1;
    wide2d_judge(q, &w);
    if (g_wide_wall)
        wide2d_wall(q);
    return q->keep[0] & 1;
}

static inline void wide2d_fmtx(const struct f3d_mtx *m, float o[4][4])
{
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) o[r][c] = (float)(wide_mtx_get(m, r, c) / 65536.0);
}
static inline void wide2d_rmtx(const struct wide2d_src *s, uint32_t p, float m[4][4])
{
    for (int k = 0; k < 16; k++) {
        uint32_t h = s->rd(s->t, p + (uint32_t)(k / 2) * 4), f = s->rd(s->t, p + 32 + (uint32_t)(k / 2) * 4);
        m[k / 4][k % 4] = (float)(int16_t)(k & 1 ? h : h >> 16) + (float)(uint16_t)(k & 1 ? f : f >> 16) / 65536.0f;
    }
}
static inline void wide2d_fmul(float a[4][4], float b[4][4], float o[4][4])
{
    float t[4][4];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) t[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c] + a[r][3] * b[3][c];
    memcpy(o, t, sizeof(t));
}
/* Flat (orthographic) triangles, from the G_VTX at s->pc on: 1 when this matrix's are a piece of a background (a matrix for each piece, or
 * one for all of them), or one of them is that wide itself; -1 when the list can't be read. */
static inline int wide2d_flat(const struct wide2d_src *s)
{
    struct wide2d_run *q = &g_w2s.fr;
    struct wide2d_win w;
    float mv[4][4], pj[4][4], mp[4][4], stk[8][4][4], vx[80], vy[80];
    uint8_t ok[80] = { 0 };
    uint32_t st[26], pc, msp;
    int sp = 0, ms = 0, dirty = 1, ex2, W;
    if (!s || !s->mv || !s->pj)
        return -1;
    if (q->i < q->n && q->at[q->i] == (s->pc & 0xffffff)) {
        int n = q->i++;
        return q->keep[n >> 3] >> (n & 7) & 1;
    }
    q->i = q->n = q->np = 0;
    memset(q->keep, 0, sizeof(q->keep));
    ex2 = s->gbi == 2;
    for (sp = 0; sp < s->depth && sp < 18; sp++) st[sp] = s->ret[sp];
    msp = s->msp;
    w = wide2d_window();
    if (wide2d_inner(&w) || (abs(g_w2s.vp_tx - w.c) * 100 > 3 * (w.r - w.l) && !wide2d_inset(g_w2s.vp_sx, g_w2s.vp_tx, &W))) {   /* (a player's part of the picture: Mario Kart 64's sky, one in each of 4) */
        w.l = g_w2s.vp_tx - abs(g_w2s.vp_sx); w.r = g_w2s.vp_tx + abs(g_w2s.vp_sx); w.c = g_w2s.vp_tx;
        w.t = g_w2s.vp_ty - abs(g_w2s.vp_sy); w.b = g_w2s.vp_ty + abs(g_w2s.vp_sy);
    } else {                                            /* (between the game's own bars, as in wide2d_layer) */
        int l = g_w2s.bar[0][0] ? g_w2s.bar[0][0] : g_w2s.bar[1][0], r = g_w2s.bar[0][1] ? g_w2s.bar[0][1] : g_w2s.bar[1][1];
        if (l > w.l) w.l = l;
        if (r && r < w.r) w.r = r;
    }
    W = w.r - w.l;
    wide2d_fmtx(s->mv, mv);
    wide2d_fmtx(s->pj, pj);
    pc = s->pc;
    for (int i = 0; i < 20000 && q->np < W2_PIECES - 2; i++) {
        uint32_t a = s->rd(s->t, pc), b = s->rd(s->t, pc + 4);
        unsigned op = a >> 24;
        int t[2][3], nt = 0;
        pc += 8;
        if (op == (ex2 ? 0x01u : 0x04u)) {
            int n = ex2 ? (int)(a >> 12 & 0xff) : s->gbi ? (int)(a >> 10 & 63) : (int)(a >> 20 & 15) + 1;
            int v0 = ex2 ? (int)(a & 0xff) / 2 - n : s->gbi ? (int)(a >> 16 & 0xff) / 2 : (int)(a >> 16 & 15);
            uint32_t p = s->seg(s->t, b);
            if (dirty) {
                if (q->n == W2_PIECES)
                    break;
                q->at[q->n++] = (pc - 8) & 0xffffff;
                dirty = 0;
                wide2d_fmul(mv, pj, mp);
            }
            if (v0 < 0 || v0 + n > 80)
                break;
            for (int k = 0; k < n; k++) {
                uint32_t q0 = s->rd(s->t, p + 16 * (uint32_t)k), q1 = s->rd(s->t, p + 16 * (uint32_t)k + 4);
                float x = (int16_t)(q0 >> 16), y = (int16_t)q0, z = (int16_t)(q1 >> 16), cw = x * mp[0][3] + y * mp[1][3] + z * mp[2][3] + mp[3][3];
                ok[v0 + k] = cw > 0;
                if (cw <= 0)
                    continue;
                vx[v0 + k] = (x * mp[0][0] + y * mp[1][0] + z * mp[2][0] + mp[3][0]) / cw * (float)g_w2s.vp_sx + (float)g_w2s.vp_tx;
                vy[v0 + k] = (float)g_w2s.vp_ty - (x * mp[0][1] + y * mp[1][1] + z * mp[2][1] + mp[3][1]) / cw * (float)g_w2s.vp_sy;
            }
            continue;
        }
#define W2_T(w_, d) (t[nt][0] = (int)((w_) >> 16 & 0xff) / (d), t[nt][1] = (int)((w_) >> 8 & 0xff) / (d), t[nt][2] = (int)((w_) & 0xff) / (d), nt++)
        if (ex2 ? op == 0x05 : op == 0xbf)
            W2_T(ex2 ? a : b, s->gbi ? 2 : 10);
        else if (ex2 ? op == 0x06 || op == 0x07 : s->gbi && op == 0xb1) {
            W2_T(a, 2); W2_T(b, 2);
        } else if (op == 0xb5 && s->gbi == 1) {
            W2_T(b, 2); t[1][0] = (int)(b >> 24) / 2; t[1][1] = t[0][0]; t[1][2] = t[0][2]; nt = 2;
        }
#undef W2_T
        if (nt) {
            for (int k = 0; k < nt; k++) {
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                int l, r, u, d, bad = 0;
                for (int j = 0; j < 3; j++) {
                    int v = t[k][j];
                    if (v >= 80 || !ok[v]) { bad = 1; break; }
                    if (vx[v] < x0) x0 = vx[v];
                    if (vx[v] > x1) x1 = vx[v];
                    if (vy[v] < y0) y0 = vy[v];
                    if (vy[v] > y1) y1 = vy[v];
                }
                if (bad || x0 < -30000 || x1 > 30000 || y0 < -30000 || y1 > 30000)
                    continue;
                l = (int)x0; r = (int)(x1 + 0.99f); u = (int)y0; d = (int)(y1 + 0.99f);
                if (((r < w.r ? r : w.r) - (l > w.l ? l : w.l)) * 10 >= W * 9)
                    wide2d_keep(q, q->n - 1);
                {
                    struct wide2d_piece o = { (int16_t)l, (int16_t)u, (int16_t)r, (int16_t)d, (uint16_t)(q->n - 1) };
                    if (!q->np || memcmp(&o, &q->p[q->np - 1], sizeof(o)))      /* (not a quad's second triangle) */
                        q->p[q->np++] = o;
                }
            }
            continue;
        }
        if (op == (ex2 ? 0xdau : 0x01u)) {
            unsigned fl = ex2 ? (a & 0xff) ^ 1 : a >> 16 & 0xff;
            float m[4][4];
            wide2d_rmtx(s, s->seg(s->t, b), m);
            if (fl & (ex2 ? 4 : 1)) {
                if (fl & 2) memcpy(pj, m, sizeof(pj)); else wide2d_fmul(m, pj, pj);
                if (fabsf(pj[2][3]) > 1e-4f || fabsf(pj[3][3]) < 1e-4f)
                    break;                              /* (a perspective: not flat) */
            } else {
                if (fl & (ex2 ? 1 : 4)) {
                    if (ms == 8)
                        break;
                    memcpy(stk[ms++], mv, sizeof(mv));
                }
                if (fl & 2) memcpy(mv, m, sizeof(mv)); else wide2d_fmul(m, mv, mv);
            }
            dirty = 1;
        } else if (op == (ex2 ? 0xd8u : 0xbdu)) {
            int k = ex2 ? (int)(b / 64) : 1;
            if (k < 1 || (k > ms && !msp))
                break;
            if (k > ms) {                               /* (one pushed before the look ahead began: from the game's stack) */
                msp -= 64 * (uint32_t)(k - ms);
                ms = 0;
                wide2d_rmtx(s, msp, mv);
            } else {
                ms -= k;
                memcpy(mv, stk[ms], sizeof(mv));
            }
            dirty = 1;
        } else if (op == (ex2 ? 0xdeu : 0x06u)) {
            if (!(a >> 16 & 0xff)) {
                if (sp == 26)
                    break;
                st[sp++] = pc;
            }
            pc = s->seg(s->t, b);
        } else if (op == (ex2 ? 0xdfu : 0xb8u)) {
            if (!sp)
                break;
            pc = st[--sp];
        } else if ((op >= 0xe4 && op <= 0xe5) || op == 0xf6 || op == 0xff || (op >= 0xc8 && op <= 0xcf)
                   || (ex2 ? (op != 0 && op != 0x03 && op < 0xd7) || (op >= 0xdb && op <= 0xdd)
                           : (op != 0 && op < 0xb2) || (op == 0xb2 && s->gbi) || op == 0xbc))
            break;                                      /* (anything else that draws, a segment, a viewport, another microcode) */
    }
    q->i = 1;
    wide2d_judge(q, &w);
    for (int k = 0; k < q->np; k++) {                   /* a line down the picture's side, a matrix of its own: it stays at the side (Pokemon Stadium Kin Gin) */
        const struct wide2d_piece *p = &q->p[k];
        if ((k && p[-1].id == p->id) || (k + 1 < q->np && p[1].id == p->id) || (p->r - p->l) * 50 > W || (p->b - p->t) * 10 < (w.b - w.t) * 9)
            continue;
        if ((p->l <= w.l && p->r > w.l) || (p->r >= w.r && p->l < w.r))
            wide2d_keep(q, p->id);
    }
    return q->keep[0] & 1;
}
/* G_MODIFYVTX of a vertex's screen position (w1: x y in quarter pixels), wide2d_on(): the game places the corner itself, past every matrix
 * (Rat Attack's gauge, WCW Backstage Assault's menus). s->pc: the command after it. The run is read ahead up to a matrix, a viewport or
 * another colour image, and squeezed about the centre, but for corners at the picture's sides; one whose triangles cover most of the
 * picture and reach both sides is a page, and stays as it is. */
static inline uint32_t wide2d_modxy(const struct wide2d_src *s, uint32_t w0, uint32_t w1)
{
    struct wide2d_win w = wide2d_window();
    int x = (int16_t)(w1 >> 16);
    if (!s || wide2d_offscreen())
        return w1;
    if (g_w2s.mv_n > 0)
        g_w2s.mv_n--;
    else {
        int vx[80], vy[80], sp, ex2 = s->gbi == 2, n = 0, l = 32767, r = -32768;
        uint8_t ok[80] = { 0 };
        uint32_t st[26], pc = s->pc, a = w0, b = w1;
        double area = 0;
        for (sp = 0; sp < s->depth && sp < 18; sp++) st[sp] = s->ret[sp];
        for (int i = 0; i < 4000; i++) {
            unsigned op = a >> 24;
            uint32_t tw[2];
            int nt = 0;
            if (op == (ex2 ? 0x02u : 0xb2u)) {
                unsigned v = (a & 0xffff) / 2;
                if ((a >> 16 & 0xff) == 0x18 && v < 80) {
                    vx[v] = (int16_t)(b >> 16); vy[v] = (int16_t)b; ok[v] = 1; n++;
                    if (vx[v] < l) l = vx[v];
                    if (vx[v] > r) r = vx[v];
                }
            } else if (op == (ex2 ? 0x05u : 0xbfu)) tw[nt++] = ex2 ? a : b;
            else if (ex2 ? op == 0x06 || op == 0x07 : op == 0xb1) { tw[nt++] = a; tw[nt++] = b; }
            else if (op == (ex2 ? 0xdeu : 0x06u)) {
                if (!(a >> 16 & 0xff)) {
                    if (sp == 26)
                        break;
                    st[sp++] = pc;
                }
                pc = s->seg(s->t, b);
            } else if (op == (ex2 ? 0xdfu : 0xb8u)) {
                if (!sp)
                    break;
                pc = st[--sp];
            } else if (op == 0xff || (ex2 ? op == 0xd8 || (op >= 0xda && op <= 0xdd) : op == 0x01 || op == 0x03 || op == 0xbd || op == 0xbc))
                break;
            for (int k = 0; k < nt; k++) {
                unsigned p = (tw[k] >> 16 & 0xff) / 2, q = (tw[k] >> 8 & 0xff) / 2, u = (tw[k] & 0xff) / 2;
                if (p < 80 && q < 80 && u < 80 && ok[p] && ok[q] && ok[u])
                    area += fabs((double)(vx[q] - vx[p]) * (vy[u] - vy[p]) - (double)(vx[u] - vx[p]) * (vy[q] - vy[p])) / 2;
            }
            a = s->rd(s->t, pc); b = s->rd(s->t, pc + 4); pc += 8;
        }
        g_w2s.mv_n = n - 1;
        g_w2s.mv_keep = l <= w.l + 8 && r >= w.r - 8 && area * 10 >= 6.0 * (w.r - w.l) * (w.b - w.t);
    }
    if (g_w2s.mv_keep || x <= w.l + 4 || x >= w.r - 4)
        return w1;
    return (uint32_t)(uint16_t)wide2d_x(x, w.c) << 16 | (w1 & 0xffff);
}
/* A mask with a hole in it, over the whole picture (a circle that closes on the scene: Duck Dodgers, Sculptor's Cut), of one matrix: 8 or
 * more triangles from the picture's sides to the hole. What is clear of the sides (the hole's rim, what closes it) lies about the centre,
 * and every triangle at a side reaches it. Squeezed as a whole it leaves both sides open. */
static inline int wide2d_is_mask(const struct wide2d_run *q, int id)
{
    struct wide2d_win w = wide2d_window();
    int n = 0, all = 0, in[4] = { 32767, 32767, -32768, -32768 };
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < q->np; i++) {
            const struct wide2d_piece *p = &q->p[i];
            int at = (p->l <= w.l + 4) | (p->r >= w.r - 4) << 1 | (p->t <= w.t + 4) << 2 | (p->b >= w.b - 4) << 3;
            if (p->id != id)
                continue;
            if (!pass && !at) {
                if (p->l < in[0]) in[0] = p->l;
                if (p->t < in[1]) in[1] = p->t;
                if (p->r > in[2]) in[2] = p->r;
                if (p->b > in[3]) in[3] = p->b;
            } else if (pass && at) {
                if (in[2] > in[0] && p->b > w.t && p->t < w.b && p->r > w.l && p->l < w.r     /* (outside the picture nothing of it shows: a hole larger than it) */
                    && (p->l > in[2] + 48 || p->r < in[0] - 48 || p->t > in[3] + 48 || p->b < in[1] - 48))
                    return 0;
                all |= at; n++;
            }
        }
    return n >= 8 && (all & 3) == 3 && (in[2] <= in[0] || abs(in[0] + in[2] - w.l - w.r) * 10 <= w.r - w.l);
}
/* A frame of four pieces of one size, each with its own matrix and drawn one after the other, one in each corner of the picture and reaching
 * its sides there (the round corners of Donkey Kong 64's "DK TV"): squeezed each keeps its shape and stays in its corner. Returns how far this
 * one moves on after the squeeze, 10.2, 0 when it is none of four. */
static inline int wide2d_corner(const struct wide2d_run *q, int id)
{
    const struct wide2d_win w = wide2d_window();
    int box[7][4], at[7], W = w.r - w.l, H = w.b - w.t;
    if (id < 0)
        return 0;
    for (int k = 0; k < 7; k++) {
        int *o = box[k];
        o[0] = o[1] = 32767; o[2] = o[3] = -32768;
        for (int i = 0; i < q->np; i++) {
            const struct wide2d_piece *p = &q->p[i];
            if (p->id != id - 3 + k || p->r <= p->l || p->b <= p->t)
                continue;
            if (p->l < o[0]) o[0] = p->l;
            if (p->t < o[1]) o[1] = p->t;
            if (p->r > o[2]) o[2] = p->r;
            if (p->b > o[3]) o[3] = p->b;
        }
        at[k] = 0;
        if (o[2] <= o[0] || (o[2] - o[0]) * 6 < W || (o[2] - o[0]) * 2 > W + 16 || (o[3] - o[1]) * 4 < H || (o[3] - o[1]) * 3 > H * 2)
            continue;
        if ((o[0] <= w.l + 8) != (o[2] >= w.r - 8) && (o[1] <= w.t + 8) != (o[3] >= w.b - 8))
            at[k] = 1 << ((o[2] >= w.r - 8) * 2 + (o[3] >= w.b - 8));
    }
    for (int s = 0; s < 4; s++) {
        if ((at[s] | at[s + 1] | at[s + 2] | at[s + 3]) != 15)
            continue;
        int same = 1;
        for (int k = s + 1; k < s + 4; k++)
            same = same && abs(box[k][2] - box[k][0] - box[s][2] + box[s][0]) <= 8 && abs(box[k][3] - box[k][1] - box[s][3] + box[s][1]) <= 8;
        if (same)
            return at[3] > 3 ? box[3][2] - wide2d_x(box[3][2], w.c) : box[3][0] - wide2d_x(box[3][0], w.c);
    }
    return 0;
}
/* its vertices, mp being squeezed: one at or outside the picture's sides stays where it was, the hole's (inside) are squeezed, less and less
 * from 0.6 of the way to the side on, so that the hole's edge doesn't jump. The new model X. */
static inline int16_t wide2d_mask_x(const struct f3d_mtx *mp, int16_t x, int16_t y, int16_t z)
{
    struct wide2d_win w = wide2d_window();
    double o[4], k = g_wide_k / 65536.0, sx = abs(g_w2s.vp_sx), a, py, half, to, nx;
    for (int c = 0; c < 4; c++)
        o[c] = (x * (double)wide_mtx_get(mp, 0, c) + y * (double)wide_mtx_get(mp, 1, c) + z * (double)wide_mtx_get(mp, 2, c) + wide_mtx_get(mp, 3, c)) / 65536.0;
    if (o[3] <= 0 || sx < 1 || !wide_mtx_get(mp, 0, 0) || abs(wide_mtx_get(mp, 0, 1)) > abs(wide_mtx_get(mp, 0, 0)) / 64)
        return x;
    a = o[0] / o[3] * sx / k;                           /* (from the viewport's centre, as the game has it) */
    py = g_w2s.vp_ty - o[1] / o[3] * g_w2s.vp_sy;
    half = a < 0 ? g_w2s.vp_tx - w.l : w.r - g_w2s.vp_tx;
    nx = fabs(a);
    if (half < 1 || nx >= half - 4 || py <= w.t + 4 || py >= w.b - 4)
        to = nx;
    else
        to = nx <= 0.6 * half ? k * nx : k * 0.6 * half + (nx - 0.6 * half) * (1 - 0.6 * k) / 0.4;
    nx = x + (a < 0 ? -1 : 1) * (to - k * nx) / sx * o[3] / (wide_mtx_get(mp, 0, 0) / 65536.0);
    return nx > 32767 ? 32767 : nx < -32768 ? -32768 : (int16_t)lrint(nx);
}
#define wide2d_mask_in(mp, in, n) do { for (unsigned i_ = 0; i_ < (n); i_++) (in)[i_].x = wide2d_mask_x((const struct f3d_mtx *)(const void *)(mp), (in)[i_].x, (in)[i_].y, (in)[i_].z); } while (0)
/* a rectangle that copies the picture (or an image as wide as it) to where it already is: S follows X, one texel a pixel */
static inline int wide2d_is_copy(uint32_t w1, uint32_t h1, int dsdx_px)
{
    int xl = (int)(w1 >> 12 & 0xfff), s = (int16_t)(h1 >> 16), src = (int)(g_w2s.ti_w0 & 0xfff) + 1;
    return g_w2s.ti_w0 && src == g_w2s.cw && dsdx_px == 1024 && abs(s / 8 - xl) <= 4;
}
/* a strip down the picture's side: its border */
static inline int wide2d_is_side(const struct wide2d_win *w, int xl, int yl, int xh, int yh)
{
    int W = w->r - w->l;
    if (yl > yh && yl >= 0xf00)                         /* (one that starts above the picture: the field has no sign) */
        yl -= 0x1000;
    if ((xl <= w->l || xh >= w->r) && (xh - xl) * 20 <= W && (yh - yl) * 2 >= w->b - w->t)      /* (a narrow one right at the edge can be shorter) */
        return 1;
    return (yh - yl) * 10 >= (w->b - w->t) * 8 && (xh <= w->l + W * 12 / 100 || xl >= w->r - W * 12 / 100);
}

/* a task's start. A squeezed orthographic matrix left by the last task (F3DEX2 has no end hook: the outermost G_ENDDL hands over)
 * is no longer current: the game's own othermode goes back to the RDP at this task's first command. */
static inline void wide2d_task_begin(void)
{
    if (!g_wide_k)                                      /* (off, or paused: armlet_wide_pause) */
        return;
#ifdef WIDE_TRACE
    g_wide_tr++;
#endif
    if (g_wide2d_cur)
        g_w2s.world = g_w2s.ca;
    g_wide2d_cur = 0;
    g_w2s.fw[1] = g_w2s.fw[0];
    memcpy(g_w2s.win[1], g_w2s.win[0], sizeof(g_w2s.win[0]));
    memset(g_w2s.win[0], 0, sizeof(g_w2s.win[0]));
    memcpy(g_w2s.bar[1], g_w2s.bar[0], sizeof(g_w2s.bar[0]));
    memset(g_w2s.bar[0], 0, sizeof(g_w2s.bar[0]));
    g_w2s.fw[0] = g_w2s.cw >= W2_FW_MIN && g_w2s.cw <= W2_FW_MAX ? g_w2s.cw : 0;
    g_w2s.rr.i = g_w2s.rr.n = g_w2s.fr.i = g_w2s.fr.n = g_w2s.mv_n = 0;
    g_w2s.hud.n = g_w2s.hud.marker = g_w2s.hud.left = 0;
    g_w2s.hud.cover = g_w2s.hud.hearts = g_w2s.hud.buttons = g_w2s.hud.map = g_w2s.hud.ammo = 0;
    g_w2s.hud.anchor = g_w2s.hud.split = 0;
    g_w2s.edx = g_w2s.zs[0] = g_w2s.zs[1] = 0;
    g_w2s.fx = 0;
    g_w2s.sm[2] = g_w2s.bx[2] = g_w2s.lr[2] = g_w2s.bd[1] = g_w2s.lt[0] = g_w2s.ln = 0;
    for (int i = 0; i < 2; i++) {
        if (g_w2s.pn[i].pair) g_w2s.pn[i].pair--;
        g_w2s.pn[i].age++;
    }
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
    g_ortho_pending = g_w2s.mask = 0;
    if (g_sq2d) {
        g_sq2d = 0;
        g_om_restore = 1;
    }
    if (!persp)
        g_ortho_pending = 1;
    else if (g_w2s.psq)
        g_ortho_pending = 2;
}
#define wide2d_recompute(pj) wide2d_recompute_(wide_is_perspective((const struct f3d_mtx *)(const void *)(pj)))

/* a batch comes: 1 when it must be looked at (the first one after an orthographic recompute; after a squeezed camera's the first, and the
 * ones after it while all of it faces the camera: g_ortho_pending 2, then 3; 4 while the squeeze is taken back) */
static inline int wide2d_pending(unsigned n)
{
    if ((g_ortho_pending == 2 || g_ortho_pending == 3) && (n < 4 || n > 32))
        return 0;
    return g_ortho_pending;
}
/* A rectangle placed in the 3D scene so that it fills the 4:3 picture to its sides (Pokemon Snap's fade to black): it fills the wide one
 * too, also when it goes on past the top or the bottom (Perfect Dark's blurred picture behind its menus, three copies of it: one is moved
 * to the right and ends at 0.9798 on the left, 1.04 on the right). mp is squeezed. */
static inline int wide2d_cover3d(const struct f3d_mtx *mp, const double (*v)[3], unsigned n)
{
    double k = g_wide_k / 65536.0, w0 = 0, lo = 0, hi = 0, in = 2;
    int seen = 0;
    if (g_ortho_pending == 4)                           /* (mp has the squeeze taken back) */
        k = 1;
    if (n != 4)
        return 0;
    for (unsigned i = 0; i < 4; i++) {
        double o[4];
        for (int c = 0; c < 4; c++) {
            o[c] = wide_mtx_get(mp, 3, c) / 65536.0;
            for (int r = 0; r < 3; r++) o[c] += v[i][r] * wide_mtx_get(mp, r, c) / 65536.0;
        }
        if (o[3] <= 0 || (i && fabs(o[3] - w0) > 0.005 * w0))
            return 0;
        w0 = o[3];
        o[0] /= o[3] * k; o[1] /= o[3];
        if (o[0] < lo) lo = o[0];
        if (o[0] > hi) hi = o[0];
        if (fabs(o[0]) < in) in = fabs(o[0]);
        if (fabs(o[0]) < 0.975 || fabs(o[0]) > 1.05 || fabs(o[1]) < 0.97 || fabs(o[1]) > 1.3)
            return 0;
        seen |= 1 << ((o[0] > 0) * 2 + (o[1] > 0));
    }
    return seen == 15 && (in >= 0.98 || hi - lo >= 2.0);
}

/* A backdrop of shading alone, a grid of corners at one distance over the whole 4:3 picture or all of it but a narrow border (Robotron 64's moving colours, ends
 * at 0.95): it has no shape to keep, so it stays as wide as the picture, with a depth test too. wide_shape.h looks for the same. mp is squeezed. */
static inline int wide2d_shade3d(const struct f3d_mtx *mp, const double (*v)[3], unsigned n, const struct wide2d_src *s)
{
    const double k = g_ortho_pending == 4 ? 1 : g_wide_k / 65536.0;
    double c[4][4];
    if (!s || n < WIDE_SHADE_N || !g_cc_seen || !wide_shade_cc(g_cc0, g_cc1))
        return 0;
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) c[i][j] = wide_mtx_get(mp, i, j) / 65536.0 / (j ? 1 : k);
    return wide_shade_grid((const double (*)[4])c, v, n, s->rd, s->t, s->pc, s->gbi);
}

/* A piece without a depth test that faces the camera, from one side of what the 4:3 picture shows to the other: a band or a shade placed in the
 * scene (FIFA 99's demo banner, Chameleon Twist's pause): a background, as a flat piece of the picture's width is. -1: it doesn't face the
 * camera. */
static inline int wide2d_band3d(const struct f3d_mtx *mp, const double (*v)[3], unsigned n)
{
    const double k = g_ortho_pending == 4 ? 1 : g_wide_k / 65536.0;
    const struct wide2d_win w = wide2d_window();
    double w0 = 0, lo = 0, hi = 0, side = 0.98, e;
    for (unsigned i = 0; i < n; i++) {
        double x = wide_mtx_get(mp, 3, 0) / 65536.0, q = wide_mtx_get(mp, 3, 3) / 65536.0;
        for (int r = 0; r < 3; r++) { x += v[i][r] * wide_mtx_get(mp, r, 0) / 65536.0; q += v[i][r] * wide_mtx_get(mp, r, 3) / 65536.0; }
        if (q <= 0 || (i && fabs(q - w0) > 0.005 * w0))
            return -1;
        w0 = q;
        x /= q * k;
        if (-x > lo) lo = -x;
        if (x > hi) hi = x;
    }
    if (g_om_seen && (g_oml & 0x30))
        return 0;
    if (g_w2s.vp_sx > 0) {                              /* (the scissors drawn under: a picture with a border of its own) */
        e = (double)(w.r - w.c) / g_w2s.vp_sx;
        if (e > 0.8 && e < side) side = e - 0.005;
    }
    return lo >= side && hi >= side && lo <= 1.3 && hi <= 1.3 && fabs(lo - hi) < 0.03;
}

/* Many vertices loaded at once, and the triangles up to the next load use only 4 of them (F-Zero X's sky, 4 of 28): those 4 into q. Only
 * without depth, and with 4 of them at or past the picture's corners (most batches end there). */
static inline int wide2d_used4(const struct f3d_mtx *mp, const double (*v)[3], unsigned n, const struct wide2d_src *s, double (*q)[3])
{
    const double k = g_ortho_pending == 4 ? 1 : g_wide_k / 65536.0;
    const int ex2 = s && s->gbi == 2;
    uint32_t pc, st[4], a;
    uint64_t use = 0;
    int out = 0, sp = 0, v0, m = 0;
    if (!s || s->no_dl || n <= 4 || n > 32 || !g_om_seen || (g_oml & 0x30))
        return 0;
    for (unsigned i = 0; i < n; i++) {
        double o[4];
        for (int c = 0; c < 4; c++) {
            o[c] = wide_mtx_get(mp, 3, c) / 65536.0;
            for (int r = 0; r < 3; r++) o[c] += v[i][r] * wide_mtx_get(mp, r, c) / 65536.0;
        }
        out += o[3] > 0 && fabs(o[0]) >= 0.98 * k * o[3] && fabs(o[0]) <= 1.3 * k * o[3] && fabs(o[1]) >= 0.97 * o[3];
    }
    if (out < 4)
        return 0;
    pc = s->pc;
    a = s->rd(s->t, pc);
    if (a >> 24 != (ex2 ? 0x01u : 0x04u))
        return 0;
    v0 = ex2 ? (int)(a & 0xff) / 2 - (int)n : s->gbi ? (int)(a >> 16 & 0xff) / 2 : (int)(a >> 16 & 15);
    for (int i = 0; i < 96; i++) {
        uint32_t w[2], b;
        int nw = 0;
        pc += 8;
        a = s->rd(s->t, pc); b = s->rd(s->t, pc + 4);
        const unsigned op = a >> 24;
        if (ex2 ? op == 0x05 : op == 0xbf) w[nw++] = ex2 ? a : b;
        else if (ex2 ? op == 0x06 || op == 0x07 : s->gbi && op == 0xb1) { w[nw++] = a; w[nw++] = b; }
        else if (op == (ex2 ? 0xdeu : 0x06u)) {
            if (!(a >> 16 & 0xff)) {
                if (sp == 4) return 0;
                st[sp++] = pc;
            }
            pc = s->seg(s->t, b) - 8;
        } else if (op == (ex2 ? 0xdfu : 0xb8u)) {
            if (!sp) break;
            pc = st[--sp];
        } else if (ex2 ? op == 0x01 || op == 0xda || op == 0xd8 : op == 0x04 || op == 0x01 || op == 0xbd) break;
        else if (ex2 ? op >= 0x02 && op <= 0x04 : op == 0xb5 || op == 0xb2) return 0;
        for (int j = 0; j < nw; j++)
            for (int c = 0; c < 3; c++) {
                const int x = (int)(w[j] >> (16 - 8 * c) & 0xff) / (s->gbi ? 2 : 10) - v0;
                if (x < 0 || x >= (int)n) return 0;
                use |= (uint64_t)1 << x;
            }
    }
    for (unsigned i = 0; i < n; i++)
        if (use >> i & 1) {
            if (m == 4) return 0;
            memcpy(q[m++], v[i], sizeof(q[0]));
        }
    return m == 4;
}

/* Many vertices loaded at once, and the first piece drawn with them is a quad that fills the 4:3 picture, without depth, with others after it (F-Zero
 * X with two players: the sky, then the haze above and below the track): that quad's 4 vertices, one bit each, or 0. */
static inline uint32_t wide2d_cover4(const struct f3d_mtx *mp, const double (*v)[3], unsigned n, const struct wide2d_src *s)
{
    uint32_t pc, st[4], a, b, use = 0;
    double q[4][3];
    int sp = 0, v0, m = 0;
    if (!s || s->no_dl || s->gbi != 2 || n <= 4 || n > 32 || !g_om_seen || (g_oml & 0x30))
        return 0;
    pc = s->pc;
    a = s->rd(s->t, pc);
    if (a >> 24 != 0x01u)
        return 0;
    v0 = (int)(a & 0xff) / 2 - (int)n;
    for (int i = 0; i < 32; i++) {
        pc += 8;
        a = s->rd(s->t, pc); b = s->rd(s->t, pc + 4);
        const unsigned op = a >> 24;
        if (op == 0x06 || op == 0x07) {
            for (int c = 0; c < 6; c++) {
                const int x = (int)((c < 3 ? a : b) >> (16 - 8 * (c % 3)) & 0xff) / 2 - v0;
                if (x < 0 || x >= (int)n) return 0;
                use |= 1u << x;
            }
            break;
        }
        if (op == 0xde) {
            if (!(a >> 16 & 0xff)) {
                if (sp == 4) return 0;
                st[sp++] = pc;
            }
            pc = s->seg(s->t, b) - 8;
        } else if (op == 0xdf) {
            if (!sp) return 0;
            pc = st[--sp];
        } else if (op <= 0x05 || op == 0xda || op == 0xd8 || op == 0xe4 || op == 0xe5)
            return 0;
    }
    for (unsigned i = 0; i < n; i++)
        if (use >> i & 1) {
            if (m == 4) return 0;
            memcpy(q[m++], v[i], sizeof(q[0]));
        }
    return m == 4 && wide2d_cover3d(mp, (const double (*)[3])q, 4) ? use : 0;
}
/* a vertex moved along the picture's width alone, so that the squeezed mp puts it where the game had it: clip Y and W stay as they are */
static inline void wide2d_unsqueeze(const struct f3d_mtx *mp, int16_t *x, int16_t *y, int16_t *z)
{
    double c[3][3], o = wide_mtx_get(mp, 3, 0) / 65536.0, d[3], det;    /* (rows: clip x, y, w) */
    const double p[3] = { *x, *y, *z };
    for (int r = 0; r < 3; r++) {
        c[0][r] = wide_mtx_get(mp, r, 0) / 65536.0; c[1][r] = wide_mtx_get(mp, r, 1) / 65536.0; c[2][r] = wide_mtx_get(mp, r, 3) / 65536.0;
        o += p[r] * c[0][r];
    }
    d[0] = c[1][1] * c[2][2] - c[1][2] * c[2][1];
    d[1] = c[1][2] * c[2][0] - c[1][0] * c[2][2];
    d[2] = c[1][0] * c[2][1] - c[1][1] * c[2][0];
    det = c[0][0] * d[0] + c[0][1] * d[1] + c[0][2] * d[2];
    if (fabs(det) < 1e-9)
        return;
    o *= (65536.0 / g_wide_k - 1) / det;
    for (int r = 0; r < 3; r++) {
        d[r] = p[r] + o * d[r];
        if (d[r] < -32768 || d[r] > 32767)
            return;
    }
    *x = (int16_t)lrint(d[0]); *y = (int16_t)lrint(d[1]); *z = (int16_t)lrint(d[2]);
}
#define wide2d_cover_in(mp, in, n) do { for (unsigned i_ = 0; i_ < (n) && i_ < 32; i_++) { if (g_w2s.cov >> i_ & 1) \
    wide2d_unsqueeze((const struct f3d_mtx *)(const void *)(mp), &(in)[i_].x, &(in)[i_].y, &(in)[i_].z); } \
    g_w2s.cov = 0; } while (0)

/* A see-through picture that faces the camera, its middle the 4:3 picture's, almost as wide as that and off its top or bottom (Mario Party's rules pages:
 * the mist in front of the players): it lies over the picture, so it stays as wide as it, though it has a depth test. */
static inline int wide2d_mist(const struct f3d_mtx *mp, const double (*v)[3], unsigned n)
{
    const double k = g_ortho_pending == 4 ? 1 : g_wide_k / 65536.0;
    double x1 = 0, y0 = 1e9, y1 = -1e9;
    int seen = 0;
    if (n != 4 || !g_om_seen || (g_oml & 0x4030) != 0x4010)
        return 0;
    for (unsigned i = 0; i < 4; i++) {
        double o[4];
        for (int c = 0; c < 4; c++) {
            o[c] = wide_mtx_get(mp, 3, c) / 65536.0;
            for (int r = 0; r < 3; r++) o[c] += v[i][r] * wide_mtx_get(mp, r, c) / 65536.0;
        }
        if (o[3] <= 0)
            return 0;
        o[0] /= o[3] * k; o[1] /= o[3];
        if (i && fabs(fabs(o[0]) - x1) > 0.004)
            return 0;
        if (!i) x1 = fabs(o[0]);
        if (o[1] < y0) y0 = o[1];
        if (o[1] > y1) y1 = o[1];
        seen |= 1 << (o[0] > 0);
    }
    return seen == 3 && x1 >= 0.95 && x1 <= 1.05 && (y0 <= -0.97) != (y1 >= 0.97) && y1 - y0 > 0.3;
}

/* A sky of one flat panel drawn twice, edge to edge, and moved along as the view turns (Vigilante 8, Star Fox 64): the two just cover the 4:3 picture, so
 * they stay as wide as it. The same vertices at the same distance, without depth, 1.2 to 2.5 half pictures wide (one in 4
 * vertices by the two corners they share: the view may lean); known from the second of
 * them on, and in the next pictures from the first. */
static inline int wide2d_panel(const struct f3d_mtx *mp, const double (*v)[3], unsigned n, const struct wide2d_src *s)
{
    const double k = g_ortho_pending == 4 ? 1 : g_wide_k / 65536.0;
    double w0 = 0, x0 = 1e9, x1 = -1e9, y0 = 1e9, y1 = -1e9;
    uint32_t a;
    const int four = n == 4;
    float p[4][2];
    int same = 0;
    if (!s || s->no_dl || (n < 12 && n != 4) || !g_om_seen || (g_oml & 0x30) || s->rd(s->t, s->pc) >> 24 != (s->gbi == 2 ? 0x01u : 0x04u))
        return 0;
    for (unsigned i = 0; i < n; i++) {
        double o[4];
        for (int c = 0; c < 4; c++) {
            o[c] = wide_mtx_get(mp, 3, c) / 65536.0;
            for (int r = 0; r < 3; r++) o[c] += v[i][r] * wide_mtx_get(mp, r, c) / 65536.0;
        }
        if (o[3] <= 0 || (i && fabs(o[3] - w0) > 0.005 * w0))
            return 0;
        w0 = o[3];
        o[0] /= o[3] * k; o[1] /= o[3];
        if (four) { p[i][0] = (float)o[0]; p[i][1] = (float)o[1]; }
        if (o[0] < x0) x0 = o[0];
        if (o[0] > x1) x1 = o[0];
        if (o[1] < y0) y0 = o[1];
        if (o[1] > y1) y1 = o[1];
    }
    if (x1 - x0 < 1.2 || x1 - x0 > 2.5 || y1 - y0 < 0.5)
        return 0;
    a = s->rd(s->t, s->pc + 4);
    for (int i = 0; four && i < 16; i++)
        same += fabsf(p[i >> 2][0] - g_w2s.pn[1].q[i & 3][0]) < 0.02f && fabsf(p[i >> 2][1] - g_w2s.pn[1].q[i & 3][1]) < 0.02f;
    if (g_w2s.pn[four].at == a && !g_w2s.pn[four].age && fabs(g_w2s.pn[four].w - w0) <= 0.005 * w0 && (four ? same == 2
        : fabs(g_w2s.pn[0].y0 - y0) < 0.02 && fabs(g_w2s.pn[0].y1 - y1) < 0.02 && (fabs(g_w2s.pn[0].x1 - x0) < 0.02 || fabs(g_w2s.pn[0].x0 - x1) < 0.02)))
        g_w2s.pn[four].pair = 8;
    else if (g_w2s.pn[four].at != a)
        g_w2s.pn[four].pair = 0;
    g_w2s.pn[four].at = a; g_w2s.pn[four].age = 0; g_w2s.pn[four].w = (float)w0;
    g_w2s.pn[four].x0 = (float)x0; g_w2s.pn[four].x1 = (float)x1; g_w2s.pn[four].y0 = (float)y0; g_w2s.pn[four].y1 = (float)y1;
    if (four) memcpy(g_w2s.pn[1].q, p, sizeof(p));
    return g_w2s.pn[four].pair > 0;
}

/* the first batch after an orthographic recompute: 1 when the product mp is to be squeezed (then g_sq2d is set); v = model x y z */
/* a 2D batch all of it past one side of the 4:3 picture: left as it is, it stays past the wide one's side too, where a squeeze would bring it in */
static inline int wide2d_parked(const struct f3d_mtx *mp, const double (*v)[3], unsigned n)
{
    int left = 0, right = 0;
    for (unsigned i = 0; i < n; i++) {
        double x = wide_mtx_get(mp, 3, 0) / 65536.0, w = wide_mtx_get(mp, 3, 3) / 65536.0;
        for (int r = 0; r < 3; r++) {
            x += v[i][r] * wide_mtx_get(mp, r, 0) / 65536.0;
            w += v[i][r] * wide_mtx_get(mp, r, 3) / 65536.0;
        }
        if (w <= 0) return 0;
        left += x < -1.001 * w; right += x > 1.001 * w;
    }
    return n && (left == (int)n || right == (int)n);
}

static inline int wide2d_batch0(const struct f3d_mtx *mp, const double (*v)[3], unsigned n, const struct wide2d_src *src)
{
    double mn = 1e30, mx = -1e30;
    int past = 0, in, big, d = 0;
    unsigned i;
    g_w2s.cov = 0;
    if (!g_ortho_pending)
        return 0;
    g_w2s.bk = g_wide_k;
    if (g_ortho_pending >= 2) {
        double q[4][3];
        if (!g_wide_vt && wide2d_used4(mp, v, n, src, q)) { v = (const double (*)[3])q; n = 4; }
        const int band = g_wide_vt ? -1 : wide2d_band3d(mp, v, n), full = band >= 0 && (wide2d_panel(mp, v, n, src) || band || wide2d_cover3d(mp, v, n) || wide2d_mist(mp, v, n) || wide2d_shade3d(mp, v, n, src)), was = g_ortho_pending;
        if (!full && !g_wide_vt && (g_w2s.cov = wide2d_cover4(mp, v, n, src)) != 0)
            g_w2.cover3d++;
        g_ortho_pending = full ? 4 : band < 0 ? 0 : 3;
        if (full == (was == 4))
            return 0;
        if (full) {
            g_w2s.bk = (int32_t)(((int64_t)65536 * 65536 + g_wide_k - 1) / g_wide_k);   /* (the squeeze taken back) */
            g_w2.cover3d++;
        }
        return 1;
    }
    g_ortho_pending = 0;
    if (!wide2d_on() || wide2d_offscreen())
        return 0;
    wide2d_commit();
    in = wide2d_inset(g_w2s.vp_sx, g_w2s.vp_tx, &d);
    if (in < 0)
        return 0;
    big = in && g_w2s.vp_sx > 660;                      /* (a view wider than the picture, its centre elsewhere: Cruis'n USA's 2D, 1024 wide about x = 20) */
    if (in && !big) {                                   /* (a small view: all of it goes with the squeeze) */
        g_wide_vt = d;
        g_w2.ortho_sq++;
        g_sq2d = 1;
        return 1;
    }
    if (g_wide_park && wide2d_parked(mp, v, n)) {
        g_w2.ortho_full++;
        return 0;
    }
    in = wide2d_flat(src);
    if (in > 0) {
        g_w2.ortho_full++;
        return 0;
    }
    if (!in || big) {                                   /* (all of it seen: what slides in from the side is squeezed on its way too) */
        if (big)
            g_wide_vt = d;
        else
            g_w2s.mask = wide2d_is_mask(&g_w2s.fr, g_w2s.fr.i - 1);
        if (!big && !g_w2s.mask && (d = wide2d_corner(&g_w2s.fr, g_w2s.fr.i - 1)) != 0)
            g_wide_vt = d;
        g_w2.ortho_sq++;
        g_sq2d = 1;
        return 1;
    }
    double y0 = 1e30, y1 = -1e30;
    for (i = 0; i < n; i++) {                           /* the first batch alone */
        double cx = 0, cw = 0, cy = 0;
        for (int r = 0; r < 4; r++) {
            double c = r < 3 ? v[i][r] : 1.0;
            cx += c * wide_mtx_get(mp, r, 0) / 65536.0;
            cw += c * wide_mtx_get(mp, r, 3) / 65536.0;
            cy += c * wide_mtx_get(mp, r, 1) / 65536.0;
        }
        if (cw <= 0) { past = 1; continue; }
        cx /= cw; cy /= cw;
        if (cy < y0) y0 = cy;
        if (cy > y1) y1 = cy;
        if (cx < mn) mn = cx;
        if (cx > mx) mx = cx;
        if (cx < -1.001 || cx > 1.001) past = 1;
    }
    /* (a whole column of corners right on the picture's side: a grid loaded column by column, Mickey's Speedway USA's shade behind its pause question) */
    if (past || (mn < -0.9 && mx > 0.9) || (n >= 4 && mx - mn < 0.002 && fabs(fabs(mn) - 1) < 0.002 && y1 - y0 > 0.5)) {
        g_w2.ortho_full++;
        return 0;
    }
    g_w2.ortho_sq++;
    g_sq2d = 1;
    return 1;
}
static inline int wide2d_batch_(const struct f3d_mtx *mp, const double (*v)[3], unsigned n, const struct wide2d_src *src)
{
#ifdef WIDE_TRACE
    const int pend = g_ortho_pending, r = wide2d_batch0(mp, v, n, src);
    if (pend) {
        double lo[2] = { 1e9, 1e9 }, hi[2] = { -1e9, -1e9 }, wl = 1e9, wh = -1e9;
        for (unsigned i = 0; i < n; i++) {
            double o[4];
            for (int c = 0; c < 4; c++) {
                o[c] = wide_mtx_get(mp, 3, c) / 65536.0;
                for (int k = 0; k < 3; k++) o[c] += v[i][k] * wide_mtx_get(mp, k, c) / 65536.0;
            }
            if (o[3] < wl) wl = o[3];
            if (o[3] > wh) wh = o[3];
            for (int c = 0; c < 2 && o[3] > 0; c++) { if (o[c] / o[3] < lo[c]) lo[c] = o[c] / o[3]; if (o[c] / o[3] > hi[c]) hi[c] = o[c] / o[3]; }
        }
        WIDE_TR("batch %s n %u x %.3f..%.3f y %.3f..%.3f w %.1f..%.1f om %08x %08x cc %08x view %d %d -> %s", pend >= 2 ? "3d" : "flat", n, lo[0], hi[0], lo[1], hi[1], wl, wh, g_omh, g_oml, g_cc0, g_w2s.vp_sx, g_w2s.vp_tx, pend >= 2 ? g_ortho_pending == 4 ? "left full" : "as the scene" : r ? "squeezed" : "full");
    }
    return r;
#else
    return wide2d_batch0(mp, v, n, src);
#endif
}
#define wide2d_batch(mp, v, n, src) wide2d_batch_((const struct f3d_mtx *)(const void *)(mp), (v), (n), (src))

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
    g_w2s.vw[2] = 0; g_w2s.scr = 0;
}

/* the game's scissor cuts the view loaded last at that view's own sides, and the view is one player's part of the picture w */
static inline int wide2d_own_cut(const struct wide2d_win *w)
{
    const int l = (int)(g_w2s.sc0 >> 12 & 0xfff), r = (int)(g_w2s.sc1 >> 12 & 0xfff), vl = g_w2s.vw[0], vr = g_w2s.vw[2], vc = (vl + vr) / 2;
    int d;
    return vr > 0 && r > l && l >= vl - 8 && r <= vr + 8 && (l - vl) * 10 <= vr - vl && (vr - r) * 10 <= vr - vl && abs(vc - w->c) * 100 > 3 * (w->r - w->l) && !wide2d_inset((vr - vl) / 2, vc, &d);
}

/* A room looked for beyond the picture's sides (Donkey Kong 64) has a scissor that goes past them: a left side below 0 wraps in the RDP's 12 bits
 * and cuts everything. It is kept as it was meant, up to 40 pixels outside, and cut to the view drawn (the image, before one is known). */
static inline void wide2d_outside(uint32_t *w0, uint32_t *w1)
{
    const int cw = g_w2s.cw * 4, r0 = (int)(*w1 >> 12 & 0xfff);
    int l = (int)(*w0 >> 12 & 0xfff), r = r0, a = 0, b = cw;
    g_w2s.sc_out = 0;
    if (l >= 0x1000 - 160 && r < l)
        l -= 0x1000;
    if (cw < 1024 || (l >= 0 && r <= cw + 8) || r > cw + 164 || r <= 0)
        return;
    if (g_w2s.vp_sx && g_w2s.vp_tx - abs(g_w2s.vp_sx) >= 0 && g_w2s.vp_tx + abs(g_w2s.vp_sx) <= cw) {
        a = g_w2s.vp_tx - abs(g_w2s.vp_sx); b = g_w2s.vp_tx + abs(g_w2s.vp_sx);
    }
    g_w2s.sc_out = 1; g_w2s.sc_l = l; g_w2s.sc_r = r;
    l = l < a ? a : l; r = r > b ? b : r;
    if (l > r) l = r;
    *w0 = (*w0 & 0xff000fffu) | (uint32_t)l << 12;
    *w1 = (*w1 & 0xff000fffu) | (uint32_t)r << 12;
}

/* an RDP command of a picture drawn at 4:3 while N64_WIDE is set: its game may look for rooms as far as a wide one goes all the same */
static inline void wide2d_plain(uint32_t *w0, uint32_t *w1)
{
    if (*w0 >> 24 == 0xff)
        g_w2s.cw = (int)(*w0 & 0xfff) + 1;
    else if (*w0 >> 24 == 0xed)
        wide2d_outside(w0, w1);
}

/* a viewport loaded in such a picture (scale and translation, 10.2): a scissor before the next matrix is cut to this one (two players' views before it) */
static inline void wide2d_plain_view(int sx, int sy, int tx, int ty)
{
    g_w2s.vp_sx = sx; g_w2s.vp_sy = sy; g_w2s.vp_tx = tx; g_w2s.vp_ty = ty;
}

/* the scissor for the RDP: an edge inside the picture moves with the squeeze (a 3D scissor too: GoldenEye clips each room to its door),
 * one at or near the picture's side stays (a scissor too wide cuts nothing) */
static inline void wide2d_scissor_eff(uint32_t *e0, uint32_t *e1)
{
    int l = (int)(g_w2s.sc0 >> 12 & 0xfff), r = (int)(g_w2s.sc1 >> 12 & 0xfff);
    *e0 = g_w2s.sc0; *e1 = g_w2s.sc1;
    if (!wide2d_on() || wide2d_offscreen() || (r <= l && !g_w2s.sc_out) || g_w2s.sc_as)
        return;
    {
        struct wide2d_win w = wide2d_window();
        int W, d, pl = g_w2s.vp_tx - abs(g_w2s.vp_sx), pr = g_w2s.vp_tx + abs(g_w2s.vp_sx);
        if (abs(g_w2s.vp_tx - w.c) * 100 > 3 * (w.r - w.l) && !wide2d_inset(g_w2s.vp_sx, g_w2s.vp_tx, &d) && l >= pl - 8 && r <= pr + 8) {
            w.l = pl; w.r = pr; w.c = g_w2s.vp_tx;      /* (a player's part of the picture: its 3D is squeezed about its own centre) */
        }
        else if (wide2d_own_cut(&w)) {                  /* (or the view loaded since the last matrix, cut at its own sides: Tony Hawk's Pro Skater 3, Duke Nukem - Zero Hour) */
            w.l = g_w2s.vw[0]; w.r = g_w2s.vw[2]; w.c = (w.l + w.r) / 2;
        }
        if (g_w2s.sc_out) {                             /* (its real sides squeezed, no further than the view) */
            int a = wide2d_x(g_w2s.sc_l, w.c) & ~3, b = (wide2d_x(g_w2s.sc_r, w.c) + 3) & ~3;
            if (a < w.l) a = w.l;
            if (b > w.r) b = w.r;
            if (a > b) a = b;
            *e0 = (*e0 & 0xff000fffu) | (uint32_t)a << 12;
            *e1 = (*e1 & 0xff000fffu) | (uint32_t)b << 12;
            g_w2.scissor_sq++;
            return;
        }
        if (wide2d_inner(&w) && l <= pl + 8 && r >= pr - 8)
            return;
        W = w.r - w.l;
        /* (a narrow one is a view placed in the picture: both its sides move, unless one lies at the picture's edge) */
        d = (r - l) * 10 < W * 6 && !g_wide_bd ? 50 : 10;                 /* (a board opens from its own side) */
        if (l > w.l + W / d) {                          /* (outwards to a whole pixel) */
            int n = wide2d_x(l, w.c) & ~3;
            *e0 = (*e0 & 0xff000fffu) | (uint32_t)(n < 0 ? 0 : n) << 12;
        }
        if (r < w.r - W / d) {
            int n = (wide2d_x(r, w.c) + 3) & ~3;
            *e1 = (*e1 & 0xff000fffu) | (uint32_t)(n > 0xfff ? 0xfff : n) << 12;
        }
        /* The small action viewport has its own clip rectangle. Move both
         * edges with the label, preserving the normal squeeze and rounding. */
        if (g_wide_hud == W2_HUD_OCARINA && g_w2s.hud.buttons && !g_w2s.hud.cover &&
            l >= 700 && l <= 780 && r >= 884 && r <= 964 && (*e1 & 4095) <= 256) {
            *e0 += (uint32_t)g_w2s.hud.buttons << 12;
            *e1 += (uint32_t)g_w2s.hud.buttons << 12;
        }
        if (*e0 != g_w2s.sc0 || *e1 != g_w2s.sc1)
            g_w2.scissor_sq++;
    }
}

/* a turned or scaled sprite from l to r (quarter pixels): 1 it is squeezed, *c about this centre; 0 it stays, as it covers the picture from side to side (or the frame has no 2D rule) */
static inline int wide2d_sprite(int l, int r, int *c)
{
    struct wide2d_win w;
    if (!wide2d_on() || wide2d_offscreen())
        return 0;
    w = wide2d_window();
    *c = w.c;
    return w.r > w.l && !(l <= w.l + 4 && r >= w.r - 4);
}

/* an S2DEX sprite (the uObjSprite at obj, the object matrix at mtx, in the DMEM image dm): its matrix squeezed about the picture's centre, when it is */
static inline int wide2d_sprite_mtx(uint32_t *dm, unsigned obj, unsigned mtx)
{
#define W2_B(a) (((uint8_t *)dm)[(a) ^ 3])
#define W2_H(a) ((unsigned)W2_B(a) << 8 | W2_B((a) + 1))
#define W2_W(a) ((int32_t)((uint32_t)W2_H(a) << 16 | W2_H((a) + 2)))
    const double a = W2_W(mtx) / 65536., b = W2_W(mtx + 4) / 65536., x0 = (int16_t)W2_H(obj), y0 = (int16_t)W2_H(obj + 8);
    const double sx = W2_H(obj + 2), sy = W2_H(obj + 10), wd = sx > 0 ? W2_H(obj + 4) * 128. / sx : 0, ht = sy > 0 ? W2_H(obj + 12) * 128. / sy : 0;
    const int X = (int16_t)W2_H(mtx + 16);
    double l = 1e9, r = -1e9;
    unsigned i, k;
    int c = 0, nx;
    for (k = 0; k < 4; k++) {
        const double v = X + a * (x0 + (k & 1 ? wd : 0)) + b * (y0 + (k & 2 ? ht : 0));
        l = v < l ? v : l; r = v > r ? v : r;
    }
    if (!wide2d_sprite((int)l, (int)r, &c))
        return 0;
    nx = wide2d_x(X, c);
    for (i = 0; i < 8; i += 4) {
        const uint32_t v = (uint32_t)(((int64_t)W2_W(mtx + i) * g_wide_k) >> 16);
        for (k = 0; k < 4; k++)
            W2_B(mtx + i + k) = (uint8_t)(v >> (24 - 8 * k));
    }
    W2_B(mtx + 16) = (uint8_t)(nx >> 8);
    W2_B(mtx + 17) = (uint8_t)nx;
    return 1;
#undef W2_B
#undef W2_H
#undef W2_W
}

/* a fill rectangle: drawn in 1- or 2-cycle mode it is part of the layout (a gauge, a box's shade); in fill mode only a narrow one is,
 * the others clear a view */
static inline void wide2d_fill0(uint32_t *w0, uint32_t *w1)
{
    int xh = (int)(*w0 >> 12 & 0xfff), yh = (int)(*w0 & 0xfff), xl = (int)(*w1 >> 12 & 0xfff), yl = (int)(*w1 & 0xfff);
    int cyc = (int)(g_omh >> 20 & 3), fill = cyc == 3, W, line, ml, mr, yb;
    const int *m = g_w2s.sm, *x = g_w2s.bx;
    struct wide2d_win w;
    if (!fill)                                          /* (a clear reaches past the picture: Mario Tennis's 384 columns for 304) */
        wide2d_commit();
    if (!wide2d_on() || wide2d_offscreen() || !g_om_seen || cyc == 2 || xh < xl)
        return;
    w = wide2d_window();
    wide2d_part(&w);
    W = w.r - w.l;
    if (fill)
        xh += 4;                                        /* (its right edge is inclusive) */
    /* (N64_WIDE_BAR=2: columns as high as the picture side by side, darker from one to the next: a wipe over all of it, Excitebike 64) */
    if (g_wide_bar == 2 && !fill && yl <= w.t + 4 && yh >= w.b - 4 && xh - xl <= 64) { g_w2.fill_kept++; return; }
    if (fill && g_w2s.za == (g_w2s.ca | 0x80000000u) && !xl && !yl && xh <= g_w2s.zs[0] + 4 && yh <= g_w2s.zs[1])     /* (the corner used as scratch memory, cleared) */
        return;
    if (fill && yl <= w.t + 16 + (w.b - w.t) / 12 && yh + 4 >= w.b - (w.b - w.t) / 12) {        /* (between bars over the top and bottom: Beetle Adventure Racing) */
        if (xl <= w.l && xh > w.l && (xh - w.l) * 100 <= W * 12) g_w2s.bar[0][0] = xh;
        if (xh >= w.r && xl < w.r && (w.r - xl) * 100 <= W * 12) g_w2s.bar[0][1] = xl;
    }
    /* (a thin line clear of both sides is part of an outline: Smash's pause frame, whose four lines stay together) */
    line = fill && xl >= w.l + 8 && xh <= w.r - 8 && (yh + 4 - yl <= 16 || xh - xl <= 16 || (yh + 4 - yl) * 60 <= w.b - w.t || (xh - xl) * 80 <= W);      /* (4 pixels of 320x240) */
    /* (behind the 3D, set in by up to a twelfth like its view, line under line: Choro Q 64's sky) */
    if (line && yh + 4 - yl <= 16 && g_w2s.world != g_w2s.ca && (xl - w.l) * 12 <= W && (w.r - xh) * 12 <= W) {
        const int next = g_w2s.sky[0] == xl && g_w2s.sky[1] == xh && g_w2s.sky[2] == yl;
        g_w2s.sky[0] = xl; g_w2s.sky[1] = xh; g_w2s.sky[2] = yh + 4;
        if (next) { g_w2.fill_kept++; return; }
    }
    yb = yh + (fill ? 4 : 0);
    if (x[2] && xl >= x[0] - 4 && xh <= x[2] + 4 && yl >= x[1] - 4 && yb <= x[3] + 4)
        line = 1;                                       /* (on a box that moved: Clay Fighter 63 1/3's frame around its text, whose right side is near the picture's) */
    /* (from the picture's side to a small view, as high as it: what hides the rest around it, BattleTanx: Global Assault) */
    ml = m[2] && xl <= w.l + 4 && abs(xh - m[0]) <= 4 && yl <= m[1] + 4 && yb >= m[3] - 4;
    mr = m[2] && xh >= w.r - 4 && abs(xl - m[2]) <= 4 && yl <= m[1] + 4 && yb >= m[3] - 4;
    /* (a shade around a panel: a band from side to side, and from it down or up a piece at each side of the panel, Virtual Pool 64) */
    if (!fill && g_w2s.bd[1] && g_w2s.bdo == g_oml && (abs(yl - g_w2s.bd[1]) <= 4 || abs(yb - g_w2s.bd[0]) <= 4) && yb - yl > 32 && xh - xl > 32 && (xh - xl) * 2 < W && !wide2d_is_side(&w, xl, yl, xh, yh)) {
        ml = ml || xl <= w.l + 4;
        mr = mr || xh >= w.r - 4;
    }
    /* (from the picture's side to a picture in the middle, above, beside or below it: the rest of a round wipe, Pokemon Stadium Kin Gin) */
    if (g_w2s.lr[2] && (yl <= w.t + 4 || yb >= w.b - 4 || (abs(yl - g_w2s.lr[1]) <= 4 && abs(yb - g_w2s.lr[3]) <= 4))) {
        ml = ml || (xl <= w.l + 4 && abs(xh - g_w2s.lr[0]) <= 4);
        mr = mr || (xh >= w.r - 4 && abs(xl - g_w2s.lr[2]) <= 4);
    }
    /* (over a picture drawn again line by line, from its side to a round view in the middle, line by line too: Perfect Dark's CamSpy) */
    if (g_w2s.ln >= 64 && g_w2s.lna == g_w2s.ca && yb - yl <= 4) {
        ml = ml || xl <= w.l + 4;
        mr = mr || xh >= w.r - 4;
    }
    if (ml || mr)
        line = 1;
    /* (over a player's part of the picture, from the middle to the side: the shade of Mario Kart 64's pause menu with 3 or 4 players) */
    if (((xl <= w.l + 4 && abs(xh - w.c) <= 12) || (xh >= w.r - 4 && abs(xl - w.c) <= 12)) && (yb - yl) * 10 >= (w.b - w.t) * 4) { g_w2.fill_kept++; return; }
    /* (a line at the picture's side, as high as a band from side to side: the band's outline, Iggy-kun no Bura Bura Poyon) */
    if (!line && xh - xl <= 8 && (xl <= w.l + 4 || xh >= w.r - 4) && g_w2s.bd[1] && yl >= g_w2s.bd[0] - 8 && yb <= g_w2s.bd[1] + 8) { g_w2.fill_kept++; return; }
    if (!line && (xh - xl) * 10 >= W * 9 && yb - yl > 32 && (yb - yl) * 10 < (w.b - w.t) * 9) { g_w2s.bd[0] = yl; g_w2s.bd[1] = yb; g_w2s.bdo = g_oml; }
    if (!line && ((xh - xl) * 10 >= W * (fill ? 4 : 9) || wide2d_is_side(&w, xl, yl, xh, yh + (fill ? 4 : 0)))) { g_w2.fill_kept++; return; }
    /* (as wide as its scissor, where it covers that wherever it went: not a box at one side, whose scissor moves off it, Top Gear Rally 2's map) */
    if (fill && g_w2s.have_sc && abs(xl - (int)(g_w2s.sc0 >> 12 & 0xfff)) <= 4 && abs(xh - (int)(g_w2s.sc1 >> 12 & 0xfff)) <= 4
        && xl <= (int)(g_w2s.se0 >> 12 & 0xfff) + 4 && xh + 4 >= (int)(g_w2s.se1 >> 12 & 0xfff)) { g_w2.fill_kept++; return; }
    if (!ml && !mr && xh - xl > 32 && yb - yl > 32) { g_w2s.bx[0] = xl; g_w2s.bx[1] = yl; g_w2s.bx[2] = xh; g_w2s.bx[3] = yb; }
    if (!ml) xl = wide2d_x(xl, w.c);
    if (!mr) xh = wide2d_x(xh, w.c);
    if (fill) {                                         /* whole pixels, one at least */
        xl = (xl + 2) & ~3; xh = (xh + 2) & ~3;
        if (xh < xl + 4) xh = xl + 4;
        xh -= 4;
    }
    if (xl < 0) xl = 0;
    if (xh < xl) xh = xl;
    *w0 = (*w0 & 0xff000fffu) | (uint32_t)xh << 12;
    *w1 = (*w1 & 0xff000fffu) | (uint32_t)xl << 12;
    g_w2.fill_sq++;
}

static inline void wide2d_fill(uint32_t *w0, uint32_t *w1)
{
#ifdef WIDE_TRACE
    const uint32_t a = *w0, b = *w1;
    wide2d_fill0(w0, w1);
    WIDE_TR("fill %u,%u..%u,%u om %08x %08x ci %06x -> %u..%u", b >> 14 & 0x3ff, b >> 2 & 0x3ff, a >> 14 & 0x3ff, a >> 2 & 0x3ff, g_omh, g_oml, g_w2s.ca, *w1 >> 14 & 0x3ff, *w0 >> 14 & 0x3ff);
#else
    wide2d_fill0(w0, w1);
#endif
}

/* a viewport is loaded (scale and translation, 10.2): the scissor before it is judged again when the view is scratch memory, or no more, or when it is
 * the view's own cut (Ridge Racer 64's two players side by side, each one's scissor set before their view) */
static inline int wide2d_view(void *ctx, wide_emit_fn emit, int sx, int sy, int tx, int ty)
{
    int *v = g_w2s.vw, was = g_w2s.scr, inner = 0, own = 0;
    v[0] = tx - abs(sx); v[1] = ty - abs(sy); v[2] = tx + abs(sx); v[3] = ty + abs(sy);
    wide2d_scratch();
    if (g_w2s.have_sc && !g_w2s.scr && !wide2d_offscreen()) {
        struct wide2d_win w = wide2d_window();
        const int o[4] = { g_w2s.vp_sx, g_w2s.vp_tx, g_w2s.vp_sy, g_w2s.vp_ty };
        g_w2s.vp_sx = sx; g_w2s.vp_tx = tx; g_w2s.vp_sy = sy; g_w2s.vp_ty = ty;
        inner = wide2d_inner(&w);
        if (!inner)
            own = wide2d_own_cut(&w);
        if (!inner) {                                   /* (the others as before: from the next matrix on) */
            g_w2s.vp_sx = o[0]; g_w2s.vp_tx = o[1]; g_w2s.vp_sy = o[2]; g_w2s.vp_ty = o[3];
        }
    }
    if ((was != g_w2s.scr || inner || own) && g_w2s.have_sc) {
        uint32_t e0, e1;
        wide2d_scissor_eff(&e0, &e1);
        if (e0 != g_w2s.se0 || e1 != g_w2s.se1) {
            g_w2s.se0 = e0; g_w2s.se1 = e1;
            return emit(ctx, e0, e1);
        }
    }
    return 0;
}

/* an RDP command passed through (not a texture rectangle) while N64_WIDE is set: tracked, and sent */
/* (an effect mixed with the picture in the scratch corner: wide2d_mix) */
static inline int wide2d_mix_w(int d) { return (int)(((int64_t)d * g_wide_k + 0x3ffff) >> 18) << 2; }     /* a width of it, squeezed: whole pixels, rounded up */
static inline int wide2d_mix_x(int x) { return (wide2d_x(x, wide2d_window().c) + 2) & ~3; }
/* a tile loaded for it: from the corner, or from the picture */
static inline void wide2d_mix_load(uint32_t *w0, uint32_t *w1)
{
    const uint32_t at = g_w2s.ti_w1 & 0xffffff;
    int l = (int)(*w0 >> 12 & 0xfff), r = (int)(*w1 >> 12 & 0xfff), n;
    if (r < l || g_w2s.ca != g_w2s.fx || (at != g_w2s.fx && (at | 0x80000000u) != g_w2s.za))
        return;
    n = at == g_w2s.fx ? wide2d_mix_x(l) : (int)((int64_t)l * g_wide_k >> 18) << 2;
    if (n < 0) n = 0;
    r = n + wide2d_mix_w(r - l);
    *w0 = (*w0 & 0xff000fffu) | (uint32_t)n << 12;
    *w1 = (*w1 & 0xff000fffu) | (uint32_t)(r > 0xfff ? 0xfff : r) << 12;
}
static inline int wide2d_pass(void *ctx, wide_emit_fn emit, uint32_t w0, uint32_t w1)
{
    unsigned op = w0 >> 24;
    if (op == 0xee)
        g_w2s.pz = (int)(w1 >> 16 & 0x7fff) + 1;
    if (op == 0xed) {
        g_w2s.sc_as = (int)(w1 >> 31);                  /* (Perfect Dark's rooms, cut to their doors) */
        g_w2s.past |= g_w2s.sc_as;
        w1 &= 0x7fffffffu;
        wide2d_outside(&w0, &w1);
        g_w2s.sc0 = w0; g_w2s.sc1 = w1; g_w2s.have_sc = 1;
        if (g_wide_hud == W2_HUD_DIDDY) {
            const int top = w0 & 4095, bottom = w1 & 4095;
            if ((abs(bottom-480) <= 24 && top <= 64) || (abs(top-480) <= 24 && bottom >= 896))
                g_w2s.hud.split = 1;
        }
        wide2d_scratch();
        wide2d_scissor_eff(&g_w2s.se0, &g_w2s.se1);
        if (((g_w2s.se0 ^ w0) >> 12 & 0xfff) && ((g_w2s.se1 ^ w1) >> 12 & 0xfff) && !g_w2s.scr) {
            g_w2s.sm[0] = (int)(w0 >> 12 & 0xfff); g_w2s.sm[1] = (int)(w0 & 0xfff); g_w2s.sm[2] = (int)(w1 >> 12 & 0xfff); g_w2s.sm[3] = (int)(w1 & 0xfff);
        }
        return emit(ctx, g_w2s.se0, g_w2s.se1);
    }
    if (op == 0xff) {
        int n = (int)(w0 & 0xfff) + 1;
        g_w2s.cw = n;
        g_w2s.ca = w1 & 0xffffff;
        if (g_w2s.ca != g_w2s.world)                    /* (another picture, or its depth cleared: a new one) */
            g_w2s.world = 0;
        if (n >= W2_FW_MIN && n <= W2_FW_MAX && n > g_w2s.fw[0])
            g_w2s.fw[0] = n;
        if (emit(ctx, w0, w1))
            return 1;
        if (g_w2s.have_sc) {                            /* (a scissor set before its image: judged again) */
            uint32_t e0, e1;
            wide2d_scratch();
            wide2d_scissor_eff(&e0, &e1);
            if (e0 != g_w2s.se0 || e1 != g_w2s.se1) {
                g_w2s.se0 = e0; g_w2s.se1 = e1;
                return emit(ctx, e0, e1);
            }
        }
        return 0;
    }
    if (op == 0xfe)
        g_w2s.za = (w1 & 0xffffff) | 0x80000000u;
    if (op == 0xf6) {
        if (g_w2s.world && (g_omh >> 20 & 3) == 3) {    /* the picture cleared from side to side: a new one, in the image of the last (Fighters Destiny's title) */
            const struct wide2d_win w = wide2d_window();
            if ((int)(w1 >> 12 & 0xfff) <= w.l + 4 && (int)(w1 & 0xfff) <= w.t + 4 && (int)(w0 >> 12 & 0xfff) >= w.r - 8 && (int)(w0 & 0xfff) >= w.b - 8)
                g_w2s.world = 0;
        }
        wide2d_fill(&w0, &w1);
    }
    else if (op == 0xfd) {
        g_w2s.ti_w0 = w0; g_w2s.ti_w1 = w1;
    } else if (op == 0xf5) {
        g_w2s.td[w1 >> 24 & 7][0] = w0; g_w2s.td[w1 >> 24 & 7][1] = w1;
    } else if (op == 0xf2) {
        g_w2s.tz[w1 >> 24 & 7] = w0;
    } else if (op == 0xf3 || op == 0xf4) {
        g_w2s.ld[0] = w0; g_w2s.ld[1] = w1; g_w2s.ld[2] = g_w2s.ti_w0; g_w2s.ld[3] = g_w2s.ti_w1; g_w2s.ld[4] = g_w2s.td[w1 >> 24 & 7][0];
        if (op == 0xf4) {
            if (g_w2s.fx) wide2d_mix_load(&w0, &w1);
            g_w2s.tz[w1 >> 24 & 7] = w0;
        }
    } else if (op == 0xf0) {
        g_w2s.tl_a = g_w2s.ti_w1; g_w2s.tl_n = (int)(w1 >> 14 & 0x3ff) + 1; g_w2s.tl_key = -1;
    }
    else if (op == 0xef) {
        g_omh = w0; g_oml = w1; g_om_seen = 1;
        w0 = om_h_eff();
    } else if (op == 0xfc) {
        g_cc0 = w0; g_cc1 = w1; g_cc_seen = 1;
    }
    return emit(ctx, w0, w1);
}

/* the othermode pair the microcode sends (G_SETOTHERMODE_H / _L): tracking; returns the first word to send */
static inline uint32_t wide2d_om(uint32_t omh, uint32_t oml)
{
    if (g_wide_k <= 0)
        return omh;
    g_omh = omh; g_oml = oml; g_om_seen = 1;
    return om_h_eff();
}

/* N64_WIDE_EDGE: an item that touches the picture's left or right side (Pokemon Snap's film counter) goes on to the wide picture's side, in
 * its shape. The item: the pieces of the run that share a whole side with the one that touches, at most half the picture wide and a quarter
 * high; and what is drawn on it after. Set per game: elsewhere sprites that move past the side, or one of a pair of gauges, would jump.
 * At 2 (THPS3's name bars) it may also run past the side and be up to two thirds of the picture wide.
 * Returns how far this piece moves on, 10.2. */
static inline int wide2d_edge(const struct wide2d_win *w, int l, int t, int r, int b)
{
    const struct wide2d_run *q = &g_w2s.rr;
    uint8_t in[W2_PIECES / 8] = { 0 };
    uint16_t m[64];                                     /* the item, grown from this piece: a tiled background is given up on early */
    int *e = g_w2s.eb, id = q->i - 1, W = w->r - w->l, H = w->b - w->t, side = 0, n = 0, first = W2_PIECES;
    if (g_w2s.edx && l >= e[0] - 4 && t >= e[1] - 4 && r <= e[2] + 4 && b <= e[3] + 4)
        return g_w2s.edx;
    if (id < 0 || id >= q->n || q->np != q->n || q->p[id].r <= q->p[id].l || q->p[id].b <= q->p[id].t)
        return 0;
    int bx[4] = { q->p[id].l, q->p[id].t, q->p[id].r, q->p[id].b };
    in[id >> 3] = (uint8_t)(1 << (id & 7));
    m[n++] = (uint16_t)id;
    for (int k = 0; k < n; k++) {
        const struct wide2d_piece *a = &q->p[m[k]];
        const int over = g_wide_edge > 1, at_r = over ? a->r >= w->r - 4 : abs(a->r - w->r) <= 4, at_l = over ? a->l <= w->l + 4 : abs(a->l - w->l) <= 4;
        if ((bx[2] - bx[0]) * (over ? 3 : 2) > W * (over ? 2 : 1) || (bx[3] - bx[1]) * 4 > H)
            return 0;
        if (m[k] < first && (at_r || at_l)) {
            first = m[k];
            side = at_r ? 1 : -1;
        }
        for (int i = id; i < q->n; i++) {
            const struct wide2d_piece *o = &q->p[i];
            if ((in[i >> 3] >> (i & 7) & 1) || o->r <= o->l || o->b <= o->t
                || !((o->t == a->t && o->b == a->b && (o->l == a->r || o->r == a->l)) || (o->l == a->l && o->r == a->r && (o->t == a->b || o->b == a->t))))
                continue;
            if (n == 64)
                return 0;
            in[i >> 3] |= (uint8_t)(1 << (i & 7));
            m[n++] = (uint16_t)i;
            if (o->l < bx[0]) bx[0] = o->l;
            if (o->t < bx[1]) bx[1] = o->t;
            if (o->r > bx[2]) bx[2] = o->r;
            if (o->b > bx[3]) bx[3] = o->b;
        }
    }
    if (side)
        memcpy(e, bx, sizeof(bx));
    if (!side)
        return 0;
    g_w2s.edx = side > 0 ? (w->r - wide2d_x(w->r, w->c) + 2) & ~3 : -((wide2d_x(w->l, w->c) - w->l + 2) & ~3);
    g_w2.edge++;
    return g_w2s.edx;
}

/* The rectangle last read (its sides l, r) is a tile of a panel at the picture's side: tiles of its column reach from the picture's top to its
 * bottom, and the row it is in ends within 0.4 of the picture's width (Pokemon Snap's score pages: a shade of 8x8 tiles). */
static inline int wide2d_column(const struct wide2d_win *w, int l, int r)
{
    struct wide2d_run *q = &g_w2s.rr;
    int id = q->i - 1, W = w->r - w->l, H = w->b - w->t, left = l <= w->l + 4, x = left ? r : l;
    uint64_t rows = 0;
    if (id < 0 || id >= q->n || q->np != q->n)
        return 0;
    if (q->col[1] > 0 && q->col[0] == l && q->col[1] == r)
        return q->col[2];
    q->col[0] = l; q->col[1] = r; q->col[2] = 0;
    for (int i = 0; i < q->n; i++) {
        const struct wide2d_piece *o = &q->p[i];
        if (o->l != l || o->r != r || o->b <= o->t || (q->keep[i >> 3] >> (i & 7) & 1))
            continue;
        for (int y = 0; y < 60; y++) {
            int m = w->t + (2 * y + 1) * H / 120;
            if (m >= o->t && m < o->b) rows |= (uint64_t)1 << y;
        }
    }
    if (rows != ((uint64_t)1 << 60) - 1)
        return 0;
    for (int more = 1; more;) {                         /* the row goes on, tile by tile */
        more = 0;
        for (int i = 0; i < q->n; i++) {
            const struct wide2d_piece *o = &q->p[i];
            if (o->r <= o->l || o->t != q->p[id].t || o->b != q->p[id].b || (q->keep[i >> 3] >> (i & 7) & 1) || (left ? o->l != x : o->r != x))
                continue;
            x = left ? o->r : o->l;
            more = 1;
        }
        if ((left ? x - w->l : w->r - x) * 5 > W * 2)
            return 0;
    }
    return q->col[2] = 1;
}

/* The palette in use has a see-through entry in a marker colour (Quest 64's text: pure magenta). Point sampling never shows it; drawn bilinear it
 * bleeds into the letters' edges, so such a rectangle stays point sampled at 1x too. Only colours of full and empty channels count: other see-through
 * entries are near the image's own. The game's own bilinear is turned off for them (Quest 64: exact at one texel a pixel, not squeezed). */
static inline int wide2d_keyed(uint32_t omh, const struct wide2d_src *src)
{
    if (!(omh & 0x8000u) || !g_w2s.tl_n || !src || !src->rd)
        return 0;
    if (g_w2s.tl_key < 0) {
        int n = g_w2s.tl_n < 256 ? g_w2s.tl_n : 256;
        g_w2s.tl_key = 0;
        for (int i = 0; i < n && !g_w2s.tl_key; i++) {
            uint32_t a = (g_w2s.tl_a & 0x7ffffe) + 2u * (unsigned)i, v = src->rd(src->t, a & 0x7ffffc) >> (a & 2 ? 0 : 16) & 0xffff;
            int full = 0, empty = 0;
            for (int k = 1; k < 16; k += 5) {
                full += (v >> k & 31) >= 30;
                empty += (v >> k & 31) <= 1;
            }
            g_w2s.tl_key = !(v & 1) && full && empty && full + empty == 3;
        }
    }
    return g_w2s.tl_key;
}

#define W2_GN 64                                        /* the widest letter, or piece with a word (Daikatana's, 32 wide) */
/* N64_WIDE_INK: a letter with strokes one pixel wide, squeezed at native 1x: three pixels for four texels, so a stroke between two of them is
 * drawn at a third of its strength or not at all. Such a letter goes out in pieces of whole columns, none left out: two of every four share a
 * pixel. 1 when this rectangle (10.2) is one: blended, 1 (an i) to 24 pixels wide, 16 high at most, and not one of tiles on top of each other. */
static inline int wide2d_ink(int l, int t, int r, int b, uint32_t oml, int copy)
{
    const struct wide2d_run *q = &g_w2s.rr;
    if (g_wide_ink <= 0 || !(copy || (oml & 0x5001)) || r - l < 4 || r - l > 4 * W2_GN || b - t > 64)
        return 0;
    for (int i = q->i - 5 < 0 ? 0 : q->i - 5; i < q->n && i < q->i + 4; i++)
        if (q->p[i].l == l && q->p[i].r == r && (q->p[i].t == b || q->p[i].b == t))
            return 0;
    return 1;
}

/* A letter with an upright stroke one column wide, three rows high or more: what is lost when it is squeezed (v, n, h: wide2d_glyph's). */
static inline int wide2d_thin(uint16_t v[W2_GN][16], int n, int h)
{
    for (int x = 0; x < n; x++)
        for (int y = 0, run = 0; y < h; y++) {
            run = v[x][y] && (!x || !v[x - 1][y]) && (x == n - 1 || !v[x + 1][y]) ? run + 1 : 0;
            if (run >= 3) return 1;
        }
    return 0;
}

/* Half of its texels or more are strokes one column wide, whatever way they run (an S). */
static inline int wide2d_fine(uint16_t v[W2_GN][16], int n, int h)
{
    int lit = 0, one = 0;
    for (int x = 0; x < n; x++)
        for (int y = 0; y < h; y++)
            if (v[x][y]) { lit++; one += (!x || !v[x - 1][y]) && (x == n - 1 || !v[x + 1][y]); }
    return lit && one * 2 >= lit;
}

/* The letter's texels, from the last load: v[column][row], 0 where nothing is drawn, or a dark outline is. 0 when they can't be read (another load, a format or a
 * shift not handled, every texel drawn). s1: its S T, n x h: its size at one texel a pixel. */
static inline int wide2d_glyph_(const struct wide2d_src *src, uint32_t w1, uint32_t s1, const int st[4], int n, int h, uint16_t v[W2_GN][16])
{
    uint8_t lit[W2_GN][16] = { { 0 } }, lum[W2_GN][16] = { { 0 } };
    int bright = 0, dark = 0, light = 0;
    const uint32_t *d = g_w2s.td[w1 >> 24 & 7], *l = g_w2s.ld, z = g_w2s.tz[w1 >> 24 & 7];
    const int fmt = (int)(d[0] >> 21 & 7), siz = (int)(d[0] >> 19 & 3), line = (int)(d[0] >> 9 & 0x1ff) * 8, block = l[0] >> 24 == 0xf3;
    const int lsz = (int)(l[2] >> 19 & 3), ls = (int)(l[0] >> 12 & 0xfff), lt = (int)(l[0] & 0xfff), off = ((int)(d[0] & 0x1ff) - (int)(l[4] & 0x1ff)) * 8;
    const int stride = (((int)(l[2] & 0xfff) + 1) << lsz) >> 1, tline = (int)(l[4] >> 9 & 0x1ff) * 8;
    int blank = 0;
    if (!src || !src->rd || !l[0] || siz > 2 || (d[1] & 0x3c0f) || off < 0 || line <= 0 || (block && !(l[1] & 0xfff)) || (!block && tline <= 0))
        return 0;
    for (int x = 0; x < n; x++)
        for (int y = 0; y < h; y++) {
            int s = (((int16_t)(s1 >> 16) + x * st[0] / 32 + y * st[1] / 32) >> 5) - (int)(z >> 14 & 0x3ff), t = (((int16_t)s1 + x * st[2] / 32 + y * st[3] / 32) >> 5) - (int)(z >> 2 & 0x3ff), b, o;
            uint32_t a, c;
            if (d[1] >> 4 & 15) s &= (1 << (d[1] >> 4 & 15)) - 1;
            if (d[1] >> 14 & 15) t &= (1 << (d[1] >> 14 & 15)) - 1;
            if (s < 0 || t < 0) return 0;
            o = off + t * line + ((s << siz) >> 1);     /* its byte in texture memory, from where the load went */
            if (block) {
                if (o >= ((int)(l[1] >> 12 & 0xfff) - ls + 1) << lsz >> 1) return 0;
                a = l[3] + (uint32_t)(((ls << lsz) >> 1) + lt * stride + o);
            } else {
                b = o % tline; o /= tline;
                if (o > ((int)(l[1] & 0xfff) - lt) >> 2 || b >= ((((int)(l[1] >> 12 & 0xfff) - ls) >> 2) + 1) << lsz >> 1) return 0;
                a = l[3] + (uint32_t)(((ls >> 2) << lsz >> 1) + ((lt >> 2) + o) * stride + b);
            }
            a &= 0x7fffff;
            c = src->rd(src->t, a & ~3u) >> (24 - 8 * (a & 3));
            if (siz == 2) c = src->rd(src->t, a & ~3u) >> (a & 2 ? 0 : 16) & 0xffff;
            else if (siz == 1) c &= 0xff;
            else c = c >> (s & 1 ? 0 : 4) & 15;
            if (fmt == 2) {                             /* by its palette */
                uint32_t i = siz ? c : ((d[1] >> 20 & 15) * 16 + c < (uint32_t)g_w2s.tl_n ? (d[1] >> 20 & 15) * 16 + c : c), p = (g_w2s.tl_a & 0x7ffffe) + 2 * i;
                if ((int)i >= g_w2s.tl_n) return 0;
                c = src->rd(src->t, p & 0x7ffffc) >> (p & 2 ? 0 : 16) & 0xffff;
            }
            b = fmt == 3 ? (siz == 0 ? (c & 1) * 255 : siz == 1 ? (int)(c & 15) * 17 : (int)(c & 255)) : fmt == 4 ? (siz == 0 ? (int)c * 17 : (int)c) : (int)(c & 1) * 255;
            if (fmt == 4 && b < 112) b = 0;             /* (a soft edge) */
            if (siz == 2 || fmt == 2) {
                const int y_ = (int)((c >> 11 & 31) * 2 + (c >> 6 & 31) * 4 + (c >> 1 & 31));     /* 0 .. 217 */
                lum[x][y] = y_ >= 140 ? 2 : y_ <= 80 ? 1 : 0;
                light += lum[x][y] == 2; dark += lum[x][y] == 1;
            }
            v[x][y] = b < 64 ? 0 : fmt == 2 ? (uint16_t)(c | 1) : (uint16_t)(0x100 | b >> 6);
            blank += b < 64;
            if (fmt == 3 && b >= 64) bright += lit[x][y] = (siz == 0 ? (c >> 1) * 36 : siz == 1 ? (c >> 4) * 17 : c >> 8) >= 128;
        }
    for (int x = 0; bright && x < n; x++)               /* (a dark outline counts as space) */
        for (int y = 0; y < h; y++)
            if (!lit[x][y]) { blank += v[x][y] != 0; v[x][y] = 0; }
    if (!blank && (fmt == 0 || fmt == 2) && light && dark && (light + dark) * 10 >= n * h * 9) {     /* a solid plate with letters, dark on light or light on dark (F-Zero X's 1ST 2ND) */
        for (int x = 0; x < n; x++)
            for (int y = 0; y < h; y++) v[x][y] = lum[x][y] == (light >= dark ? 1 : 2) ? 0x1ff : 0;
        return 1;
    }
    return blank > 0;
}
static inline int wide2d_glyph(const struct wide2d_src *src, uint32_t w1, uint32_t s1, int dtdy, int n, int h, uint16_t v[W2_GN][16])
{
    const int st[4] = { 1024, 0, 0, dtdy };             /* S and T a pixel to the right, S and T a pixel down (1024: a texel) */
    return wide2d_glyph_(src, w1, s1, st, n, h, v);
}

/* Which pixel (from the first) each of a letter's n columns goes to, m pixels: a pixel takes one column or two next to each other. Two alike lose
 * nothing; a gap that strokes are drawn over from one side or both is lost, and so is the space beside the letter (with space on both sides the
 * left one goes first). Returns what is lost, -1 when it doesn't fit. at: where a column would go by its place alone, for ties. */
static inline int wide2d_share(uint16_t v[W2_GN][16], int n, int h, int m, const int *at, int *to)
{
    int f[W2_GN + 1][W2_GN / 4 + 2][2], from[W2_GN + 1][W2_GN / 4 + 2][2], sh = n - m, le = 1, re = 1, best;    /* f[i][k][s]: i columns placed, k shares, s: the last two share */
    if (sh < 0 || sh > W2_GN / 4 + 1 || sh * 2 > n)
        return -1;
    for (int y = 0; y < h; y++) { le &= !v[0][y]; re &= !v[n - 1][y]; }
    for (int i = 0; i <= n; i++) for (int k = 0; k <= sh; k++) f[i][k][0] = f[i][k][1] = 1 << 28;
    f[0][0][0] = 0;
    for (int i = 0; i < n; i++)
        for (int k = 0; k <= sh; k++)
            for (int p = 0; p < 2; p++) {
                int c = f[i][k][p] + abs(i - k - at[i]);
                if (c >= 1 << 28) continue;
                if (c < f[i + 1][k][0]) { f[i + 1][k][0] = c; from[i + 1][k][0] = p; }
                if (k == sh || i + 2 > n) continue;
                int both = 0, one = 0, hook = 0;        /* a hook on a stem (r, t) would be drawn over by it */
                for (int y = 0; y < h; y++) {
                    const int a = v[i][y], b = v[i + 1][y], g = a ? i + 1 : i;
                    one += !a != !b;
                    if (a && b) { both++; hook += (!i || !v[i - 1][y]) && (i + 2 >= n || !v[i + 2][y]); }
                    if (a == b) continue;
                    if (a && b) c += 32;
                    else if (g == 0 || g == n - 1) c += le && re && !g ? 8 : 32;
                    else if (a ? !v[g + 1][y] : !v[g - 1][y] && !(p && i >= 2 && v[i - 2][y])) c += 8;
                    else c += 128;
                }
                if (one > both) c += 48 * hook;
                if (c < f[i + 2][k + 1][1]) { f[i + 2][k + 1][1] = c; from[i + 2][k + 1][1] = p; }
            }
    best = f[n][sh][1] < f[n][sh][0];
    if (f[n][sh][best] >= 1 << 28)
        return -1;
    for (int i = n, k = sh, p = best; i > 0; ) {
        const int q = from[i][k][p];
        to[i - 1] = i - 1 - k;
        if (p) { to[i - 2] = i - 1 - k; i -= 2; k--; } else i--;
        p = q;
    }
    return f[n][sh][best];
}

/* The same for a letter made of two triangles through a squeezed orthographic matrix (Super Mario 64's menus, its texture turned a quarter): when they make an upright rectangle on
 * whole pixels, one texel a pixel across before the squeeze (down, one texel may be missing: 15 rows on 16 pixels), with a stroke one pixel wide, not shaded and without depth, it goes out as rectangles of whole columns.
 * q: the four corners, x y in 10.2 and S T, the first triangle's and the one it does not have. 1 drawn, 0 not such a letter, -1 the output failed. */
struct wide2d_lv { int x, y, s, t; };
static inline int wide2d_letter(void *ctx, wide_emit_fn emit, const struct wide2d_lv q[4], int tile, const struct wide2d_src *src)
{
    const int cyc = (int)(g_omh >> 20 & 3), c = g_w2s.vp_tx;
    int x[4], y[4], l, r, t, b, st[4], n, h, at[W2_GN + 1] = { 0 }, to[W2_GN + 1] = { 0 }, t2[W2_GN + 1] = { 0 }, turned;
    const struct wide2d_lv *k[2][2] = { { NULL } };
    uint16_t v[W2_GN][16];
    if (!g_sq2d || g_wide_ink <= 0 || !wide_soften() || g_wide_k <= 0 || g_w2s.bk != g_wide_k || c <= 0 || !g_om_seen || !g_cc_seen || cyc > 1 || (g_oml & 0x30) || !(g_oml & 0x5001))
        return 0;
    for (int p = 0; p < 2; p++) {                       /* (a rectangle has no shade) */
        const int a1 = p ? (int)(g_cc0 >> 5 & 15) : (int)(g_cc0 >> 20 & 15), c1 = p ? (int)(g_cc0 & 31) : (int)(g_cc0 >> 15 & 31), a2 = p ? (int)(g_cc1 >> 21 & 7) : (int)(g_cc0 >> 12 & 7), c2 = p ? (int)(g_cc1 >> 18 & 7) : (int)(g_cc0 >> 9 & 7);
        const int b1 = p ? (int)(g_cc1 >> 24 & 15) : (int)(g_cc1 >> 28), d1 = p ? (int)(g_cc1 >> 6 & 7) : (int)(g_cc1 >> 15 & 7), b2 = p ? (int)(g_cc1 >> 3 & 7) : (int)(g_cc1 >> 12 & 7), d2 = p ? (int)(g_cc1 & 7) : (int)(g_cc1 >> 9 & 7);
        if ((p || cyc) && (a1 == 4 || b1 == 4 || c1 == 4 || c1 == 11 || d1 == 4 || a2 == 4 || b2 == 4 || c2 == 4 || d2 == 4))
            return 0;
        if ((!p || cyc) && (g_oml >> (p ? 24 : 26) & 3) == 2)
            return 0;
    }
    for (int i = 0; i < 4; i++) {
        const int fx = c + (int)(((int64_t)(q[i].x - c) * 65536 + (q[i].x > c ? g_wide_k / 2 : -g_wide_k / 2)) / g_wide_k);
        x[i] = (fx + 2) >> 2; y[i] = (q[i].y + 2) >> 2;
        if (abs(fx - x[i] * 4) > 1 || abs(q[i].y - y[i] * 4) > 1)
            return 0;
    }
    l = r = x[0]; t = b = y[0];
    for (int i = 1; i < 4; i++) { if (x[i] < l) l = x[i]; if (x[i] > r) r = x[i]; if (y[i] < t) t = y[i]; if (y[i] > b) b = y[i]; }
    n = r - l; h = b - t;
    if (n < 2 || n > W2_GN || h < 4 || h > 16 || l < 0 || t < 0 || r > 1023 || b > 1023)
        return 0;
    for (int i = 0; i < 4; i++) {
        if ((x[i] != l && x[i] != r) || (y[i] != t && y[i] != b)) return 0;
        k[y[i] == b][x[i] == r] = &q[i];
    }
    if (!k[0][0] || !k[0][1] || !k[1][0] || !k[1][1])
        return 0;
    st[0] = k[0][1]->s - k[0][0]->s; st[1] = k[1][0]->s - k[0][0]->s; st[2] = k[0][1]->t - k[0][0]->t; st[3] = k[1][0]->t - k[0][0]->t;
    if (abs(k[1][1]->s - k[0][0]->s - st[0] - st[1]) > 2 || abs(k[1][1]->t - k[0][0]->t - st[2] - st[3]) > 2)
        return 0;
    turned = abs(st[0]) <= 2;
    const int want[4] = { turned ? 0 : n * 32, turned ? h * 32 : 0, turned ? n * 32 : 0, turned ? 0 : h * 32 };
    for (int i = 0; i < 4; i++) {                       /* one texel a pixel (the texture scale 0xffff makes 511 of 512) */
        const int e = want[i], sg = st[i] < 0 ? -1 : 1, a = abs(st[i]);
        if (abs(a - e) <= 2) st[i] = e ? 1024 * sg : 0;
        else if ((i & 1) && e && a >= e - 34 && a < e) st[i] = st[i] * 32 / h;
        else return 0;
    }
    /* (filtered, the pixel shows the nearest texel most) */
    const int near = g_omh >> 12 & 3 ? 16 : 0;
    const uint32_t w1 = (uint32_t)(tile & 7) << 24;
    if (!wide2d_glyph_(src, w1, (uint32_t)(uint16_t)(k[0][0]->s + near) << 16 | (uint16_t)(k[0][0]->t + near), st, n, h, v))
        return 0;
    if (!wide2d_thin(v, n, h) && !wide2d_fine(v, n, h) && !(g_w2s.lt[0] == n && g_w2s.lt[1] == h && g_w2s.lt[2] == t && g_w2s.lto == g_oml))     /* (or what stands in a line of such letters: a dash) */
        return 0;
    g_w2s.lt[0] = n; g_w2s.lt[1] = h; g_w2s.lt[2] = t; g_w2s.lto = g_oml;
    for (int i = -1; i < n; i++)
        at[i + 1] = (int)(c + ((int64_t)((l + i) * 4 + 2 - c) * g_wide_k >> 16)) >> 2;
    const int before = at[0], p0 = at[1], m = at[n] - p0 + 1;
    for (int i = 0; i < n; i++) to[i] = at[i] = at[i + 1] - p0;
    {
        int a = wide2d_share(v, n, h, m, at, t2), a2;
        if (a >= 0) memcpy(to, t2, sizeof(t2));
        if (before == p0) {
            for (int i = 0; i < n; i++) at[i]--;
            a2 = wide2d_share(v, n, h, m - 1, at, t2);
            if (a2 >= 0 && (a < 0 || a2 <= a + 128)) for (int i = 0; i < n; i++) to[i] = t2[i] + 1;
        }
    }
    if (emit(ctx, 0xe7000000u, 0) || emit(ctx, g_omh & ~(1u << 19), g_oml))     /* no perspective; its own filter, which leaves whole columns as they are */
        return -1;
    for (int i = 0, e; i < n; i = e) {
        const uint32_t p = (uint32_t)(p0 + to[i]) & 0x3ff;
        for (e = i + 1; e < n && to[e] == to[e - 1] + 1; e++) { }
        if (emit(ctx, (turned ? 0xe5000000u : 0xe4000000u) | (p + (uint32_t)(e - i)) << 14 | (uint32_t)b << 2, w1 | p << 14 | (uint32_t)t << 2)
            || emit(ctx, (uint32_t)(uint16_t)(k[0][0]->s + i * st[0] / 32) << 16 | (uint16_t)(k[0][0]->t + i * st[2] / 32),
                    (uint32_t)(uint16_t)(turned ? st[1] : st[0]) << 16 | (uint16_t)(turned ? st[2] : st[3])))
            return -1;
    }
    if (emit(ctx, 0xe7000000u, 0) || emit(ctx, om_h_eff(), g_oml))
        return -1;
    g_w2.tri_ink++;
    return 1;
}
/* Two triangles by their vertex slots in DMEM: which of b's is not one of a's (they share two), -1 when that is not so. */
static inline int wide2d_fourth(const unsigned a[3], const unsigned b[3])
{
    int o = -1, sh = 0;
    for (int i = 0; i < 3; i++) {
        if (b[i] == a[0] || b[i] == a[1] || b[i] == a[2]) sh++;
        else o = i;
    }
    return sh == 2 && a[0] != a[1] && a[1] != a[2] && a[0] != a[2] ? o : -1;
}
#define W2_LV(t_, a_) { (int16_t)hle_dm16((t_), (a_) + 24), (int16_t)hle_dm16((t_), (a_) + 26), (int16_t)hle_dm16((t_), (a_) + 20), (int16_t)hle_dm16((t_), (a_) + 22) }
/* (the vertex slots of all these microcodes have x y S T at the same places) 1: both triangles are drawn, 0: they are not a letter, -1 */
#define W2_LETTER(t_, a_, b_, ctx_, emit_, tile_, src_) __extension__ ({ int o_ = g_sq2d && g_wide_ink > 0 ? wide2d_fourth((a_), (b_)) : -1, r_ = 0; \
        if (o_ >= 0) { const struct wide2d_lv q_[4] = { W2_LV(t_, (a_)[0]), W2_LV(t_, (a_)[1]), W2_LV(t_, (a_)[2]), W2_LV(t_, (b_)[o_]) }; \
            struct wide2d_src s_ = (src_); r_ = wide2d_letter((ctx_), (emit_), q_, (tile_), &s_); } r_; })

/* a texture rectangle (w0 w1: G_TEXRECT / FLIP, h1: s t, h2: dsdx dtdy) while wide2d_on(): squeezed about the frame centre, or as it
 * is (flipped, marked by a code's hook, fill mode, 90% of the frame wide, copy mode without a known combiner). dm_omh / dm_oml: the
 * microcode's othermode copy, used until a mode has been seen going to the RDP. src: the display list after it, or NULL. */
/* S2DEX backgrounds side by side (V-Rally 99's sky: two pictures of 256, slid along): one that makes a band across the picture with those that
 * follow it in the list, or that went before, is background. a: its uObjBg; o1, o2: the two background commands. */
static int g_w2_keep;                                   /* the rectangles sent now are background */
static struct { int l, r, y, h; uint32_t ca; } g_w2_band;
static inline void wide2d_bgbox(const struct wide2d_src *s, uint32_t a, int *b)
{
    uint32_t x = s->rd(s->t, a + 4), y = s->rd(s->t, a + 12);
    b[0] = (int16_t)(x >> 16); b[1] = b[0] + (int)(x & 0xffff); b[2] = (int16_t)(y >> 16); b[3] = (int)(y & 0xffff);
}
static inline int wide2d_bgs(const struct wide2d_src *s, uint32_t a, unsigned o1, unsigned o2)
{
    const struct wide2d_win w = wide2d_window();
    const int W = w.r - w.l, end = s->gbi == 2 ? 0xdf : 0xb8, dl = s->gbi == 2 ? 0xde : 0x06;
    int b[4], q[4], n = 1;
    uint32_t pc = s->pc;
    wide2d_bgbox(s, a, b);
    if (g_w2_band.ca == g_w2s.ca && g_w2_band.h && g_w2_band.y == b[2] && g_w2_band.h == b[3] && b[0] >= g_w2_band.l && b[1] <= g_w2_band.r)
        return 1;
    g_w2_band.h = 0;
    for (int i = 0; i < 96; i++, pc += 8) {
        const uint32_t w0 = s->rd(s->t, pc);
        const unsigned op = w0 >> 24;
        if ((int)op == end || ((int)op == dl && w0 >> 16 & 0xff))       /* (a list called in between, V-Rally 99's: gone past; a jump ends it) */
            break;
        if (op != o1 && op != o2)
            continue;
        wide2d_bgbox(s, s->seg(s->t, s->rd(s->t, pc + 4)), q);
        if (q[2] != b[2] || q[3] != b[3])
            break;
        if (abs(q[0] - b[1]) <= 4) b[1] = q[1];
        else if (abs(q[1] - b[0]) <= 4) b[0] = q[0];
        else break;
        n++;
    }
    if (n < 2 || b[3] <= 0 || b[0] > w.l + W / 24 || b[1] < w.r - W / 24)
        return 0;
    g_w2_band.l = b[0]; g_w2_band.r = b[1]; g_w2_band.y = b[2]; g_w2_band.h = b[3]; g_w2_band.ca = g_w2s.ca;
    return 1;
}
/* An effect put together in the scratch corner and mixed with the picture (the fire on Mario Tennis's ball): one rectangle there, then the
 * corner and the piece of the picture under the effect are loaded as two textures, and rectangles with both, one texel a pixel, go back
 * into the picture. The two share their steps, so the effect is made narrower in the corner already, and the piece is taken from where the
 * squeezed effect is. Returns the picture's address when that is what follows the rectangle at pc, 0 if not. */
static inline uint32_t wide2d_mix(const struct wide2d_src *s)
{
    uint32_t st[18], pc, pic = 0, sg[16];               /* (sg: the segments set on the way: the picture's own is, just before it) */
    unsigned set = 0;
    int sp = 0, corner = 0, dl, end;
    if (!s || s->raw || s->no_dl)
        return 0;
    dl = s->gbi == 2 ? 0xde : 0x06; end = s->gbi == 2 ? 0xdf : 0xb8;
    pc = s->pc;
    for (int i = 0; i < 64; i++) {
        const uint32_t a = s->rd(s->t, pc), b = s->rd(s->t, pc + 4);
        const int op = (int)(a >> 24), g = (int)(b >> 24 & 15);
        const uint32_t to = set >> g & 1 ? (sg[g] + (b & 0xffffff)) & 0xffffff : s->seg(s->t, b) & 0xffffff;
        pc += 8;
        if (op == dl) {
            if (!(a >> 16 & 0xff)) {
                if (sp == 18) return 0;
                st[sp++] = pc;
            }
            pc = to;
        } else if (op == end) {
            if (!sp) return 0;
            pc = st[--sp];
        } else if (op == 0xff) {
            if (pic) return 0;
            pic = to;
            if (!pic || pic == g_w2s.ca) return 0;
        } else if (op == 0xfd && pic) {
            if (to == g_w2s.ca) corner = 1;
            else if (to == pic && corner) return pic;
        } else if (s->gbi == 2 ? op == 0xdb && (a >> 16 & 0xff) == 6 : op == 0xbc && (a & 0xff) == 6) {
            const int n = (int)((s->gbi == 2 ? a : a >> 8) >> 2 & 15);
            sg[n] = b & 0xffffff; set |= 1u << n;
        } else if (op == 0xe4 || op == 0xe5 || op == 0xf6)
            return 0;
    }
    return 0;
}
/* A quarter of a round wipe: a black rectangle whose texture is its cover (nothing but the texel's alpha is used, the colour is 0), clamped,
 * from its outer end, where the texture starts, to the circle's middle. The rest of the picture beside it is black as well, by fills that
 * end where the quarter does: squeezed, it left the scene in sight between the two, and at the sides before there are any fills (the end of
 * Conker's opening). Its outer end goes on to the picture's side, where the clamp keeps the texture's black edge. Returns 0 when it is
 * something else, 1 the left half, 2 the right. */
static inline int wide2d_wipe(const struct wide2d_win *w, int xl, int yl, int xh, int yh, uint32_t w1, uint32_t h1, int dsdx, uint32_t omh)
{
    const uint32_t *d = g_w2s.td[w1 >> 24 & 7];
    const int s = (int16_t)(h1 >> 16), z = (int)(g_w2s.tz[w1 >> 24 & 7] >> 12 & 0xfff) * 8;       /* (10.5) */
    const int end = s + (int)((int64_t)dsdx * (xh - xl) / 128);
    if ((omh >> 20 & 3) || !g_cc_seen || !dsdx || xh - xl < 32 || yh - yl < 32
        || (g_cc0 & 0x1ef) != 0x1ef || (g_cc1 >> 24 & 15) != 15 || (g_cc1 >> 6 & 7) != 7       /* (colour: 0 - 0) x 0 + 0 */
        || (g_cc1 >> 18 & 0x3f) != 0x3f || (g_cc1 >> 3 & 7) != 7 || (g_cc1 & 7) != 1            /* (alpha: the texel's) */
        || (d[1] >> 8 & 3) != 2)
        return 0;
    if (dsdx > 0)
        return s - z <= 64 || xl <= w->l ? 1 : 0;       /* (cut at the picture's side it starts further on) */
    return end - z <= 64 || xh >= w->r ? 2 : 0;
}
/* A short, isolated label has room for the missing quarter of its width.
 * Keep the run centred. Growing each letter around its own centre instead
 * would close every gap. Require a complete run of whole, like cells. */
static inline int wide2d_label(const struct wide2d_run *q, int x, int y, int n, int h, int c, int edge, int *left)
{
    const struct wide2d_piece *p = q->p;
    int i = q->i - 1, a = i, b = i, gap = h == 5 ? 4 : 0;
    if (g_wide_k != 49152 || i < 0 || i >= q->n || q->np != q->n ||
        p[i].l != x * 4 || p[i].r != (x + n) * 4 || p[i].t != y * 4 || p[i].b != (y + h) * 4)
        return 0;
    while (a > 0 && p[a - 1].t == p[i].t && p[a - 1].r + gap == p[a].l && i - a < 10) a--;
    while (b + 1 < q->n && p[b + 1].t == p[i].t && p[b].r + gap == p[b + 1].l && b - i < 10) b++;
    if (a == b || b - a >= 10 || p[b].r - p[a].l > 160) return 0;
    for (int j = a; j <= b; j++) {
        int width = p[j].r - p[j].l;
        if (p[j].b != p[i].b || (width & 3) || (h == 5 ? width < 4 || width > 20 : width != 32)) return 0;
    }
    /* A neighbouring word on this line must have room for its own expansion too. */
    if ((a && p[a - 1].t == p[i].t && p[a - 1].r > p[a].l - 56 && p[a - 1].l < p[a].l) ||
        (b + 1 < q->n && p[b + 1].t == p[i].t && p[b + 1].l < p[b].r + 56 && p[b + 1].r > p[b].r)) return 0;
    int mid = (p[a].l + p[b].r) / 8;
    int anchor = (c + edge + ((int64_t)(4 * mid - c) * g_wide_k >> 16) + 2) >> 2;
    if (anchor + p[a].l / 4 - mid < 0 || anchor + p[b].r / 4 - mid > 1023) return 0;
    *left = anchor + x - mid;
    return 1;
}

/* Some fonts include transparent padding in the tile (Forsaken's 16x12
 * cells advance by the ink width plus one). Others advance by the tile
 * width (Rocket). Round both cell boundaries the same way and leave the
 * last pixel for the gap, even where two cells would share a pixel. */
static inline int wide2d_spaced(uint16_t v[W2_GN][16], int n, int h, int x, int c, int edge, int p0, int *to)
{
    int at[W2_GN], end = n;
    while (end > 0) {
        int y = 0;
        while (y < h && !v[end - 1][y]) y++;
        if (y < h) break;
        end--;
    }
    if (end < 2 || (h == 12 && end > 9)) return 0;
    int advance = h == 12 ? end + 1 : n;
    int l = (c + edge + ((int64_t)(4 * x - c) * g_wide_k >> 16) + 2) >> 2;
    int r = (c + edge + ((int64_t)(4 * (x + advance) - c) * g_wide_k >> 16) + 2) >> 2;
    int width = r - l - 1;
    if (width > end) width = end;
    if (width < 1 || l < 0 || r > 1023) return 0;
    for (int i = 0; i < end; i++) at[i] = i * width / end;
    if (wide2d_share(v, end, h, width, at, to) < 0) return 0;
    for (int i = 0; i < end; i++) to[i] += l - p0;
    return end;
}

#include "wide_hud.h"

static inline int wide2d_rect0(void *ctx, wide_emit_fn emit, uint32_t w0, uint32_t w1, uint32_t h1, uint32_t h2, uint32_t dm_omh, uint32_t dm_oml, const struct wide2d_src *src)
{
    unsigned xh = (w0 >> 12) & 0xfff, yh = w0 & 0xfff, xl = (w1 >> 12) & 0xfff;
    uint32_t omh = g_om_seen ? g_omh : dm_omh, oml = g_om_seen ? g_oml : dm_oml;
    int copy = ((omh >> 20) & 3) == 2, fill = ((omh >> 20) & 3) == 3;
    int32_t dsdx = (int16_t)(h2 >> 16), c, W;
    struct wide2d_win w;
    int layer;
    wide2d_commit();
    if (g_wide_hud == W2_HUD_OCARINA && copy && !xl && !(w1 & 4095) && xh == 1276 && yh == 20)
        g_w2s.hud.cover = 1; /* first strip of the pause background */
    if (g_w2s.scr && !copy && !fill && !xl && !(w1 & 0xfff) && xh && dsdx > 0 && (w0 >> 24) == 0xe4 && (g_w2s.fx = wide2d_mix(src)) != 0) {
        const int nd = (int)(((int64_t)dsdx * 65536) / g_wide_k);
        return emit(ctx, (w0 & 0xff000fffu) | (uint32_t)wide2d_mix_w((int)xh) << 12, w1) || emit(ctx, h1, (uint32_t)(nd > 32767 ? 32767 : nd) << 16 | (h2 & 0xffff));
    }
    if (wide2d_offscreen()) { g_w2.rect_off++; goto as_is; }
    /* (a few points of the depth image copied into another one for the CPU to read: Perfect Dark's lamps, whose glare shows while they are in sight) */
    if (g_w2s.past && copy && (g_w2s.za & 0x80000000u) && (int)yh == (int)(w1 & 0xfff) && xh - xl <= 12 && g_w2s.ca != (g_w2s.za & 0xffffff)
        && (g_w2s.ld[3] & 0xffffff) - (g_w2s.za & 0xffffff) < (uint32_t)g_w2s.cw * 480) { g_w2.rect_off++; goto as_is; }
    if (g_w2s.fx && g_w2s.ca == g_w2s.fx && (g_w2s.ld[3] & 0xffffff) == g_w2s.fx && !copy && !fill && dsdx == 1024 && xh > xl && (w0 >> 24) == 0xe4) {
        int nl = wide2d_mix_x((int)xl), nr;
        if (nl < 0) nl = 0;
        nr = nl + wide2d_mix_w((int)(xh - xl));
        g_w2.rect_sq++;
        return emit(ctx, (w0 & 0xff000fffu) | (uint32_t)(nr > 0xfff ? 0xfff : nr) << 12, (w1 & 0xff000fffu) | (uint32_t)nl << 12) || emit(ctx, h1, h2);
    }
    layer = g_w2_keep || wide2d_layer(src, w0, w1, copy ? 4 : 0);
    w = wide2d_window();
    wide2d_part(&w);
    c = w.c; W = w.r - w.l;                              /* the centre, 10.2 */
    if ((w0 >> 24) == 0xe4 && !(w1 & 0x80000000u) && xh > xl && !g_w2_keep) {
        const int half = wide2d_wipe(&w, (int)xl, (int)(w1 & 0xfff), (int)xh, (int)yh, w1, h1, dsdx, omh);
        if (half) {
            const int64_t nd = ((int64_t)dsdx * 65536) / g_wide_k, x0 = wide2d_x((int)xl, c), x1 = wide2d_x((int)xh, c);
            int64_t l = half == 1 && x0 > w.l ? w.l : (x0 + 2) & ~3, r = half == 2 && x1 < w.r ? w.r : (x1 + 2) & ~3, s;
            if (l < 0) l = 0;
            if (r > 0xfff) r = 0xfff;
            if (r <= l) return 0;                       /* (all of it left of the picture) */
            s = (int16_t)(h1 >> 16) + (l - x0) * nd / 128;
            s = s > 32767 ? 32767 : s < -32768 ? -32768 : s;
            g_w2.rect_sq++;
            return emit(ctx, (w0 & 0xff000fffu) | (uint32_t)r << 12, (w1 & 0xff000fffu) | (uint32_t)l << 12)
                || emit(ctx, (uint32_t)(uint16_t)s << 16 | (h1 & 0xffff), (uint32_t)(uint16_t)(nd > 32767 ? 32767 : nd < -32768 ? -32768 : nd) << 16 | (h2 & 0xffff));
        }
    }
    /* (a lamp's glow that begins left of the picture: Perfect Dark) */
    if (g_w2s.past && xl >= 0xc00 && !copy && !fill && !(w1 & 0x80000000u)) {
        const int flip = (w0 >> 24) == 0xe5, l = (int)xl - 0x1000, r = xh >= 0xc00 ? (int)xh - 0x1000 : (int)xh;     /* (flipped: T steps along x) */
        int nl = (int)(c + ((int64_t)(l - c) * g_wide_k >> 16)), nr = (int)(c + ((int64_t)(r - c) * g_wide_k >> 16)), sh = 0;
        int nd = (int)((int64_t)(flip ? (int16_t)h2 : dsdx) * 65536 / g_wide_k);
        if (nr <= 0 || nr <= nl) return 0;
        nd = nd > 32767 ? 32767 : nd < -32768 ? -32768 : nd;
        if (nl < 0) { sh = -nl * nd / 128; nl = 0; }    /* (quarter pixels, 5.10 a pixel, S and T in 10.5) */
        h1 = flip ? (h1 & 0xffff0000u) | (uint16_t)((int16_t)h1 + sh) : wide2d_shift_s(h1, sh);
        g_w2.rect_sq++;
        return emit(ctx, (w0 & 0xff000fffu) | (uint32_t)nr << 12, (w1 & 0xff000fffu) | (uint32_t)nl << 12)
            || emit(ctx, h1, flip ? (h2 & 0xffff0000u) | (uint16_t)nd : (uint32_t)(uint16_t)nd << 16 | (h2 & 0xffff));
    }
    if (w1 & 0x80000000u) { g_w2.rect_marked++; goto as_is; }
    /* (as wide as the picture but well inside one side and past the other: a line of text in a wide texture, Bomberman 64's pause page) */
    /* (N64_WIDE_BAR=2: a low strip from side to side over the 3D is a piece of a frame drawn in strips, and the texts in it are squeezed: Excitebike 64's page before a race) */
    const int strip = g_wide_bar == 2 && !fill && (int)(xh - xl) >= W * 9 / 10 && ((int)yh - (int)(w1 & 0xfff)) * 8 < w.b - w.t && (g_wide2d_cur || wide2d_over());
    /* (one colour over all a camera shows, in a picture with a border of its own: the shade behind Rocket - Robot on Wheels' pause menu, 284 of 320 wide) */
    const int shade = (g_wide2d_cur || wide2d_over()) && !copy && !fill && !h2 && g_w2s.vp_sx > 0 && g_w2s.vp_sx * 2 * 4 >= W * 3 && abs((int)xl - (g_w2s.vp_tx - g_w2s.vp_sx)) <= 8
        && abs((int)xh - (g_w2s.vp_tx + g_w2s.vp_sx)) <= 8 && ((int)yh - (int)(w1 & 0xfff)) * 4 >= (w.b - w.t) * 3;
    if (strip) layer = 0;
    else if (fill || shade || ((int)(xh - xl) + (copy ? 4 : 0) >= W * 9 / 10 && !((int)xl > w.l + W / 12 && (int)xh > w.r + W / 24))) {
        if (g_w2s.past && !fill && !copy && (int)yh - (int)(w1 & 0xfff) == 4) {
            if (g_w2s.lna != g_w2s.ca) { g_w2s.lna = g_w2s.ca; g_w2s.ln = 0; }
            if (!g_w2s.ln || g_w2s.lny != (int)(w1 & 0xfff)) { g_w2s.ln++; g_w2s.lny = (int)(w1 & 0xfff); }
        }
        g_w2.rect_full++; goto as_is;
    }
    if (layer) { g_w2.rect_layer++; goto as_is; }
    if (wide2d_is_copy(w1, h1, copy ? dsdx / 4 : dsdx)) { g_w2.rect_frame++; goto as_is; }
    if (wide2d_is_side(&w, (int)xl, (int)(w1 & 0xfff), (int)xh, (int)yh)) { g_w2.rect_side++; goto as_is; }
    if ((w0 >> 24) == 0xe5) {                           /* flipped: T steps along x, with the second step (the sides of World Driver Championship's pause frame) */
        int nxl = wide2d_x((int)xl, c), nxh = wide2d_x((int)xh, c), nd = (int)(((int64_t)(int16_t)h2 << 16) / g_wide_k);
        g_w2.rect_flip++;
        if (copy || (w1 & 0x80000000u) || xh <= xl) goto as_is;
        nxl = (nxl + 2) & ~3; nxh = (nxh + 2) & ~3;
        if (nxl < 0) nxl = 0;
        if (nxh < nxl + 4) nxh = nxl + 4;
        nd = nd > 32767 ? 32767 : nd < -32768 ? -32768 : nd;
        g_w2.rect_sq++;
        return emit(ctx, (w0 & 0xff000fffu) | (uint32_t)nxh << 12, (w1 & 0xff000fffu) | (uint32_t)nxl << 12) || emit(ctx, h1, (h2 & 0xffff0000u) | (uint16_t)nd);
    }
    if (copy && !g_cc_seen) { g_w2.rect_nocc++; goto as_is; }
    if (copy) {
        xh += 4;                                        /* copy mode's lower-right edge is inclusive, 1-cycle's is not */
        yh += 4;
        dsdx /= 4;                                      /* copy mode's 4.0 = one texel a pixel = 1-cycle's 1.0 */
    }
    /* (N64_WIDE_INK=3: a digit up to 4 pixels wide, with room beside it, keeps its width: at 3/4 of it a stroke is lost at any scale, California Speed's total time) */
    if (g_wide_tiny && !copy && dsdx == 1024 && xh > xl && xh - xl <= 16) {
        const int half = (int)(xh - xl) / 2, m = (int)xl + half;
        int l = ((c + (int)((int64_t)(m - c) * g_wide_k >> 16) - half) + 2) & ~3;
        if (l < 0) l = 0;
        g_w2.rect_sq++;
        return emit(ctx, (w0 & 0xff000fffu) | ((uint32_t)l + (xh - xl)) << 12, (w1 & 0xff000fffu) | (uint32_t)l << 12) || emit(ctx, h1, h2);
    }
    {
        int64_t nxl = c + ((int64_t)((int32_t)xl - c) * g_wide_k >> 16), nxh = c + ((int64_t)((int32_t)xh - c) * g_wide_k >> 16);
        int64_t nd = ((int64_t)dsdx * 65536) / g_wide_k;
        /* (a point-sampled sprite drawn larger both ways: squeezed it still shows every texel, and bilinear its last row would mix in the row past it: ISS '98's letters) */
        int big = !copy && ((omh >> 12) & 3) == 0 && (int16_t)h2 > 0 && (int16_t)h2 < 1024 && nd > 0 && nd <= 1024;
        int keyed = wide2d_keyed(omh, src), soft = wide_soften() && !keyed && !big;
        /* (one texel a pixel, from a whole one: filtering changes nothing at 4:3, and squeezed it would be sampled once per N64 pixel at any scale, a stroke in four lost: Star Fox 64's
         * messages. A texture pack's picture is drawn upscaled and filtered already) */
        const int whole = !copy && !wide_soften() && dsdx == 1024 && (int16_t)h2 == 1024 && !(h1 & 0x001f001fu) && !(joey64_rdp_pack && joey64_rdp_pack());
        int point = keyed || whole || ((omh >> 12) & 3) == 0, repoint = !copy && (keyed || whole) && ((omh >> 12) & 3) != 0;
        int relin = !copy && ((omh >> 12) & 3) != 2 && soft;
        /* (filtered and more than a texel a pixel at 4:3 already: squeezed, a stroke falls between two samples: Tony Hawk's Pro Skater's SCORE) */
        const int small = !copy && !point && !wide_soften() && ((omh >> 12) & 3) == 2 && dsdx > 1024 && (int16_t)h2 > 0 && !(w1 & 3) && !(joey64_rdp_pack && joey64_rdp_pack());
        int fine = nd > 0 && (copy || point || small) && !wide_soften(), dt = (int16_t)h2;
        uint32_t s1 = h1;
        int e_ = 0;
        uint32_t nw0, nw1, nh2;
        if (nxl < 0) nxl = 0;
        if (nxh > 0xfff) nxh = 0xfff;
        if (nd > 32767) nd = 32767;
        if (nd < -32768) nd = -32768;
        /* a panel at one side, as high as the picture: its outer side stays there (Pokemon Snap's score and album pages) */
        if (!copy && !((int)xl <= w.l + 4 && (int)xh >= w.r - 4) && ((int)xl <= w.l + 4 || (int)xh >= w.r - 4)
            && xh > xl && ((int)xh - (int)xl) * 5 <= W * 2
            && (((int)(w1 & 0xfff) <= w.t + 4 && (int)yh >= w.b - 8) || wide2d_column(&w, (int)xl, (int)xh))) {
            if ((int)xl <= w.l + 4) nxl = xl;
            else nxh = xh;
            nd = (int64_t)dsdx * (int64_t)((int32_t)xh - (int32_t)xl) / (nxh - nxl);
        }
        if (g_wide_edge > 0 && g_wide2d_cur) {         /* (over a world this task drew: a menu without one stays together) */
            int e = wide2d_edge(&w, (int)xl, (int)(w1 & 0xfff), (int)xh, (int)yh);
            nxl += e; nxh += e; e_ = e;
            if (nxl < 0) nxl = 0;
        }
        if (!soft && !fine && (copy || point))
            h1 = wide2d_shift_s(h1, wide2d_s_shift((int32_t)xh, (int32_t)xl, dsdx, nxh, nxl, nd));
        if (fine && !small)
            h1 = wide2d_fine_t(wide2d_fine_px(h1, &nxl, nxh, &nd, (int64_t)((int32_t)xh - (int32_t)xl) * dsdx, wide2d_up()), (int)(w1 & 0xfff), (int)yh, dt);
        else if (small)
            h1 = wide2d_small_px(h1, &nxl, nxh, &nd, &dt, (int64_t)(((int32_t)(xh - 1) >> 2) - ((int32_t)xl >> 2)) * dsdx, (int)(yh - (w1 & 0xfff)));
        else {
            h1 = wide2d_whole_px(h1, &nxl, nxh, nd, (soft && (copy || relin)) || (!copy && !point) ? (int64_t)((int32_t)xh - (int32_t)xl) * dsdx : 0);
            /* (made filtered, one texel a row: each row keeps the texels its point sampling read, none of the next row's) */
            if (relin && ((omh >> 12) & 3) == 0 && dt == 1024) { h1 &= 0xffffffe0u; s1 &= 0xffffffe0u; }
            if (relin && ((omh >> 12) & 3) == 0 && dsdx == 1024) s1 &= 0xffe0ffffu;     /* (and its columns, where it goes out by column) */
        }
        {   /* it ends at a whole (upscaled) pixel too: that pixel is drawn anyway, but covered in part it let what is behind through between two pieces (Mario Kart 64's portraits) */
            const int64_t q = fine ? wide2d_unit(wide2d_up()) : 4, e = (nxh + q - 1) & ~(q - 1);
            if (nxh != xh && nxh > nxl && e <= 0xfff) nxh = e;
        }
        if (g_wide_hud) {
            const int dx = wide_hud_shift(&g_w2s, g_wide_hud, g_wide_k, g_wide2d_cur, &w, w0, w1);
            nxl += dx; nxh += dx; e_ += dx;
        }
        nw0 = (w0 & 0xff000000u) | ((uint32_t)nxh << 12) | (yh & 0xfff);
        nw1 = (w1 & 0xff000fffu) | ((uint32_t)nxl << 12) | (fine ? WIDE2D_FINE : 0);
        nh2 = ((uint32_t)(uint16_t)nd << 16) | (uint16_t)dt;
        if (copy) {
            /* (what copy mode ignores is put off: perspective, detail and mipmaps, YUV conversion, and the colour key, which made Dark Rift's HUD see-through) */
            uint32_t h = (omh & ~((3u << 20) | (3u << 12) | (7u << 16) | (1u << 19) | (7u << 9) | (1u << 8))) | (6u << 9) | (soft ? (2u << 12) : 0);
            if (emit(ctx, 0xe7000000u, 0) || emit(ctx, h, 0x00504240u) || emit(ctx, 0xfcffffffu, 0xfffcf279u))
                return 1;
        } else if (repoint) {
            if (emit(ctx, 0xe7000000u, 0) || emit(ctx, omh & ~(3u << 12), oml))
                return 1;
        } else if (relin) {
            if (emit(ctx, 0xe7000000u, 0) || emit(ctx, (omh & ~(3u << 12)) | (2u << 12), oml))
                return 1;
        }
        uint16_t v[W2_GN][16];
        int ink = soft && nd > 0 && wide2d_ink((int)xl, (int)(w1 & 0xfff), (int)xh, (int)yh, oml, copy), read = 0;
        if (ink) {
            const int gn = (((int)xh + 3) >> 2) - ((int)xl >> 2), gh = (((int)yh + 3) >> 2) - ((int)(w1 & 0xfff) >> 2), fmt = (int)(g_w2s.td[w1 >> 24 & 7][0] >> 21 & 7);
            read = dsdx == 1024 && gn <= W2_GN && gh <= 16 && wide2d_glyph(src, w1, s1, (int16_t)h2, gn, gh, v);
            int label = g_wide_ink == 5 && g_wide_k == 49152 && read && ((gh == 5 && gn <= 5) || (gh == 12 && gn == 16));
            if (g_wide_ink == 2 || (g_wide_ink == 5 && !label) || gn > 24) ink = read && (fmt == 0 || fmt >= 2) && wide2d_thin(v, gn, gh);
        }
        if (ink) {
            const int x0 = (int)xl >> 2, y0 = (int)(w1 & 0xfff) >> 2, h = (((int)yh + 3) >> 2) - y0;
            int n = (((int)xh + 3) >> 2) - x0, at[W2_GN + 1] = { 0 }, to[W2_GN + 1] = { 0 }, t2[W2_GN + 1] = { 0 };
            if (n > W2_GN) n = W2_GN;
            for (int i = -1; i < n; i++)
                at[i + 1] = (int)(c + e_ + ((int64_t)((x0 + i) * 4 + 2 - c) * g_wide_k >> 16)) >> 2;
            const int before = at[0], p0 = at[1], m = at[n] - p0 + 1;
            for (int i = 0; i < n; i++) to[i] = at[i] = at[i + 1] - p0;
            int left, used = 0;
            if (read && g_wide_k == 49152 && !((xl | xh | w1 | yh) & 3)) {
                if ((g_wide_ink == 4 && h == 8 && n == 8) || (g_wide_ink == 5 && h == 5 && n <= 5)) {
                    if (wide2d_label(&g_w2s.rr, x0, y0, n, h, c, e_, &left)) {
                        for (int i = 0; i < n; i++) to[i] = left - p0 + i;
                        used = n;
                    }
                } else if ((g_wide_ink == 4 && h == 13 && n >= 5 && n <= 15) || (g_wide_ink == 5 && h == 12 && n == 16))
                    used = wide2d_spaced(v, n, h, x0, c, e_, p0, to);
            }
            if (used) n = used;
            else if (read) {
                int a = wide2d_share(v, n, h, m, at, t2), b = -1;
                if (a >= 0) memcpy(to, t2, sizeof(t2));
                if (before == p0) {                     /* its first pixel is the letter's before it too: left to that one unless too much is lost */
                    for (int i = 0; i < n; i++) at[i]--;
                    b = wide2d_share(v, n, h, m - 1, at, t2);
                    if (b >= 0 && (a < 0 || b <= a + 128)) for (int i = 0; i < n; i++) to[i] = t2[i] + 1;
                }
            }
            for (int i = 0, k; i < n; i = k) {          /* columns on pixels next to each other go together */
                const uint32_t p = (uint32_t)(p0 + to[i]) & 0x3ff;
                for (k = i + 1; k < n && to[k] == to[k - 1] + 1; k++) { }
                if (emit(ctx, (w0 & 0xff000000u) | (p + (uint32_t)(k - i)) << 14 | (yh & 0xfff), (w1 & 0xff000fffu) | p << 14) || emit(ctx, wide2d_shift_s(s1, i * dsdx / 32), (uint32_t)(uint16_t)dsdx << 16 | (h2 & 0xffff)))
                    return 1;
            }
            g_w2.rect_ink++;
        } else if (emit(ctx, nw0, nw1) || emit(ctx, h1, nh2))
            return 1;
        if (g_om_seen)
            omh = om_h_eff();
        if (copy && (emit(ctx, 0xe7000000u, 0) || emit(ctx, omh, oml) || emit(ctx, g_cc0, g_cc1)))
            return 1;
        if ((relin || repoint) && (emit(ctx, 0xe7000000u, 0) || emit(ctx, omh, oml)))
            return 1;
        if (relin) g_w2.rect_relin++;
        g_w2.rect_sq++;
        if ((int)xl < c && (int)xh > c) { g_w2s.lr[0] = (int)xl; g_w2s.lr[1] = (int)(w1 & 0xfff); g_w2s.lr[2] = (int)xh + (copy ? 4 : 0); g_w2s.lr[3] = (int)yh + (copy ? 4 : 0); }
        if (copy) g_w2.rect_copy++;
        return 0;
    }
as_is:
    return emit(ctx, w0, w1) || emit(ctx, h1, h2);
}
static inline int wide2d_rect(void *ctx, wide_emit_fn emit, uint32_t w0, uint32_t w1, uint32_t h1, uint32_t h2, uint32_t dm_omh, uint32_t dm_oml, const struct wide2d_src *src)
{
#ifdef WIDE_TRACE
    const unsigned long sq = g_w2.rect_sq;
    const int r = wide2d_rect0(ctx, emit, w0, w1, h1, h2, dm_omh, dm_oml, src);
    WIDE_TR("rect %u,%u..%u,%u om %08x %08x ci %06x -> %s", w1 >> 14 & 0x3ff, w1 >> 2 & 0x3ff, w0 >> 14 & 0x3ff, w0 >> 2 & 0x3ff, g_omh, g_oml, g_w2s.ca, g_w2.rect_sq != sq ? "squeezed" : "as it is");
    return r;
#else
    return wide2d_rect0(ctx, emit, w0, w1, h1, h2, dm_omh, dm_oml, src);
#endif
}

#endif
