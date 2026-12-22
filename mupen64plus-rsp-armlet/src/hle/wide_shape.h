/*
 * Joey64 - wide_shape.h: which shape a picture is shown at with N64_WIDE on
 *
 * A picture with a 3D camera over most of it is drawn wide and shown at 16:9. One without (title screens, logos, menus, a menu with a small
 * 3D view) is drawn exactly as with N64_WIDE off and shown at 4:3, so its backgrounds are not stretched and nothing is left in the bars.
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
enum { WS_F3D, WS_F3DEX, WS_F3DEX2, WS_S2DEX1, WS_S2DEX2, WS_NONE };
typedef uint32_t (*ws_rd_fn)(void *t, uint32_t a);              /* the big-endian word at a RDRAM address */

struct ws_tex { int l, t, r, b; int32_t s, tt, ds, dt; uint32_t a; int w; };    /* a 16-bit image's piece: whole pixels, S/T in 10.5 at its corner, steps 5.10, the image's address and width */
#define WS_TEX 1024
#define WS_CAMS 16
struct ws_rdp { uint32_t cimg; int cw, cur, sc[4]; };    /* what the RDP keeps from task to task: a picture can be made of several */
struct ws_scan {
    int ok;                             /* the list was read to its end, or to a camera over the whole picture */
    int n;                              /* commands read */
    uint32_t cimg;                      /* the picture's colour image (0: none set) */
    int cw, box[4];                     /* its width, and what the scissors in it cover */
    int cam, inner;                     /* the cells the cameras cover (percent); 1: the whole picture drawn smaller about its centre */
    int full;                           /* something is drawn over the whole picture (a fill, one rectangle), 2: a fill */
    int draws;                          /* textured draws into the picture (a fill or an untextured fade is none) */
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
    if (strstr(s, "F3D") || strstr(s, "L3D"))
        return v2 ? WS_F3DEX2 : WS_F3DEX;
    return strstr(s, "SW Version") ? WS_F3D : WS_NONE;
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
    { char *p = strstr(b, "RSP "); return p ? (p[60 < 0x800 - (p - b) ? 60 : 0x800 - (p - b)] = 0, ws_kind_of(p)) : WS_NONE; }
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

static inline void ws_scan(struct ws_scan *s, ws_rd_fn rd, void *t, uint32_t pc, int kind, struct ws_rdp *z)
{
    uint32_t seg[16] = { 0 }, ret[18], timg = 0, zimg = 0xffffffffu, la = 0, half1 = 0;
    int sp = 0, *sc = z->sc, vp[4] = { 0, 0, 0, 0 }, have_pj = 0, cam = 0, added = 0, texon = 0, copy = 0;
    int tw = 0, tsz = 0, tfm = 0, lw = 0, lblock = 0, lus = 0, lut = 0, l16 = 0, tus[8] = { 0 }, tut[8] = { 0 }, tl[8] = { 0 };
    struct f3d_mtx pj, m, r;
    memset(s, 0, offsetof(struct ws_scan, tex));
    if (kind >= WS_NONE)
        return;
    if (!sc[2]) sc[2] = sc[3] = 1024;
    if (!z->cw) { z->cw = 320; z->cur = 1; }            /* (a list from a save state: its colour image was set before) */
    s->cimg = z->cimg;
    s->cw = z->cw;
    pc &= 0x7ffff8;
    while (s->n < 40000) {
        uint32_t a = rd(t, pc), b = rd(t, pc + 4);
        unsigned op = a >> 24;
        int ex2 = kind == WS_F3DEX2 || kind == WS_S2DEX2, spr = kind == WS_S2DEX1 || kind == WS_S2DEX2;
        s->n++;
        pc = (pc + 8) & 0x7ffff8;
        if (op >= 0xe4 && op != 0xe8 && op != 0xe7 && op != 0xe6 && op != 0xe9) {       /* the RDP's own */
            if (op == 0xff) {
                int w = (int)(a & 0xfff) + 1;
                z->cur = w >= 256 && w <= 640;
                if (z->cur) {
                    uint32_t at = ws_seg(seg, b);
                    if (at == zimg) { z->cur = 0; continue; }
                    if (at != s->cimg && !s->draws && !s->ncam) memset(s->box, 0, sizeof(s->box));
                    s->cimg = z->cimg = at; s->cw = z->cw = w;
                }
            } else if (op == 0xed) {
                sc[0] = (int)(a >> 14 & 0x3ff); sc[1] = (int)(a >> 2 & 0x3ff); sc[2] = (int)((b >> 12 & 0xfff) + 3) >> 2; sc[3] = (int)((b & 0xfff) + 3) >> 2;
            } else if (op == 0xfe) { zimg = ws_seg(seg, b);
            } else if (op == 0xfd) { timg = ws_seg(seg, b); tw = (int)(a & 0xfff) + 1; tsz = a >> 19 & 3; tfm = a >> 21 & 7;
            } else if (op == 0xf5) { int k = b >> 24 & 7; tl[k] = a >> 9 & 0x1ff;
            } else if (op == 0xf2) { int k = b >> 24 & 7; tus[k] = a >> 12 & 0xfff; tut[k] = a & 0xfff;
            } else if (op == 0xf4 || op == 0xf3) { la = timg; lw = tw; lblock = op == 0xf3; lus = a >> 12 & 0xfff; lut = a & 0xfff; l16 = tsz == 2 && !tfm;
            } else if (op == 0xef) { copy = (a >> 20 & 3) == 2;
            } else if (op == 0xe4 || op == 0xe5) {
                uint32_t h1 = rd(t, pc + 4), h2 = rd(t, pc + 12);
                int k = b >> 24 & 7;
                pc = (pc + 16) & 0x7ffff8;
                if (!z->cur) continue;
                s->draws++;
                if (op == 0xe4 && l16 && s->ntex < WS_TEX && (!lblock || tl[k])) {
                    struct ws_tex *x = &s->tex[s->ntex++];
                    x->l = (int)(b >> 14 & 0x3ff); x->t = (int)(b >> 2 & 0x3ff); x->r = (int)(a >> 14 & 0x3ff) + copy; x->b = (int)(a >> 2 & 0x3ff) + copy;
                    x->ds = (int16_t)(h2 >> 16); x->dt = (int16_t)h2;
                    if (copy) x->ds /= 4;
                    x->s = (int16_t)(h1 >> 16) - tus[k] * 8 + (lblock ? 0 : lus * 8); x->tt = (int16_t)h1 - tut[k] * 8 + (lblock ? 0 : lut * 8);
                    x->a = la; x->w = lblock ? tl[k] * 4 : lw;
                }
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
            if (!(a >> 16 & 0xff)) { if (sp == 18) return; ret[sp++] = pc; }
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
            if (k == WS_NONE) return;
            kind = k; have_pj = cam = 0;
        } else if (op == (ex2 ? 0xe3u : 0xbau)) {
            int len = ex2 ? (int)(a & 0xff) + 1 : (int)(a & 0xff), sh = ex2 ? 32 - len - (int)(a >> 8 & 0xff) : (int)(a >> 8 & 0xff);
            if (sh <= 20 && sh + len >= 22) copy = (b >> 20 & 3) == 2;
        } else if (spr) {
            int bg = kind == WS_S2DEX2 ? op == 0x09 ? 1 : op == 0x0a ? 2 : 0 : op == 0x01 ? 1 : op == 0x02 ? 2 : 0;
            if (bg && z->cur) {
                uint32_t p = ws_seg(seg, b);
                int ix = ws_h(rd, t, p) & 0xffff, iw = ws_h(rd, t, p + 2) & 0xffff, fx = ws_h(rd, t, p + 4), fw = ws_h(rd, t, p + 6) & 0xffff;
                int iy = ws_h(rd, t, p + 8) & 0xffff, fy = ws_h(rd, t, p + 12), fh = ws_h(rd, t, p + 14) & 0xffff, fs = ws_h(rd, t, p + 22) & 0xffff;
                s->draws++;
                ws_box(s, sc);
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
            if (fl & (ex2 ? 4 : 1)) {
                ws_mtx(rd, t, ws_seg(seg, b), &m);
                if ((fl & 2) || !have_pj) pj = m;
                else { f3d_mtx_mul_scalar(&m, &pj, &r); pj = r; }
                have_pj = 1; added = 0;
                cam = wide_is_perspective(&pj);
            }
        } else if (op == (ex2 ? 0xdcu : 0x03u)) {
            if (((ex2 ? a : a >> 16) & 0xff) == (ex2 ? 8u : 0x80u)) {
                uint32_t p = ws_seg(seg, b);
                int sx = abs(ws_h(rd, t, p)), sy = abs(ws_h(rd, t, p + 2)), tx = ws_h(rd, t, p + 8), ty = ws_h(rd, t, p + 10);
                vp[0] = (tx - sx) / 4; vp[1] = (ty - sy) / 4; vp[2] = (tx + sx) / 4; vp[3] = (ty + sy) / 4; added = 0;
            }
        } else if (op == (ex2 ? 0xd7u : 0xbbu)) { texon = ex2 ? (a >> 1 & 0x7f) != 0 : (a & 0xff) != 0;
        } else if (z->cur && (ex2 ? op >= 5 && op <= 7 : op == 0xbf || (kind == WS_F3DEX && (op == 0xb1 || op == 0xb5)))) {
            if (texon) s->draws++;
            if (!cam || added || vp[2] <= vp[0]) continue;
            added = 1;
            if (s->ncam < WS_CAMS) {
                int *c = s->cams[s->ncam], in;
                for (int i = 0; i < 2; i++) { c[i] = vp[i] > sc[i] ? vp[i] : sc[i]; c[2 + i] = vp[2 + i] < sc[2 + i] ? vp[2 + i] : sc[2 + i]; }
                if (c[2] <= c[0] || c[3] <= c[1]) continue;
                s->ncam++;
                ws_box(s, sc);
                if ((s->box[2] - s->box[0]) * 10 >= s->cw * 8 && ws_cover(s, &in) >= 90) { s->ok = 1; break; }
            }
        }
    }
    if (s->cw && ((s->box[2] - s->box[0]) * 10 < s->cw * 6 || s->box[3] - s->box[1] < 100)) {   /* (only a small part's scissor: the whole image) */
        s->box[0] = s->box[1] = 0; s->box[2] = s->cw; s->box[3] = s->cw * 3 / 4;
    }
    s->cam = ws_cover(s, &s->inner);
}
/* the pictures of the last few colour images, and the one being drawn */
#define WS_BUFS 8
struct ws_buf { uint32_t a; int cw, box[4], wide, shown; unsigned age; };
struct ws_state {
    struct ws_rdp z;
    struct ws_buf buf[WS_BUFS];
    unsigned age;
    uint32_t fa;                        /* the picture being drawn: its image, whether a camera was seen, how it is drawn, tasks with draws, its cameras */
    int have, fcam, fwide, ftasks, late;
    int p_late, p_cov;                  /* the picture before it: a 2D task came before the camera's; what its cameras covered */
    int last;                           /* the last picture's shape (1 wide) */
    int sig_ok, hint;                   /* sig: the last wide picture looked at; hint: a loaded state was in a wide picture */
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
static inline int ws_is_3d(const struct ws_scan *s) { return s->cam >= 50 || (s->ncam && s->inner); }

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

/* a picture without a camera: does it show a wide picture drawn before (as its background, or left in the image it draws on)? */
static inline int ws_frozen(struct ws_state *w, ws_rd_fn rd, void *t)
{
    int16_t lum[WS_CELLS], pic[WS_CELLS];
    const struct ws_scan *s = &w->s;
    int bg = ws_background(s, rd, t, lum);
    if (!bg) {
        if (s->full || !s->cimg) return 0;
        ws_picture(s->cimg, s->cw, s->box, rd, t, lum);
    }
    if (w->hint) {                                      /* (the state was taken in a wide picture, and this one has a background) */
        w->hint = 0;
        memcpy(w->sig, lum, sizeof(lum));
        return w->sig_ok = 1;
    }
    if (w->sig_ok && ws_like(lum, w->sig) >= 0.9)
        return 1;
    for (int i = 0; i < WS_BUFS; i++) {
        const struct ws_buf *b = &w->buf[i];
        if (!b->cw || !b->wide || b->age + 8 < w->age) continue;
        ws_picture(b->a, b->cw, b->box, rd, t, pic);
        if (ws_like(lum, pic) >= 0.9) {
            memcpy(w->sig, pic, sizeof(pic));
            return w->sig_ok = 1;
        }
    }
    return 0;
}
/* A graphics task is about to run: 1 its picture is drawn wide, 0 as the game has it (shown at 4:3). cam: -1 the list is read ahead; 0 or 1
 * for a microcode that is not read, whether its last picture had a camera. */
static inline int ws_task(struct ws_state *w, ws_rd_fn rd, void *t, uint32_t dl, int kind, int cam)
{
    struct ws_scan *s = &w->s;
    struct ws_buf *b;
    int in, is3d;
    if (cam < 0)
        ws_scan(s, rd, t, dl, kind, &w->z);
    else
        return w->last = cam;                           /* (no colour image known: the scanout takes the last shape) */
    b = ws_find(w, s->cimg);
    if (!w->have || w->fa != s->cimg || b->shown) {     /* another picture */
        w->p_late = w->late;
        w->p_cov = w->have ? ws_cover(&w->f, &in) : 0;
        w->fa = s->cimg;
        w->have = 1;
        w->fcam = w->fwide = w->ftasks = w->late = 0;
        memset(&w->f, 0, offsetof(struct ws_scan, tex));
        w->age++;
        b->shown = 0;
    }
    memcpy(w->f.box, s->box, sizeof(s->box));
    for (int i = 0; i < s->ncam && w->f.ncam < WS_CAMS; i++)
        memcpy(w->f.cams[w->f.ncam++], s->cams[i], sizeof(s->cams[i]));
    is3d = ws_is_3d(s) || w->fcam || ws_cover(&w->f, &in) >= 50 || (s->ncam && w->p_cov >= 50);
    if (is3d) {
        if (!w->fcam && w->ftasks) w->late = 1;
        w->fcam = w->fwide = 1;
        w->hint = w->sig_ok = 0;
    } else if (!w->fwide) {
        if (w->p_late)
            w->fwide = 1;                               /* (the camera's task comes after this one, as in the picture before) */
        else if (!s->draws || !s->ok)
            w->fwide = w->last;                         /* (a cleared or faded picture says nothing) */
        else
            w->fwide = ws_frozen(w, rd, t);
    }
    if (s->draws) w->ftasks++;
    b->cw = s->cw;
    memcpy(b->box, s->box, sizeof(b->box));
    b->wide = w->fwide;
    b->age = w->age;
    return w->last = w->fwide;
}
/* the shape of the picture the VI shows from this address */
static inline int ws_shown(struct ws_state *w, uint32_t origin)
{
    struct ws_buf *o = 0;
    origin &= 0x7fffff;
    for (int i = 0; i < WS_BUFS; i++) {
        struct ws_buf *b = &w->buf[i];
        if (b->cw && b->a && b->a <= origin && origin - b->a < (uint32_t)b->cw * 4 * 300 && (!o || b->a > o->a)) o = b;
    }
    if (!o) return w->last;
    o->shown = 1;
    return o->wide;
}
#endif
