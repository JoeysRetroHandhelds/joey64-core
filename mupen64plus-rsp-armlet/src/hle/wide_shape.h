/*
 * Joey64 - wide_shape.h: which shape a picture is shown at with N64_WIDE on
 *
 * A picture with a 3D camera over most of it is drawn wide and shown at 16:9. One without (title screens, logos, menus, a menu with a small
 * 3D view, a flat page a camera looks at squarely) is drawn exactly as with N64_WIDE off and shown at 4:3, so its backgrounds are not stretched and nothing is left in the bars.
 * The display list is read ahead of the task, so a picture's shape is known before its first command: no picture is drawn one way and shown
 * the other. Pure functions on big-endian words read through a callback; tested on the PC on save states (sweep) and by tools/wide.
 *
 * Copyright (C) 2026 Joey64 contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef JOEY64_ARMLET_WIDE_SHAPE_H
#define JOEY64_ARMLET_WIDE_SHAPE_H

#include <stddef.h>
#include <string.h>
#include "wide.h"

#define WS_GX 16
#define WS_GY 12
#define WS_CELLS (WS_GX * WS_GY)
enum { WS_F3D, WS_F3DEX, WS_F3DEX2, WS_F3DEXBG, WS_S2DEX1, WS_S2DEX2, WS_SETA, WS_NONE };     /* (F3DEXBG: F3DEX2 with four triangles in one command) */
typedef uint32_t (*ws_rd_fn)(void *t, uint32_t a);              /* the big-endian word at a RDRAM address */

struct ws_tex { int l, t, r, b; int32_t s, tt, ds, dt; uint32_t a; int w; };    /* a 16-bit image's piece: whole pixels, S/T in 10.5 at its corner, steps 5.10, the image's address and width */
#define WS_TEX 1024
#define WS_CAMS 16
#define WS_MTX 11
#define WS_GEO_IN 20                    /* a 2D page has less 3D than this on it (percent), and stays one below WS_GEO_OUT */
#define WS_GEO_OUT 22
#define WS_STOOD 16                     /* a page whose background has been the same for this many lists... */
#define WS_GEO_STOOD 45                 /* ...stays one below this: something large passes over it (the ship on Bomberman Hero's planet pages) */
#define WS_RELIEF 0.2f                  /* corners loaded together that lie further apart than this are a scene */
#define WS_IDLE 12                      /* so many refreshes without a task: another scene */
/* what the RDP keeps from task to task: a picture can be made of several. pg: the image of a page whose first task had its background, with what that
 * task covered (2D, 3D): the 3D its next tasks draw is judged together with it (Jikkyou J.League Perfect Striker's players on its team pages) */
struct ws_rdp { uint32_t cimg; int cw, cur, sc[4]; uint32_t pg; int pbgc, pgeo; uint8_t pgg[WS_CELLS]; int most; };   /* most: 3D is counted up to this (0: WS_GEO_OUT) */
struct ws_scan {
    int ok;                             /* the list was read to its end, or to a camera over the whole picture */
    int n;                              /* commands read */
    uint32_t cimg;                      /* the picture's colour image (0: none set) */
    int cw, box[4];                     /* its width, and what the scissors in it cover */
    int cam, inner;                     /* the cells the cameras cover (percent); 1: the whole picture drawn smaller about its centre */
    int scene;                          /* pictures with a camera are no pages in this microcode's games */
    int full;                           /* something is drawn over the whole picture (a fill, one rectangle), 2: a fill */
    int draws;                          /* textured draws into the picture (a fill or an untextured fade is none) */
    int bgc, geo;                       /* percent of the picture: 2D images drawn before any camera's triangle; the cameras' triangles */
    uint32_t bgh;                       /* those images' pieces: where they lie, what they show */
    uint8_t gb[WS_CELLS], gg[WS_CELLS];
    float relief, xl, xr;               /* while not deep: the deepest of those loads (a share of its W), and how far left and right the cameras' corners lie (clip X / W) */
    int vw;                             /* how wide the viewport of those corners is */
    int sheet;                          /* a page drawn as a shallow relief that ends just past the 4:3 sides (World Cup 98's and Rush 2's menus) */
    int plane;                          /* the cameras show only planes that face them: a 2D page drawn in 3D (Kirby 64's pause; Toy Story 2's logos and title, its corners placed by hand; WCW Backstage Assault's title, in layers) */
    int shade;                          /* a camera's backdrop of shading alone over the whole picture (wide_shade_grid): it is drawn as wide as the picture, so what is on it is no page */
    uint32_t shim;                      /* the colour image it was drawn into */
    int deep;                           /* corners loaded together under a camera lie at different depths (clip W): it shows more than pages that face it */
    int over;                           /* a page after a camera's few triangles: images from side to side, strip after strip, over the whole picture (The New Tetris) */
    int ncam, cams[WS_CAMS][4], ntex;
    struct ws_tex tex[WS_TEX];
};

static inline uint32_t ws_seg(const uint32_t *seg, uint32_t a) { return (seg[a >> 24 & 15] + (a & 0xffffff)) & 0x7fffff; }
static inline int ws_h(ws_rd_fn rd, void *t, uint32_t a) { uint32_t w = rd(t, a & ~3u); return (int16_t)(a & 2 ? w : w >> 16); }
static inline void ws_mtx(ws_rd_fn rd, void *t, uint32_t a, struct f3d_mtx *m)
{
    for (int i = 0; i < 16; i++) {
        m->i[i / 4][i % 4] = (int16_t)ws_h(rd, t, a + 2 * i);
        m->f[i / 4][i % 4] = (uint16_t)ws_h(rd, t, a + 32 + 2 * i);
    }
}
/* the kind of a microcode by its data's version string */
static inline int ws_kind_of(const char *s)
{
    const char *g = strstr(s, "fifo ");
    int v2;
    if (!g) g = strstr(s, "xbus ");
    if (g) for (g += 5; *g == ' '; g++) ;
    v2 = g && *g == '2';
    if (strstr(s, "S2DEX"))
        return v2 ? WS_S2DEX2 : WS_S2DEX1;
    if (v2 && strstr(s, "F3DEXBG"))
        return WS_F3DEXBG;
    if (strstr(s, "F3D") || strstr(s, "L3D"))
        return v2 ? WS_F3DEX2 : WS_F3DEX;
    return strstr(s, "SW Version") ? WS_F3D : WS_NONE;
}
/* a microcode whose data has no version string, by its first 256 bytes (FNV-1a over the words). SETA's games (Pachinko 365 Nichi, Morita Shougi 64,
 * Eikou no Saint Andrews): plain F3D lists. Their pages have no camera; a painted course behind the golfer is no page */
static inline int ws_unnamed(ws_rd_fn rd, void *t, uint32_t data)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < 0x100; i += 4)
        h = (h ^ rd(t, (data + i) & 0x7ffffc)) * 16777619u;
    return h == 0xb245be1eu ? WS_SETA : WS_NONE;
}
static inline int ws_kind_at(ws_rd_fn rd, void *t, uint32_t data)
{
    char b[0x801];
    for (int i = 0; i < 0x800; i += 4) {
        uint32_t w = rd(t, (data + i) & 0x7ffffc);
        for (int k = 0; k < 4; k++) {
            char c = (char)(w >> (24 - 8 * k));
            b[i + k] = c >= 32 && c < 127 ? c : ' ';
        }
    }
    b[0x800] = 0;
    { char *p = strstr(b, "RSP "); return p ? (p[60 < 0x800 - (p - b) ? 60 : 0x800 - (p - b)] = 0, ws_kind_of(p)) : ws_unnamed(rd, t, data); }
}
/* the microcode whose data these n bytes are: 1 a line microcode (L3DEX), 0 another, -1 no name in them. The names stand at 0x138, 0x139, 0x270 or
 * 0x2b0; behind those a copy can go on into the data of the next microcode. */
static inline int ws_line_text(ws_rd_fn rd, void *t, uint32_t data, uint32_t n)
{
    char b[0x301];
    const char *p;
    if (n > 0x300) n = 0x300;
    n &= ~3u;
    for (uint32_t i = 0; i < n; i++) {
        const char c = (char)(rd(t, (data + i) & 0x7ffffc) >> (24 - 8 * ((data + i) & 3)));
        b[i] = c >= 32 && c < 127 ? c : ' ';
    }
    b[n] = 0;
    p = strstr(b, "RSP Gfx ");
    if (!p)
        p = strstr(b, "RSP SW ");
    if (!p)
        return -1;
    { const char *l = strstr(p, "L3DEX"); return l && l - p < 24; }
}
/* the picture is at least what a draw's scissor covers in its image; a scissor taller than any picture says nothing of its height */
static inline void ws_box(struct ws_scan *s, const int *sc)
{
    int r = sc[2] < s->cw ? sc[2] : s->cw, b = sc[3];
    if ((b - sc[1]) * 10 > s->cw * 9) b = s->cw >= 600 ? 480 : 240;
    if (!s->box[2]) { s->box[0] = sc[0]; s->box[1] = sc[1]; s->box[2] = r; s->box[3] = b; return; }
    if (sc[0] < s->box[0]) s->box[0] = sc[0];
    if (sc[1] < s->box[1]) s->box[1] = sc[1];
    if (r > s->box[2]) s->box[2] = r;
    if (b > s->box[3]) s->box[3] = b;
}
static inline int ws_cover(const struct ws_scan *s, int *inner)
{
    int n = 0, L = s->box[0], T = s->box[1], W = s->box[2] - L, H = s->box[3] - T;
    *inner = 0;
    if (W <= 0 || H <= 0)
        return 0;
    for (int i = 0; i < WS_CELLS; i++) {
        int x = L + W * (2 * (i % WS_GX) + 1) / (2 * WS_GX), y = T + H * (2 * (i / WS_GX) + 1) / (2 * WS_GY);
        for (int k = 0; k < s->ncam; k++)
            if (x >= s->cams[k][0] && y >= s->cams[k][1] && x < s->cams[k][2] && y < s->cams[k][3]) { n++; break; }
    }
    for (int k = 0; k < s->ncam; k++) {
        const int *c = s->cams[k];
        int w = c[2] - c[0], h = c[3] - c[1];
        if (abs(c[0] + c[2] - 2 * L - W) * 50 <= 3 * W && abs(c[1] + c[3] - 2 * T - H) * 50 <= 6 * H && abs(w * H - h * W) * 20 <= w * H)
            *inner = 1;
    }
    return n * 100 / WS_CELLS;
}

/* the cells a rectangle or a triangle covers (their middles). A triangle's corners are clip X Y W; no clipping needed: homogeneous edges */
static inline void ws_hash(struct ws_scan *s, uint32_t a, uint32_t b, uint32_t c) { s->bgh = ((s->bgh ^ a) * 0x01000193u ^ b) * 0x01000193u ^ c; }
static inline void ws_mark(const struct ws_scan *s, uint8_t *g, int *n, int l, int t, int r, int b)
{
    int L = s->box[0], T = s->box[1], W = s->box[2] - L, H = s->box[3] - T, k = 0;
    if (W <= 0 || H <= 0) { L = T = 0; W = s->cw; H = s->cw * 3 / 4; }
    for (int i = 0; i < WS_CELLS; i++) {
        int x = L + W * (2 * (i % WS_GX) + 1) / (2 * WS_GX), y = T + H * (2 * (i / WS_GX) + 1) / (2 * WS_GY);
        if (x >= l && x < r && y >= t && y < b) g[i] = 1;
        k += g[i];
    }
    *n = k * 100 / WS_CELLS;
}
static inline void ws_marktri(const struct ws_scan *s, uint8_t *g, int *n, const float *a, const float *b, const float *c, const int *vp, const int *sc)
{
    float m[3][3], d, px[3], py[3], pw[3];
    int L = s->box[0], T = s->box[1], W = s->box[2] - L, H = s->box[3] - T, k = 0;
    float hx = (vp[2] - vp[0]) * 0.5f, hy = (vp[3] - vp[1]) * 0.5f;
    if (W <= 0 || H <= 0) { L = T = 0; W = s->cw; H = s->cw * 3 / 4; }
    if (hx <= 0 || hy <= 0) return;
    px[0] = a[0]; py[0] = a[1]; pw[0] = a[2]; px[1] = b[0]; py[1] = b[1]; pw[1] = b[2]; px[2] = c[0]; py[2] = c[1]; pw[2] = c[2];
    if (pw[0] <= 0 && pw[1] <= 0 && pw[2] <= 0) return;
    for (int i = 0; i < 3; i++) {
        int u = (i + 1) % 3, v = (i + 2) % 3;
        m[i][0] = py[u] * pw[v] - pw[u] * py[v]; m[i][1] = pw[u] * px[v] - px[u] * pw[v]; m[i][2] = px[u] * py[v] - py[u] * px[v];
    }
    d = px[0] * m[0][0] + py[0] * m[0][1] + pw[0] * m[0][2];
    if (d == 0) return;
    /* only the cells the triangle, the viewport and the scissor can reach */
    int x0 = sc[0] > vp[0] ? sc[0] : vp[0], y0 = sc[1] > vp[1] ? sc[1] : vp[1], x1 = sc[2] < vp[2] ? sc[2] : vp[2], y1 = sc[3] < vp[3] ? sc[3] : vp[3];
    if (pw[0] > 0 && pw[1] > 0 && pw[2] > 0) {
        float lx = 1e9f, hx1 = -1e9f, ly = 1e9f, hy1 = -1e9f;
        for (int i = 0; i < 3; i++) {
            float x = vp[0] + hx * (1 + px[i] / pw[i]), y = vp[1] + hy * (1 - py[i] / pw[i]);
            if (x < lx) lx = x;
            if (x > hx1) hx1 = x;
            if (y < ly) ly = y;
            if (y > hy1) hy1 = y;
        }
        if (lx > x0) x0 = lx < x1 ? (int)lx : x1;
        if (ly > y0) y0 = ly < y1 ? (int)ly : y1;
        if (hx1 < x1) x1 = hx1 > x0 ? (int)hx1 + 1 : x0;
        if (hy1 < y1) y1 = hy1 > y0 ? (int)hy1 + 1 : y0;
    }
    if (x0 >= x1 || y0 >= y1) return;
    int c0 = (x0 - L) * WS_GX / W - 1, c1 = (x1 - L) * WS_GX / W + 1, r0 = (y0 - T) * WS_GY / H - 1, r1 = (y1 - T) * WS_GY / H + 1;
    if (c0 < 0) c0 = 0;
    if (r0 < 0) r0 = 0;
    if (c1 >= WS_GX) c1 = WS_GX - 1;
    if (r1 >= WS_GY) r1 = WS_GY - 1;
    for (int cy = r0; cy <= r1; cy++) for (int cx = c0; cx <= c1; cx++) {
        int x = L + W * (2 * cx + 1) / (2 * WS_GX), y = T + H * (2 * cy + 1) / (2 * WS_GY), in = !g[cy * WS_GX + cx] && x >= x0 && y >= y0 && x < x1 && y < y1;
        float nx = (x - vp[0]) / hx - 1, ny = 1 - (y - vp[1]) / hy, w = 0;
        for (int j = 0; j < 3 && in; j++) { float q = (m[j][0] * nx + m[j][1] * ny + m[j][2]) / d; if (q < 0) in = 0; w += q; }
        if (in && w > 0) { g[cy * WS_GX + cx] = 1; k = 1; }
    }
    if (!k) return;
    k = 0;
    for (int i = 0; i < WS_CELLS; i++) k += g[i];
    *n = k * 100 / WS_CELLS;
}

/* the last cycle's blender: colour in * 0 + colour in * 1 is opaque too */
static inline int ws_opaque(int cyc, uint32_t oml)
{
    const int k = cyc == 1 ? 2 : 0;
    return cyc >= 2 || !(oml & 0x4000) || ((oml >> (26 - k) & 3) == 3 && (oml >> (18 - k) & 3) == 2);
}
/* the list draws an opaque single-colour rectangle over all the cameras seen so far: what they drew is gone (Kirby 64's pause page) */
static inline int ws_covered(const struct ws_scan *s, const int *sc, uint32_t a, uint32_t b, int cyc, uint32_t oml)
{
    int r[4] = { (int)(b >> 14 & 0x3ff), (int)(b >> 2 & 0x3ff), (int)(a >> 14 & 0x3ff) + (cyc >= 2), (int)(a >> 2 & 0x3ff) + (cyc >= 2) };
    if (!ws_opaque(cyc, oml)) return 0;
    for (int i = 0; i < 2; i++) { if (r[i] < sc[i]) r[i] = sc[i]; if (r[2 + i] > sc[2 + i]) r[2 + i] = sc[2 + i]; }
    for (int i = 0; i < s->ncam; i++)
        if (r[0] > s->cams[i][0] + 1 || r[1] > s->cams[i][1] + 1 || r[2] < s->cams[i][2] - 1 || r[3] < s->cams[i][3] - 1) return 0;
    return s->ncam > 0;
}
static inline void ws_carry(struct ws_scan *s, const struct ws_rdp *z)      /* the image was set, nothing drawn yet */
{
    const int on = z->pg && z->pg == s->cimg;
    s->bgc = on ? z->pbgc : 0;
    s->geo = on ? z->pgeo : 0;
    if (on) memcpy(s->gg, z->pgg, sizeof(s->gg));
    else memset(s->gg, 0, sizeof(s->gg));
}
static inline void ws_scan(struct ws_scan *s, ws_rd_fn rd, void *t, uint32_t pc, int kind, struct ws_rdp *z)
{
    uint32_t seg[16] = { 0 }, ret[18], timg = 0, zimg = 0xffffffffu, la = 0, half1 = 0;
    int sp = 0, *sc = z->sc, vp[4] = { 0, 0, 0, 0 }, have_pj = 0, cam = 0, added = 0, texon = 0, copy = 0;
    int tw = 0, tsz = 0, tfm = 0, lw = 0, lblock = 0, lus = 0, lut = 0, l16 = 0, l32 = 0, tus[8] = { 0 }, tut[8] = { 0 }, tl[8] = { 0 };
    struct f3d_mtx pj, m, r, mv[WS_MTX], fmt;
    int forced = 0, fcam = 0;                            /* the game puts the product there itself (gSPForceMatrix): fmt; one of them was a camera's */
    int mi = 0, mvok = 0, nin = 0, cov = 0, ct = 0;       /* ct: a camera's triangle was seen, so what comes now is not behind the 3D */
    int ntri = 0, above = 0, below = -9, strips = 0;    /* the cameras' triangle commands; the images from side to side below each other: the first's top, the last's bottom, how many */
    int lite = 0, cyc = 0, shcc = 0;                              /* lite: the shape is clear unless something covers it, so only that is looked for */
    uint32_t oml = 0x4000;
    int tu = -1, td = 0, te = 0, tb = -1, nim = 0, tiled = 0;      /* opaque image tiles after the cameras: this row's top, bottom and right end so far, the bottom of the full rows above it */
    uint32_t im[8], camim = 0;                          /* the images drawn into so far, and the one the last triangles went into */
    float vx[128][3], vw[128], lw0[256], lw1[256];      /* how deep each corner lies, and the corners in use of each load */
    uint8_t vl[128] = { 0 }, load = 0;                  /* the load a corner came with (0: not under a camera) */
    memset(vx, 0, sizeof(vx));
    const int most = z->most ? z->most : WS_GEO_OUT;
    memset(s, 0, offsetof(struct ws_scan, tex));
    if (kind >= WS_NONE)
        return;
    if (kind == WS_SETA) { kind = WS_F3D; s->scene = 1; }
    if (!sc[2]) sc[2] = sc[3] = 1024;
    if (!z->cw) { z->cw = 320; z->cur = 1; }            /* (a list from a save state: its colour image was set before) */
    s->cimg = z->cimg;
    s->cw = z->cw;
    if (z->pg) ws_carry(s, z);
    pc &= 0x7ffff8;
    while (s->n < 40000) {
        uint32_t a = rd(t, pc), b = rd(t, pc + 4);
        unsigned op = a >> 24;
        int ex2 = kind == WS_F3DEX2 || kind == WS_F3DEXBG || kind == WS_S2DEX2, spr = kind == WS_S2DEX1 || kind == WS_S2DEX2;
        s->n++;
        pc = (pc + 8) & 0x7ffff8;
        if (s->ncam && (!s->over || tiled) && z->cur) {
            if (ex2 ? op >= 5 && op <= 7 : op == 0xbf || op == 0xb1 || op == 0xb5) { ntri++; camim = s->cimg; tu = tb = -1; if (tiled) s->over = tiled = 0; }     /* (Mario Tennis draws its players over a stored picture of the court) */
            if (op == 0xe4 && ws_opaque(cyc, oml)) {    /* Indy Racing 2000's start page: tiles over a whole hidden race */
                int own = s->cimg != camim;             /* (Mario Tennis copies its depth and its picture about in strips) */
                for (int i = 0; i < nim && i < 8; i++) own |= la >= im[i] && la < im[i] + (uint32_t)s->cw * 480;
                const int l = (int)(b >> 14 & 0x3ff), u = (int)(b >> 2 & 0x3ff), e = (int)(a >> 14 & 0x3ff) + (cyc >= 2), d = (int)(a >> 2 & 0x3ff) + (cyc >= 2);
                if (l <= s->box[0] + 1 && (u <= s->box[1] + 1 || (tb >= 0 && abs(u - tb) <= 1))) { tu = u; td = d; te = e; }
                else if (tu >= 0 && u == tu && d == td && l <= te + 1) { if (e > te) te = e; }
                else tu = -1;
                if (cyc < 2 && (oml & 0x1000)) {        /* only its solid texels are drawn: a palette's aren't looked up (Bakushou Jinsei 64's overlay) */
                    own |= !l16 && !l32;
                    for (int i = 0; i < 16 && !own; i++) {
                        const uint32_t at = la + (uint32_t)((e - l) * (d - u) * i / 16) * (l32 ? 4 : 2);
                        const uint32_t x = rd(t, at & 0x7ffffc);
                        own = l32 ? (x & 0xff) < 0xf0 : !(x >> (at & 2 ? 0 : 16) & 1);
                    }
                }
                if (own) tu = tb = -1;
                if (tu >= 0 && te >= s->box[2] - 1) { tb = td; tu = -1; if (!s->over) s->over = tiled = s->box[2] > s->box[0] && tb >= s->box[3] - 1; }
            }
            if (op == 0xe4 && ntri <= 64 && !s->over) {
                const int l = (int)(b >> 14 & 0x3ff), u = (int)(b >> 2 & 0x3ff), e = (int)(a >> 14 & 0x3ff) + 1, d = (int)(a >> 2 & 0x3ff) + 1, W = s->box[2] - s->box[0];
                if (l <= s->box[0] + 4 && e >= s->box[2] - 4 && W > 0 && d - u <= W / 8) {
                    if (abs(u - below) > 1) { above = u; strips = 0; }
                    below = d; strips++;
                    s->over = strips >= 8 && above <= s->box[1] + 8 && below >= s->box[3] - 16;
                }
            }
        }
        if (lite) {
            if (op == 0xe4 || op == 0xe5) { pc = (pc + 16) & 0x7ffff8; continue; }
            if (spr ? op < 0xaf || op == 0xda || op == 0xdc : ex2 ? op < 0xd7 || op == 0xd8 || (op == 0xda && ((a ^ 1) & 5) != 5 && !(a & 4)) : (op < 0xaf && op != 0x01 && op != 0x03 && op != 0x06) || (op >= 0xb1 && op <= 0xb3) || op == 0xb5 || op == 0xb6 || op == 0xbd || op == 0xbf || (op == 0x01 && !(a >> 16 & 1)))
                if (op != (ex2 ? 0xdeu : 0x06u)) continue;
            if (op > 0xef && op != 0xf3 && op != 0xf4 && op != 0xf6 && op < 0xfd) continue;
        }
        if (op >= 0xe4 && op != 0xe8 && op != 0xe7 && op != 0xe6 && op != 0xe9) {       /* the RDP's own */
            if (op == 0xff) {
                int w = (int)(a & 0xfff) + 1;
                z->cur = w >= 256 && w <= 640;
                if (z->cur) {
                    uint32_t at = ws_seg(seg, b);
                    im[nim++ & 7] = at;
                    if (at == zimg) { z->cur = 0; continue; }
                    if (at != s->cimg && !s->draws && !s->ncam) memset(s->box, 0, sizeof(s->box));
                    s->cimg = z->cimg = at; s->cw = z->cw = w;
                    if (z->pg && !s->draws && !s->ncam) ws_carry(s, z);
                }
            } else if (op == 0xed) {
                sc[0] = (int)(a >> 14 & 0x3ff);
                if (sc[0] >= 1024 - 40 && (b >> 12 & 0xfff) < (a >> 12 & 0xfff)) sc[0] = 0;     /* (begins left of the picture: wide2d_outside) */
                sc[1] = (int)(a >> 2 & 0x3ff); sc[2] = (int)((b >> 12 & 0xfff) + 3) >> 2; sc[3] = (int)((b & 0xfff) + 3) >> 2;
                if (added) added = 2;                   /* (Donkey Kong 64 draws a room through its doors, a scissor each) */
            } else if (op == 0xfe) { zimg = ws_seg(seg, b);
            } else if (op == 0xfd) { timg = ws_seg(seg, b); tw = (int)(a & 0xfff) + 1; tsz = a >> 19 & 3; tfm = a >> 21 & 7;
            } else if (op == 0xf5) { int k = b >> 24 & 7; tl[k] = a >> 9 & 0x1ff;
            } else if (op == 0xf2) { int k = b >> 24 & 7; tus[k] = a >> 12 & 0xfff; tut[k] = a & 0xfff;
            } else if (op == 0xf4 || op == 0xf3) { la = timg; lw = tw; lblock = op == 0xf3; lus = a >> 12 & 0xfff; lut = a & 0xfff; l16 = tsz == 2 && !tfm; l32 = tsz == 3 && !tfm;
            } else if (op == 0xfc) { shcc = wide_shade_cc(a, b);
            } else if (op == 0xef) { cyc = a >> 20 & 3; copy = cyc == 2; oml = b;
            } else if (op == 0xe4 || op == 0xe5) {
                uint32_t h1 = rd(t, pc + 4), h2 = rd(t, pc + 12);
                int k = b >> 24 & 7;
                pc = (pc + 16) & 0x7ffff8;
                if (!z->cur) continue;
                s->draws++;
                if (op == 0xe4 && !ct && s->bgc < 70) ws_hash(s, a, b, h1 ^ la);
                if (op == 0xe4 && !ct && s->bgc < 70) ws_mark(s, s->gb, &s->bgc, (int)(b >> 14 & 0x3ff), (int)(b >> 2 & 0x3ff), (int)(a >> 14 & 0x3ff) + copy, (int)(a >> 2 & 0x3ff) + copy);
                if (op == 0xe4 && l16 && s->ntex < WS_TEX && (!lblock || tl[k])) {
                    struct ws_tex *x = &s->tex[s->ntex++];
                    x->l = (int)(b >> 14 & 0x3ff); x->t = (int)(b >> 2 & 0x3ff); x->r = (int)(a >> 14 & 0x3ff) + copy; x->b = (int)(a >> 2 & 0x3ff) + copy;
                    x->ds = (int16_t)(h2 >> 16); x->dt = (int16_t)h2;
                    if (copy) x->ds /= 4;
                    x->s = (int16_t)(h1 >> 16) - tus[k] * 8 + (lblock ? 0 : lus * 8); x->tt = (int16_t)h1 - tut[k] * 8 + (lblock ? 0 : lut * 8);
                    x->a = la; x->w = lblock ? tl[k] * 4 : lw;
                }
            }
            if (op == 0xf6 && z->cur && s->ncam && ws_covered(s, sc, a, b, cyc, oml)) {    /* the picture starts again here */
                s->ncam = s->draws = s->ntex = s->bgc = s->geo = s->over = 0;
                s->bgh = 0;
                ntri = strips = tiled = 0; tu = tb = -1;
                s->deep = s->shade = 0; s->relief = s->xl = s->xr = 0;
                memset(s->gb, 0, sizeof(s->gb)); memset(s->gg, 0, sizeof(s->gg));
                s->ok = s->full = lite = ct = added = nin = mi = mvok = 0;
            }
            if ((op == 0xe4 || op == 0xf6) && z->cur) {
                int W, H, l = (int)(b >> 14 & 0x3ff), u = (int)(b >> 2 & 0x3ff), e = (int)(a >> 14 & 0x3ff), d = (int)(a >> 2 & 0x3ff);
                ws_box(s, sc);
                if (l < sc[0]) l = sc[0];
                if (u < sc[1]) u = sc[1];
                if (e > sc[2]) e = sc[2];
                if (d > sc[3]) d = sc[3];
                W = s->box[2] - s->box[0]; H = s->box[3] - s->box[1];
                if ((e - l) * 20 >= W * 19 && (d - u) * 20 >= H * 19)
                    s->full = op == 0xf6 ? 2 : s->full ? s->full : 1;
            }
            continue;
        }
        if (op == (ex2 ? 0xdeu : 0x06u)) {
            if (!(a >> 16 & 0xff)) { if (sp == 18) { if (lite) break; return; } ret[sp++] = pc; }
            pc = ws_seg(seg, b) & 0x7ffff8;
        } else if (op == (ex2 ? 0xdfu : 0xb8u)) {
            if (!sp) { s->ok = 1; break; }
            pc = ret[--sp];
        } else if (op == (ex2 ? 0xdbu : 0xbcu)) {
            int ix = ex2 ? a >> 16 & 0xff : a & 0xff, o = ex2 ? a & 0xffff : a >> 8 & 0xffff;
            if (ix == 6) seg[o >> 2 & 15] = b & 0xffffff;
        } else if (op == (ex2 ? 0xe1u : 0xb4u)) { half1 = b;
        } else if (op == (ex2 ? 0xddu : 0xafu)) {               /* another microcode from here */
            int k = ws_kind_at(rd, t, ws_seg(seg, half1));
            if (k == WS_NONE) { if (lite) break; return; }
            kind = k; have_pj = cam = forced = 0;
        } else if (op == (ex2 ? 0xe3u : 0xbau)) {
            int len = ex2 ? (int)(a & 0xff) + 1 : (int)(a & 0xff), sh = ex2 ? 32 - len - (int)(a >> 8 & 0xff) : (int)(a >> 8 & 0xff);
            if (sh <= 20 && sh + len >= 22) { cyc = b >> 20 & 3; copy = cyc == 2; }
        } else if (op == (ex2 ? 0xe2u : 0xb9u)) {
            int len = ex2 ? (int)(a & 0xff) + 1 : (int)(a & 0xff), sh = ex2 ? 32 - len - (int)(a >> 8 & 0xff) : (int)(a >> 8 & 0xff);
            if (sh >= 0 && len > 0 && sh + len <= 32) { uint32_t k = (len == 32 ? 0xffffffffu : (1u << len) - 1) << sh; oml = (oml & ~k) | (b & k); }
        } else if (spr) {
            int bg = kind == WS_S2DEX2 ? op == 0x09 ? 1 : op == 0x0a ? 2 : 0 : op == 0x01 ? 1 : op == 0x02 ? 2 : 0;
            if (bg && z->cur) {
                uint32_t p = ws_seg(seg, b);
                int ix = ws_h(rd, t, p) & 0xffff, iw = ws_h(rd, t, p + 2) & 0xffff, fx = ws_h(rd, t, p + 4), fw = ws_h(rd, t, p + 6) & 0xffff;
                int iy = ws_h(rd, t, p + 8) & 0xffff, fy = ws_h(rd, t, p + 12), fh = ws_h(rd, t, p + 14) & 0xffff, fs = ws_h(rd, t, p + 22) & 0xffff;
                s->draws++;
                ws_box(s, sc);
                if (!ct && s->bgc < 70) ws_hash(s, (uint32_t)fx << 16 ^ (uint32_t)fy, (uint32_t)fw << 16 ^ (uint32_t)fh, (uint32_t)ix << 16 ^ (uint32_t)iy ^ rd(t, p + 16));
                if (!ct && s->bgc < 70) ws_mark(s, s->gb, &s->bgc, fx / 4, fy / 4, (fx + fw) / 4, (fy + fh) / 4);
                if (fs == 0x0002 && s->ntex < WS_TEX) {
                    struct ws_tex *x = &s->tex[s->ntex++];
                    x->l = fx / 4; x->t = fy / 4; x->r = (fx + fw) / 4; x->b = (fy + fh) / 4; x->s = ix; x->tt = iy; x->ds = x->dt = 1024;
                    if (bg == 1) { x->ds = ws_h(rd, t, p + 28) & 0xffff; x->dt = ws_h(rd, t, p + 30) & 0xffff; }
                    x->a = ws_seg(seg, rd(t, p + 16)); x->w = iw / 4;
                }
            } else if (z->cur && (kind == WS_S2DEX2 ? op == 1 || op == 2 || op == 0xda : op >= 3 && op <= 4))
                s->draws++;
        } else if (op == (ex2 ? 0xdau : 0x01u)) {
            unsigned fl = ex2 ? (a & 0xff) ^ 1 : a >> 16 & 0xff;
            if (forced) { forced = 0; cam = have_pj && wide_is_perspective(&pj); added = 0; }
            if (fl & (ex2 ? 4 : 1)) {
                ws_mtx(rd, t, ws_seg(seg, b), &m);
                if ((fl & 2) || !have_pj) pj = m;
                else { f3d_mtx_mul_scalar(&m, &pj, &r); pj = r; }
                have_pj = 1; added = 0;
                cam = wide_is_perspective(&pj);
            } else {
                ws_mtx(rd, t, ws_seg(seg, b), &m);
                if ((fl & (ex2 ? 1 : 4)) && mi + 1 < WS_MTX) { mv[mi + 1] = mv[mi]; mi++; }
                if ((fl & 2) || !mvok) mv[mi] = m;
                else { f3d_mtx_mul_scalar(&m, &mv[mi], &r); mv[mi] = r; }
                mvok = 1;
            }
        } else if (op == (ex2 ? 0xd8u : 0xbdu)) {
            mi -= ex2 ? (int)(b / 64) : 1;
            if (mi < 0) mi = 0;
        } else if (op == (ex2 ? 0x01u : 0x04u)) {
            /* only while it can change the answer: the 2D behind the cameras, the 3D on a full page, and whether the cameras show more than pages */
            int xy = cam ? !s->deep || (s->bgc >= 70 && s->geo < most) : !ct && s->bgc < 70, dw = cam && !s->deep;
            if (z->cur) {
                int nv = ex2 ? (int)(a >> 12 & 0xff) : kind == WS_F3D ? (int)(a >> 20 & 15) + 1 : (int)(a >> 10 & 0x3f);
                int v0 = ex2 ? (int)(a >> 1 & 0x7f) - nv : kind == WS_F3D ? (int)(a >> 16 & 15) : (int)(a >> 17 & 0x7f);
                uint32_t p = ws_seg(seg, b);
                double c[4][4];
                if (!((have_pj || forced) && (xy || dw))) { for (int i = 0; i < nv && !s->deep; i++) if (v0 + i >= 0 && v0 + i < 128) vl[v0 + i] = 0; continue; }
                if (cam) { if (!++load) load = 1; lw0[load] = 1e30f; lw1[load] = -1e30f; }
                if (forced) r = fmt;
                else if (!mvok) { if (cam) s->deep = 1; continue; }
                else f3d_mtx_mul_scalar(&mv[mi], &pj, &r);
                for (int i = 0; i < 4; i++) for (int k = 0; k < 4; k++) c[i][k] = r.i[i][k] + r.f[i][k] / 65536.0;
                if (cam && shcc && !(s->shade && s->shim == s->cimg) && nv >= WIDE_SHADE_N && nv <= 32) {
                    double q[32][3];
                    for (int i = 0; i < nv; i++) for (int k = 0; k < 3; k++) q[i][k] = ws_h(rd, t, p + 16 * (uint32_t)i + 2 * (uint32_t)k);
                    if (wide_shade_grid((const double (*)[4])c, (const double (*)[3])q, (unsigned)nv, rd, t, (pc - 8) & 0x7ffff8, ex2 ? 2 : kind == WS_F3D ? 0 : 1)) { s->shade = 1; s->shim = s->cimg; }
                }
                for (int i = 0; i < nv; i++, p += 16) {
                    double x = ws_h(rd, t, p), y = ws_h(rd, t, p + 2), h = ws_h(rd, t, p + 4), w = x * c[0][3] + y * c[1][3] + h * c[2][3] + c[3][3];
                    if (xy && v0 + i >= 0 && v0 + i < 128) {
                        float *o = vx[v0 + i];
                        o[0] = (float)(x * c[0][0] + y * c[1][0] + h * c[2][0] + c[3][0]); o[1] = (float)(x * c[0][1] + y * c[1][1] + h * c[2][1] + c[3][1]); o[2] = (float)w;
                    }
                    if (v0 + i >= 0 && v0 + i < 128) { vw[v0 + i] = (float)w; vl[v0 + i] = cam ? load : 0; }
                }
            }
        } else if (op == (ex2 ? 0xdcu : 0x03u)) {
            if (((ex2 ? a : a >> 16) & 0xff) == (ex2 ? 8u : 0x80u)) {
                uint32_t p = ws_seg(seg, b);
                int sx = abs(ws_h(rd, t, p)), sy = abs(ws_h(rd, t, p + 2)), tx = ws_h(rd, t, p + 8), ty = ws_h(rd, t, p + 10);
                vp[0] = (tx - sx) / 4; vp[1] = (ty - sy) / 4; vp[2] = (tx + sx) / 4; vp[3] = (ty + sy) / 4; added = 0;
            } else if (((ex2 ? a : a >> 16) & 0xff) == (ex2 ? 0x0eu : 0x9eu)) {     /* (the first of four pieces, one after the other, in the older microcodes) */
                int was = forced && cam;
                ws_mtx(rd, t, ws_seg(seg, b), &fmt);
                forced = 1;
                cam = wide_is_perspective(&fmt);
                if (cam) fcam = 1;
                else if (fcam) cam = fmt.i[0][3] || fmt.f[0][3] || fmt.i[1][3] || fmt.f[1][3] || fmt.i[2][3] || fmt.f[2][3];     /* (a model stretched along one axis) */
                if (!was) added = 0;
            }
        } else if (op == (ex2 ? 0xd7u : 0xbbu)) { texon = ex2 ? (a >> 1 & 0x7f) != 0 : (a & 0xff) != 0;
        } else if (z->cur && ((kind == WS_F3DEXBG && op >= 0x10 && op < 0x20) || (ex2 ? op >= 5 && op <= 7 : op == 0xbf || (kind == WS_F3DEX && (op == 0xb1 || op == 0xb5))))) {
            if (texon) s->draws++;
            if (cam) ct = 1;
            int mk = cam ? s->bgc >= 70 && s->geo < most : texon && !ct && s->bgc < 70;
            if (mk || (cam && !s->deep)) {
                uint32_t e[4] = { ex2 || op == 0xb1 ? a : b, b };
                int ne = (ex2 && op > 5) || op == 0xb1 ? 2 : 1;
                if (ex2 && op >= 0x10) {                /* (vertex numbers x 2 in 6-bit fields; the last one's third is split between the words) */
                    e[0] = (b >> 24 & 62) << 16 | (b >> 19 & 62) << 8 | (b >> 14 & 62); e[1] = (b >> 9 & 62) << 16 | (b >> 4 & 62) << 8 | (b << 1 & 62);
                    e[2] = (a >> 9 & 62) << 16 | (a >> 4 & 62) << 8 | (a << 1 & 62); e[3] = (a >> 22 & 62) << 16 | (a >> 17 & 62) << 8 | (a >> 12 & 56) | (b >> 29 & 6);
                    ne = 4;
                }
                for (int i = 0; i < ne; i++) {
                    unsigned q = kind == WS_F3D ? 10 : 2, i0 = (e[i] >> 16 & 0xff) / q, i1 = (e[i] >> 8 & 0xff) / q, i2 = (e[i] & 0xff) / q;
                    /* only the corners in use: the end of a load can be anything (A Bug's Life: zeros, or the last scene's) */
                    const unsigned ix[3] = { i0, i1, i2 };
                    for (int k = 0; cam && !s->deep && k < 3; k++) {
                        const unsigned v = ix[k];
                        if (v > 127 || !vl[v]) continue;
                        if (vw[v] < lw0[vl[v]]) lw0[vl[v]] = vw[v];
                        if (vw[v] > lw1[vl[v]]) lw1[vl[v]] = vw[v];
                        if (vw[v] <= 0) { s->deep = 1; continue; }
                        s->vw = vp[2] - vp[0];
                        if (vx[v][0] < s->xl * vw[v]) s->xl = vx[v][0] / vw[v];
                        if (vx[v][0] > s->xr * vw[v]) s->xr = vx[v][0] / vw[v];
                        const float d = (lw1[vl[v]] - lw0[vl[v]]) / lw1[vl[v]];
                        if (d > s->relief) s->relief = d;
                        if (d > WS_RELIEF || (s->relief > 0.01f && (s->xl < -1.25f || s->xr > 1.25f))) s->deep = 1;     /* (neither a plane nor a sheet) */
                    }
                    if (mk && !cam && i0 < 128 && i1 < 128 && i2 < 128) ws_hash(s, (uint32_t)(int)(vx[i0][0] * 256), (uint32_t)(int)(vx[i1][1] * 256), (uint32_t)(int)(vx[i2][0] * 256) ^ timg);
                    if (mk && i0 < 128 && i1 < 128 && i2 < 128) ws_marktri(s, cam ? s->gg : s->gb, cam ? &s->geo : &s->bgc, vx[i0], vx[i1], vx[i2], vp, sc);
                }
            }
            if (!cam || added == 1 || vp[2] <= vp[0]) continue;
            int c[4], again = added == 2, k;
            added = 1;
            for (int i = 0; i < 2; i++) { c[i] = vp[i] > sc[i] ? vp[i] : sc[i]; c[2 + i] = vp[2 + i] < sc[2 + i] ? vp[2 + i] : sc[2 + i]; }
            if (c[2] <= c[0] || c[3] <= c[1]) continue;
            for (k = 0; again && k < s->ncam; k++)
                if (c[0] >= s->cams[k][0] && c[1] >= s->cams[k][1] && c[2] <= s->cams[k][2] && c[3] <= s->cams[k][3]) break;
            if (again && k < s->ncam) continue;         /* (inside what the cameras cover) */
            k = s->ncam;
            if (again && k && c[0] <= s->cams[k - 1][0] && c[1] <= s->cams[k - 1][1] && c[2] >= s->cams[k - 1][2] && c[3] >= s->cams[k - 1][3]) { k--; nin = -1; }      /* the same view, more of it */
            else if (k == WS_CAMS) continue;
            else s->ncam++;
            memcpy(s->cams[k], c, sizeof(c));
            ws_box(s, sc);
        }
        if (!lite && s->ncam && s->deep && (s->bgc < 70 || s->geo >= most)) {
            int in;
            if (nin != s->ncam) { nin = s->ncam; cov = ws_cover(s, &in); }
            if ((s->box[2] - s->box[0]) * 10 >= s->cw * 8 && cov >= 90) s->ok = lite = 1;
        }
    }
    /* (half the columns from the left and all the lines: an interlaced picture in an image two lines wide, NBA in the Zone 2000) */
    const int half = s->box[0] * 24 <= s->cw && s->box[2] * 2 <= s->cw && abs((s->box[0] + s->box[2]) * 2 - s->cw) <= 8 && (s->box[3] - s->box[1]) * 10 >= s->cw * 6;
    if (s->cw && !half && ((s->box[2] - s->box[0]) * 10 < s->cw * 6 || s->box[3] - s->box[1] < 100)) {   /* (only a small part's scissor: the whole image) */
        s->box[0] = s->box[1] = 0; s->box[2] = s->cw; s->box[3] = s->cw * 3 / 4;
    }
    s->cam = ws_cover(s, &s->inner);
    s->plane = s->ncam && s->ok && !s->deep && s->relief <= 0.01f;
    /* (up to the sides of what is seen, when the scissor takes a border off the viewport: the sunset behind Star Fox 64's last page) */
    float side = s->vw > 0 && (s->box[2] - s->box[0]) * 100 < s->vw * 97 ? (float)(s->box[2] - s->box[0]) / s->vw : 1.0f;
    side = 0.98f * (side < 0.9f ? 0.9f : side);
    s->sheet = s->ncam && s->ok && !s->deep && !s->plane && s->xl <= -side && s->xl >= -1.25f && s->xr >= side && s->xr <= 1.25f;
}
/* the pictures of the last few colour images, and the one being drawn */
#define WS_BUFS 8
struct ws_buf { uint32_t a; int cw, box[4], wide, own, shown; unsigned age; };     /* own: it had a camera or showed a wide picture; wide without it is only the last shape */
struct ws_state {
    struct ws_rdp z;
    struct ws_buf buf[WS_BUFS];
    unsigned age;
    uint32_t fa;                        /* the picture being drawn: its image, whether a camera was seen, how it is drawn, tasks with draws, its cameras */
    int have, fcam, fwide, ftasks, late, fown;
    int blank;                          /* pictures in a row in which nothing was drawn (a black screen between two scenes) */
    int fnone, flats;                   /* its lists so far drew nothing, after two pictures without a camera: fwide is only the last shape; how many had none */
    int p_late, p_cov;                  /* the picture before it: a 2D task came before the camera's; what its cameras covered */
    int wait;                           /* a page whose camera has drawn nothing yet was given one picture to show its 3D */
    int play, page, idle;               /* play: the pictures since the last blank one were 3D, so a painted sky with little 3D before it is no page; page: the last was one; refreshes since the last task */
    int clear_play;                     /* a separate clear began this picture during play, before its camera task */
    int last;                           /* the last picture's shape (1 wide) */
    uint32_t pbgh; int stood;           /* a page's background, and for how many lists it has been this one */
    uint32_t jimg, jclr;                /* ws_jit: the image of the picture being drawn; one cleared by a task of its own */
    int jcam, jcam0;                    /* this picture, the one before it had a camera */
    int jgeo, jlow, jflat, jlate;       /* its % 3D; less than a page's 2D; it began as a page without a camera; and a camera came after that, here or in the one before */
    int sig_ok, hint;                   /* sig: the last wide picture looked at; hint: a loaded state was in a wide picture */
    int board;                          /* a painted board larger than the picture is shown (N64_WIDE_BOARD, wide_board.h): it is drawn on at the sides, so a wide picture */
    int aside;                          /* two players' views, one against the left side and one below it against the right (ws_aside): pictures left at 4:3 */
    int keep;                           /* the game is in a part that stays as it has it (N64_WIDE_KEEP): 4:3 whatever is drawn */
    int16_t sig[WS_CELLS];
    struct ws_scan f;                   /* (cams of the picture so far; box) */
    struct ws_scan s;
};
static inline struct ws_buf *ws_find(struct ws_state *w, uint32_t a)
{
    struct ws_buf *o = &w->buf[0];
    for (int i = 0; i < WS_BUFS; i++) {
        if (w->buf[i].cw && w->buf[i].a == a) return &w->buf[i];
        if (!w->buf[i].cw || (o->cw && w->buf[i].age < o->age)) o = &w->buf[i];
    }
    memset(o, 0, sizeof(*o));
    o->a = a;
    return o;
}
/* Two players' views one above the other, each against one side of the picture and well short of the other, where the player's panel is (Quake; Buck
 * Bumble's are a border further in, with a view of the whole picture after them): what widens them has nothing to show beside the panels, so such a
 * picture stays at 4:3. */
static inline int ws_aside(const struct ws_scan *s)
{
    const int l = s->box[0], r = s->box[2], W = r - l, in = W / 24;
    int seen = 0;
    for (int i = 0; i < s->ncam && i < WS_CAMS; i++) {
        const int *c = s->cams[i], w = c[2] - c[0], up = c[3] <= (s->box[1] + s->box[3]) / 2 + 4, low = c[1] >= (s->box[1] + s->box[3]) / 2 - 4;
        if (w * 100 >= W * 95 && (c[3] - c[1]) * 100 >= (s->box[3] - s->box[1]) * 95)
            continue;
        if (w * 100 < W * 60 || w * 100 > W * 88 || up == low)
            return 0;
        if (c[0] <= l + in && c[2] < r - in) seen |= up ? 1 : 2;
        else if (c[2] >= r - in && c[0] > l + in) seen |= up ? 4 : 8;
        else return 0;
    }
    return seen == (1 | 8) || seen == (4 | 2);
}
/* a camera's few triangles on a full 2D page: a title with a 3D model (Mario Kart 64's flag), a room that is one painted picture */
static inline int ws_page(const struct ws_scan *s) { return s->sheet || s->over || (s->ok && s->ncam && !s->scene && s->bgc >= 70 && s->geo < WS_GEO_IN); }
static inline int ws_is_3d(const struct ws_scan *s) { return !s->plane && !ws_page(s) && (s->cam >= 50 || (s->ncam && s->inner)); }

/* Backgrounds that are a picture drawn before (a frozen scene behind a pause menu): brightness on a grid, compared by correlation, so a
 * dimmed, grey or smaller copy matches too. */
static inline int ws_lum16(ws_rd_fn rd, void *t, uint32_t a)
{
    int v = ws_h(rd, t, a & 0x7ffffe);
    return (v >> 11 & 31) * 2 + (v >> 6 & 31) * 5 + (v >> 1 & 31);
}
/* the background the scanned pieces make: 1 when they cover 70% of the picture */
static inline int ws_background(const struct ws_scan *s, ws_rd_fn rd, void *t, int16_t *lum)
{
    int L = s->box[0], T = s->box[1], W = s->box[2] - L, H = s->box[3] - T, n = 0;
    if (!s->ntex || W <= 0 || H <= 0)
        return 0;
    for (int i = 0; i < WS_CELLS; i++) {
        int x = L + W * (2 * (i % WS_GX) + 1) / (2 * WS_GX), y = T + H * (2 * (i / WS_GX) + 1) / (2 * WS_GY);
        lum[i] = -1;
        for (int k = 0; k < s->ntex; k++) {             /* (the first: what is drawn over it is the menu) */
            const struct ws_tex *q = &s->tex[k];
            if (x < q->l || y < q->t || x >= q->r || y >= q->b || (q->r - q->l) * (q->b - q->t) * 100 < W * H)
                continue;
            { int u = (q->s + (((x - q->l) * q->ds) >> 5)) >> 5, v = (q->tt + (((y - q->t) * q->dt) >> 5)) >> 5;
              if (u < 0 || v < 0) continue;
              lum[i] = (int16_t)ws_lum16(rd, t, q->a + 2 * (uint32_t)(v * q->w + u)); n++; }
            break;
        }
    }
    return n * 10 >= WS_CELLS * 7;
}
static inline void ws_picture(uint32_t cimg, int cw, const int *box, ws_rd_fn rd, void *t, int16_t *lum)
{
    for (int i = 0; i < WS_CELLS; i++) {
        int x = box[0] + (box[2] - box[0]) * (2 * (i % WS_GX) + 1) / (2 * WS_GX), y = box[1] + (box[3] - box[1]) * (2 * (i / WS_GX) + 1) / (2 * WS_GY);
        lum[i] = (int16_t)ws_lum16(rd, t, cimg + 2 * (uint32_t)(y * cw + x));
    }
}
static inline double ws_like(const int16_t *a, const int16_t *b)
{
    double n = 0, sa = 0, sb = 0, aa = 0, bb = 0, ab = 0;
    for (int i = 0; i < WS_CELLS; i++) {
        if (a[i] < 0 || b[i] < 0) continue;
        n++; sa += a[i]; sb += b[i]; aa += (double)a[i] * a[i]; bb += (double)b[i] * b[i]; ab += (double)a[i] * b[i];
    }
    if (n < WS_CELLS / 2) return 0;
    aa -= sa * sa / n; bb -= sb * sb / n; ab -= sa * sb / n;
    return aa < 4 * n || bb < n ? 0 : ab / sqrt(aa * bb);          /* (one flat colour matches nothing) */
}

/* A copied scene may lack the bright HUD that was still in the frame
 * buffer. On dark scenes those few pixels can dominate ws_like. Only
 * accept a nearly exact copy of the whole grid, with detail in the
 * matching pixels themselves. A plain page or a fade is not evidence. */
static inline int ws_copy(const int16_t *a, const int16_t *b)
{
    int misses = 0, edges = 0;
    for (int i = 0; i < WS_CELLS; i++) {
        if (a[i] < 0 || a[i] != b[i]) {
            if (++misses > WS_CELLS / 8) return 0;
            continue;
        }
        if (i % WS_GX && a[i - 1] >= 0 && a[i - 1] == b[i - 1] && abs(a[i] - a[i - 1]) >= 8) edges++;
        if (i >= WS_GX && a[i - WS_GX] >= 0 && a[i - WS_GX] == b[i - WS_GX] && abs(a[i] - a[i - WS_GX]) >= 8) edges++;
    }
    return edges >= WS_CELLS / 8;
}

/* the picture is put together from pieces of a wide one drawn just before, read out of its image: a scene seen through moving water (Quake), too
 * far out of place for the grid's comparison */
static inline int ws_warped(const struct ws_state *w)
{
    const struct ws_scan *s = &w->s;
    const int L = s->box[0], T = s->box[1], W = s->box[2] - L, H = s->box[3] - T;
    int n = 0;
    if (s->ntex < 8 || W <= 0 || H <= 0)
        return 0;
    for (int i = 0; i < WS_CELLS; i++) {
        const int x = L + W * (2 * (i % WS_GX) + 1) / (2 * WS_GX), y = T + H * (2 * (i / WS_GX) + 1) / (2 * WS_GY);
        for (int k = 0; k < s->ntex; k++) {
            const struct ws_tex *q = &s->tex[k];
            int from = 0;
            if (x < q->l || y < q->t || x >= q->r || y >= q->b)
                continue;
            for (int j = 0; j < WS_BUFS; j++) {
                const struct ws_buf *b = &w->buf[j];
                from |= b->cw && b->wide && b->own && b->a != s->cimg && b->age + 2 >= w->age && q->a >= b->a && q->a - b->a < (uint32_t)(b->cw * b->box[3] * 2);
            }
            n += from;
            break;                                      /* (the first piece here, as ws_background) */
        }
    }
    return n * 10 >= WS_CELLS * 8;
}
/* a picture without a camera: does it show a wide picture drawn before (as its background, or left in the image it draws on)? */
static inline int ws_frozen(struct ws_state *w, ws_rd_fn rd, void *t)
{
    int16_t lum[WS_CELLS], pic[WS_CELLS];
    const struct ws_scan *s = &w->s;
    int bg = ws_background(s, rd, t, lum);
    if (ws_warped(w))
        return 1;
    if (!bg) {
        if (s->full || !s->cimg || (s->bgc >= 70 && w->flats)) return 0;       /* (what its own pieces cover isn't left in it: California Speed's title) */
        ws_picture(s->cimg, s->cw, s->box, rd, t, lum);
    }
    if (w->hint) {                                      /* (the state was taken in a wide picture, and this one has a background) */
        w->hint = 0;
        memcpy(w->sig, lum, sizeof(lum));
        return w->sig_ok = 1;
    }
    if (w->sig_ok && (ws_like(lum, w->sig) >= 0.85 || (bg && ws_copy(lum, w->sig))))     /* (0.89: Mini Racers dims the race behind its pause menu and draws its pages on it) */
        return 1;
    for (int i = 0; i < WS_BUFS; i++) {
        const struct ws_buf *b = &w->buf[i];
        if (!b->cw || !b->wide || !b->own || b->age + 8 < w->age) continue;
        ws_picture(b->a, b->cw, b->box, rd, t, pic);
        if (ws_like(lum, pic) >= 0.85 || (bg && ws_copy(lum, pic))) {
            memcpy(w->sig, pic, sizeof(pic));
            return w->sig_ok = 1;
        }
    }
    return 0;
}
/* one of the pictures just drawn is all black or all white: a fade ended, what comes next is another scene */
static inline int ws_faded(const struct ws_state *w, ws_rd_fn rd, void *t)
{
    int16_t pic[WS_CELLS];
    for (int i = 0; i < WS_BUFS; i++) {
        const struct ws_buf *b = &w->buf[i];
        int lo = 999, hi = -1;
        if (!b->cw || b->age + 4 < w->age || (w->clear_play && b->a == w->fa)) continue;
        ws_picture(b->a, b->cw, b->box, rd, t, pic);
        for (int k = 0; k < WS_CELLS; k++) {
            if (pic[k] < lo) lo = pic[k];
            if (pic[k] > hi) hi = pic[k];
        }
        if (hi <= 16 || lo >= 232) return 1;            /* (of 248) */
    }
    return 0;
}
/* for how many lists before this one the page's background has been the one it has now */
static inline int ws_stood(struct ws_state *w)
{
    const struct ws_scan *s = &w->s;
    if (!s->ok || !s->ncam || s->plane || s->bgc < 70 || !s->bgh || s->bgh != w->pbgh)
        w->stood = 0;
    else if (w->stood < 1000)
        w->stood++;
    w->pbgh = s->bgh;
    return w->stood;
}
/* what is drawn on such a backdrop is no page, in the picture it was drawn into */
static inline void ws_shade(struct ws_scan *s) { if (s->shade && s->shim == s->cimg) s->plane = s->sheet = 0; }
/* A graphics task is about to run: 1 its picture is drawn wide, 0 as the game has it (shown at 4:3). cam: -1 the list is read ahead; 0 or 1
 * for a microcode that is not read, whether its last picture had a camera. */
static inline int ws_task(struct ws_state *w, ws_rd_fn rd, void *t, uint32_t dl, int kind, int cam)
{
    struct ws_scan *s = &w->s;
    struct ws_buf *b;
    int in, is3d, page, wait;
    if (cam < 0) {
        if (w->z.pg && ws_find(w, w->z.pg)->shown) w->z.pg = 0;
        w->z.most = w->page && w->stood >= WS_STOOD ? WS_GEO_STOOD : WS_GEO_OUT;
        ws_scan(s, rd, t, dl, kind, &w->z);
        ws_shade(s);
    }
    else {
        if (cam && w->fa) ws_find(w, w->fa)->own = 1;
        return w->last = cam;                           /* (no colour image known: the scanout takes the last shape) */
    }
    b = ws_find(w, s->cimg);
    if (!w->have || w->fa != s->cimg || b->shown) {     /* another picture */
        w->clear_play = 0;
        w->p_late = w->late;
        w->p_cov = w->have ? ws_cover(&w->f, &in) : 0;
        w->blank = w->have && !w->ftasks && !w->fcam ? w->blank + 1 : 0;
        w->flats = w->have && !w->p_cov && !w->fcam ? w->flats + 1 : 0;
        w->fa = s->cimg;
        w->have = 1;
        w->fcam = w->fwide = w->ftasks = w->late = w->fnone = w->fown = 0;
        memset(&w->f, 0, offsetof(struct ws_scan, tex));
        if (w->aside) w->aside--;
        w->age++;
        b->shown = 0;
    }
    if (w->idle >= WS_IDLE)
        w->play = w->clear_play = 0;
    /* Chameleon Twist 2 clears the image in a task of its own before drawing the sky and the scene.
     * The clear is a blank picture only if it is shown or another image starts before the camera arrives. */
    if (s->ok && !s->ncam && !s->draws) {
        if (s->full && s->cimg && w->play) w->clear_play = 1;
        w->play = 0;
    } else if (w->clear_play && s->cam >= 50 && s->deep)
        w->play = 1;
    w->idle = 0;
    if (w->play && ws_page(s) && ws_faded(w, rd, t))
        w->play = 0;
    if (s->draws || s->ncam) w->clear_play = 0;
    page = s->plane || s->over || (s->sheet && !w->play) || (s->ok && s->ncam && !s->scene && s->bgc >= 70 && !w->play
        && s->geo < (!w->page ? WS_GEO_IN : ws_stood(w) >= WS_STOOD ? WS_GEO_STOOD : WS_GEO_OUT));
    wait = page && !s->plane && !s->sheet && !s->over && !w->page && !w->wait && !s->geo && w->last;     /* (the first picture of Super Mario 64's file select has its wood only) */
    w->wait = wait;
    if (s->ncam) w->page = page && !wait;
    memcpy(w->f.box, s->box, sizeof(s->box));
    for (int i = 0; i < s->ncam && !page && w->f.ncam < WS_CAMS; i++)
        memcpy(w->f.cams[w->f.ncam++], s->cams[i], sizeof(s->cams[i]));
    if (w->board) page = 0;
    if (ws_aside(&w->f)) w->aside = 3;
    is3d = w->fcam || w->board || (!page && (s->cam >= 50 || (s->ncam && s->inner))) || ws_cover(&w->f, &in) >= 50 || (s->ncam && !page && w->p_cov >= 50);
    if (w->keep || w->aside)
        w->fcam = w->fwide = w->fown = w->late = w->sig_ok = w->hint = 0;
    else if (is3d) {
        if (!w->fcam && w->ftasks) w->late = 1;
        w->fcam = w->fwide = w->play = 1;
        w->hint = w->sig_ok = 0;
    } else if (!w->fwide || w->fnone) {
        w->fnone = s->ok && !s->draws && !s->ncam && (w->flats >= 2 || w->blank >= 2);     /* (Ken Griffey Jr.'s Slugfest, Custom Robo: each picture of the title begins with an empty list) */
        if (w->p_late)
            w->fwide = 1;                               /* (the camera's task comes after this one, as in the picture before) */
        else if (!s->draws || !s->ok || wait)
            w->fwide = w->last;                         /* (a cleared or faded picture says nothing) */
        else
            w->fown = w->fwide = ws_frozen(w, rd, t);
        if (!w->fwide) w->play = 0;
    }
    if (w->fwide || w->z.pg != w->fa) w->z.pg = 0;
    if (!w->fwide && page && s->bgc >= 70) {
        w->z.pg = w->fa; w->z.pbgc = s->bgc; w->z.pgeo = s->geo;
        memcpy(w->z.pgg, s->gg, sizeof(s->gg));
    }
    if (s->draws) w->ftasks++;
    b->cw = s->cw;
    memcpy(b->box, s->box, sizeof(b->box));
    b->wide = w->fwide;
    b->own = w->fcam || w->fown;
    b->age = w->age;
    return w->last = w->fwide;
}
/* The same for a task that runs on the recompiler, after ws_scan: 0 its picture is a flat page. The list that begins a picture (on another
 * image, or covering all of it) tells, with or without a camera, and the ones after it have its shape (Perfect Striker's HUD is a flat
 * camera's), unless they bring the 3D. */
static inline int ws_jit(struct ws_state *w, ws_rd_fn rd, void *t)
{
    const struct ws_scan *s = &w->s;
    const int seen = s->ok && s->ncam;
    int page, full;
    w->z.pg = 0;
    if (!s->ok || (!s->ncam && !s->draws)) {            /* (a cleared picture says nothing) */
        if (s->ok && s->full) w->jclr = s->cimg;
        return s->ncam || !w->page;
    }
    /* (cleared by a task of its own: Chameleon Twist 2's title; not a sky's few pieces, the 3D comes in the next list: Evangelion) */
    full = s->full || (w->jclr && w->jclr == s->cimg && s->draws >= 8);
    w->jclr = 0;
    if (s->cimg != w->jimg || !s->cimg || full) {
        int16_t lum[WS_CELLS];
        w->jcam0 = w->jcam; w->jcam = 0;
        if (w->jimg && !w->page && s->cimg != w->jimg) {        /* the wide picture just done: is it this one's background? */
            ws_picture(w->jimg, s->cw, s->box, rd, t, w->sig);
            w->sig_ok = 1;
        }
        if (seen) {
            page = !ws_is_3d(s) || (w->page && !s->scene && s->bgc >= 70 && s->geo < WS_GEO_OUT && s->geo <= w->jgeo + 4);
            w->jflat = w->jlate = 0;
        } else {
            page = w->page;
            /* (in pieces, without a clear: California Speed's title. A sky looks the same: the picture before must have had no 3D either) */
            if ((full || (s->draws >= 8 && !w->jcam0 && w->jimg)) && s->bgc >= 70 && !w->jlate)
                page = !(w->sig_ok && ws_background(s, rd, t, lum) && ws_like(lum, w->sig) >= 0.85);
            w->jflat = page;
        }
        if (w->jlate) w->jlate--;
        w->jimg = s->cimg; w->jgeo = s->geo; w->jlow = s->bgc < 70 && !s->plane && !s->over;
    } else {
        page = w->page && !(seen && !s->plane && !s->over && (s->geo >= WS_GEO_OUT || (w->jlow && ws_is_3d(s))));
        if (w->page && !page && w->jflat) { w->jlate = 2; w->jflat = 0; }
    }
    if (seen) w->jcam = 1;
    w->page = page;
    if (page && s->bgc >= 70) {
        w->z.pg = s->cimg; w->z.pbgc = s->bgc; w->z.pgeo = s->geo;
        memcpy(w->z.pgg, s->gg, sizeof(s->gg));
    }
    return !page;
}
/* the shape of the picture the VI shows from this address */
static inline int ws_shown(struct ws_state *w, uint32_t origin)
{
    struct ws_buf *o = 0;
    origin &= 0x7fffff;
    w->idle++;
    for (int i = 0; i < WS_BUFS; i++) {
        struct ws_buf *b = &w->buf[i];
        if (b->cw && b->a && b->a <= origin && origin - b->a < (uint32_t)b->cw * 4 * 300 && (!o || b->a > o->a)) o = b;
    }
    if (!o) return w->last;
    o->shown = 1;
    return o->wide;
}
#endif
