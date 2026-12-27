/*
 * Joey64 - wide_jit.h: N64_WIDE's 2D rule for graphics tasks that run on the recompiler (a microcode without a native build, or a task the
 * native build declined). Included by f3d.c, which owns the state. Only while such a task draws a wide picture:
 *  - the RDP commands it hands to the video plugin are kept (wj_take) up to the G_RDPFULLSYNC or the task's end, then judged as a whole and
 *    sent on (wj_flush), so nothing of the microcode's own display list has to be known;
 *  - texture rectangles, fills and scissors go through wide2d.h, with the kept commands as the list it reads ahead;
 *  - flat triangles (textured, without perspective and depth: text and panels drawn as triangles) are squeezed as RDP triangles: the edges about
 *    the picture's centre, the slopes with them, the x steps of colour and texture the other way. Those that make a background stay;
 *  - the line microcodes (L3DEX: Turok's map; told by the name in the data they load) draw a line as a parallelogram without a texture and cut its ends off with a scissor of its own:
 *    the two are squeezed together, or both left as they are where a camera drew the line.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef WIDE_JIT_H
#define WIDE_JIT_H

#include <stdlib.h>
#include <string.h>
#include "wide2d.h"

#define WJ_PC 0x40000000u               /* wide2d_src addresses from here on are the kept commands, below it RDRAM */
#define WJ_SQ 128
typedef void (*wj_feed_fn)(const uint32_t *words, unsigned pairs);
static struct wide_jit {
    int on;
    uint32_t *w; unsigned n, cap;       /* the words kept: whole commands, and at the end a part of one (pairs) */
    unsigned scan, need;                /* pairs looked at; pairs of a command whose start was already sent */
    uint32_t *g; unsigned gn, gcap;     /* the same as display list commands for wide2d_layer */
    uint32_t *o; unsigned on_, ocap;    /* what goes out */
    const uint8_t *ram;
    wj_feed_fn feed;
    unsigned long tasks, rects, tris, tri_kept, tri_other;
    int prev; int win[4], bar[2], fw;   /* the last recompiler task's: a declined native run has begun the task before us */
    struct wide2d_run tr;
    struct wide2d_piece sq[WJ_SQ]; unsigned nsq;        /* the last pieces squeezed into this image, where they were */
    unsigned long tri_on, lines;
    struct { unsigned at; int on; } ln[16]; unsigned nln; int ln0;      /* from which pair on a line microcode runs, or another one again; ln0: before the first */
    unsigned cam;                       /* from which pair on this task has loaded a camera (~0: none so far) */
    struct { unsigned at; int flat; } mk[64]; unsigned nmk; int mk0;     /* N64_WIDE_PANEL: from which pair on the projection is the picture's flat one, or a camera; mk0: before the first */
    uint32_t pan[4], tim; unsigned npan; int own;       /* N64_WIDE_LOAD: images copied over the whole width into the picture; the texture image set; own: such an image is drawn to now */
} g_wj;

static const uint8_t wj_len[64] = {     /* pairs a command */
    1,1,1,1,1,1,1,1, 4,6,12,14,12,14,20,22, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
    1,1,1,1,2,2,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1 };

/* A panel in an image of its own, the picture's width, that is copied into every picture as it is, stretched with it (Gauntlet Legends' players): only what
 * changes is drawn into it again, so that has to stay in its place too. */
static int wj_panel(uint32_t at)
{
    for (unsigned i = 0; i < 4; i++)
        if (g_wj.pan[i] && g_wj.pan[i] == at)
            return 1;
    return 0;
}

/* What is known of the panel is over: a game starts, or a state was loaded, whose panel can be at another place. */
static void wj_forget(void)
{
    memset(g_wj.pan, 0, sizeof(g_wj.pan));
    g_wj.npan = 0; g_wj.tim = 0; g_wj.own = 0;
}
/* A command of the kept list, before any of it is judged: the panel can be drawn to before it is copied. fw: the picture's width so far. */
static void wj_learn(unsigned op, const uint32_t *t, int *fw)
{
    const int n = (int)(t[0] & 0x3ff) + 1;
    if (op == 0x3f) {
        if (n >= W2_FW_MIN && n <= W2_FW_MAX && n > *fw)
            *fw = n;
    } else if (op == 0x3d)                              /* (a texture as wide as the picture, or none) */
        g_wj.tim = n >= *fw ? t[1] & 0xffffff : 0;
    else if ((op == 0x24 || op == 0x25) && g_wj.tim && *fw && (t[1] >> 12 & 0xfff) <= 16 && (int)(t[0] >> 12 & 0xfff) >= *fw * 4 - 48 && !wj_panel(g_wj.tim))
        g_wj.pan[g_wj.npan++ & 3] = g_wj.tim;
}

static int wj_put(uint32_t **p, unsigned *n, unsigned *cap, uint32_t a, uint32_t b)
{
    if (*n == *cap) {
        unsigned c = *cap ? *cap * 2 : 4096;
        uint32_t *q = (uint32_t *)realloc(*p, (size_t)c * 8);
        if (!q)
            return 1;
        *p = q; *cap = c;
    }
    (*p)[2 * *n] = a; (*p)[2 * *n + 1] = b;
    ++*n;
    return 0;
}
static int wj_emit(void *c, uint32_t w0, uint32_t w1) { (void)c; return wj_put(&g_wj.o, &g_wj.on_, &g_wj.ocap, w0, w1); }
static uint32_t wj_rd(void *c, uint32_t a)
{
    (void)c;
    if (a >= WJ_PC) {
        uint32_t i = (a - WJ_PC) >> 2;
        return i < 2 * g_wj.gn ? g_wj.g[i] : i & 1 ? 0 : 0xdf000000u;      /* (past the end: the list's end) */
    }
    return *(const uint32_t *)(const void *)(g_wj.ram + (a & 0x7ffffc));
}
static uint32_t wj_seg(void *c, uint32_t a) { (void)c; return a & 0xffffff; }

/* a triangle's sides and height in 10.2, from its edges */
static struct wide2d_piece wj_box(const uint32_t *t)
{
    const int yl = (int)((int32_t)(t[0] << 18) >> 18), ym = (int)((int32_t)((t[1] >> 16) << 18) >> 18), yh = (int)((int32_t)(t[1] << 18) >> 18);
    const int32_t *e = (const int32_t *)(const void *)t;                    /* xl dxl, xh dxh, xm dxm */
    const double y0 = (yh & ~3) / 4.0, a = yh / 4.0 - y0, b = yl / 4.0 - y0;
    double x[6], lo, hi;
    struct wide2d_piece p;
    x[0] = e[4] + a * e[5]; x[1] = e[4] + b * e[5];
    x[2] = e[6] + a * e[7]; x[3] = e[6] + (ym / 4.0 - y0) * e[7];
    x[4] = yl > ym ? e[2] + (yl - ym) / 4.0 * e[3] : x[3];
    x[5] = yl > ym ? e[2] : x[3];                       /* (the corner between the two short edges: all there is of it where the top is flat) */
    lo = hi = x[0];
    for (int i = 1; i < 6; i++) { if (x[i] < lo) lo = x[i]; if (x[i] > hi) hi = x[i]; }
    lo = lo / 16384.0; hi = hi / 16384.0;
#define WJ_C(v) (int16_t)((v) < -8000 ? -8000 : (v) > 8000 ? 8000 : (v))
    p.l = WJ_C(lo + (lo < 0 ? -0.5 : 0.5)); p.r = WJ_C(hi + (hi < 0 ? -0.5 : 0.5)); p.t = WJ_C(yh); p.b = WJ_C(yl); p.id = 0;
#undef WJ_C
    return p;
}
static int32_t wj_mul(int32_t v, int64_t k) { const int64_t r = ((int64_t)v * k) >> 16; return r > INT32_MAX ? INT32_MAX : r < INT32_MIN ? INT32_MIN : (int32_t)r; }
/* the triangle t (its whole command) made k (16.16) as wide about c (10.2) */
static void wj_scale(uint32_t *t, int c, int64_t k)
{
    const unsigned op = t[0] >> 24 & 63;
    const int64_t inv = ((int64_t)1 << 32) / k;
    const int64_t cx = (int64_t)c << 14;
    unsigned at = 8;
    for (int i = 2; i < 8; i += 2) {
        t[i] = (uint32_t)(int32_t)(cx + ((((int64_t)(int32_t)t[i] - cx) * k) >> 16));
        t[i + 1] = (uint32_t)wj_mul((int32_t)t[i + 1], k);
    }
    for (int part = 0; part < 2; part++) {              /* colour, texture: the step along x is words 2, 3 (whole) and 6, 7 (fraction) */
        if (!(op & (part ? 2 : 4)))
            continue;
        for (int i = 0; i < 2; i++) {
            const uint32_t h = t[at + 2 + i], l = t[at + 6 + i];
            const int32_t a = wj_mul((int32_t)((h & 0xffff0000u) | l >> 16), inv), b = wj_mul((int32_t)(h << 16 | (l & 0xffff)), inv);
            t[at + 2 + i] = ((uint32_t)a & 0xffff0000u) | (uint32_t)b >> 16;
            t[at + 6 + i] = (uint32_t)a << 16 | ((uint32_t)b & 0xffff);
        }
        at += 16;
    }
    if (op & 1)                                         /* depth: its step along x */
        t[at + 1] = (uint32_t)wj_mul((int32_t)t[at + 1], inv);
}
static void wj_squeeze(uint32_t *t, int c) { wj_scale(t, c, g_wide_k); }
static int wj_is_flat(uint32_t w0, uint32_t omh) { const unsigned op = w0 >> 24 & 63; return op >= 8 && op < 16 && !(op & 1) && (op & 2) && !(omh & 0x80000u) && (omh >> 20 & 3) < 2; }

/* N64_WIDE_PANEL=1 (set for a game): panels and gauges drawn as triangles with the texture's perspective on, as the world's are. They are told
 * by the projection the microcode loaded last: the picture's own flat one, 0..320 x 0..240 (Cruis'n Exotica's clock, time and rev counter). */
static int wj_is_picture(const uint32_t w[16])
{
    const int32_t sx = (int32_t)((w[0] & 0xffff0000u) | w[8] >> 16), sy = (int32_t)(w[2] << 16 | (w[10] & 0xffff));
    const int32_t tx = (int32_t)((w[6] & 0xffff0000u) | w[14] >> 16), ty = (int32_t)(w[6] << 16 | (w[14] & 0xffff));
    if (((w[1] | w[3] | w[5] | w[9] | w[11] | w[13]) & 0xffff) || (w[7] & 0xffff) != 1 || (w[15] & 0xffff))
        return 0;                                       /* (W is 1 all over) */
    if (((w[0] | w[8]) & 0xffff) || ((w[2] | w[10]) >> 16))
        return 0;
    return abs(sx - 65536 / 160) <= 4 && abs(abs(sy) - 65536 / 120) <= 4 && abs(tx + 65536) <= 1024 && abs(abs(ty) - 65536) <= 1024;
}
/* a projection was loaded: flat 1 the picture's flat one, 0 a camera */
static void wj_mark(int flat)
{
    if (!g_wj.on || (g_wj.nmk ? g_wj.mk[g_wj.nmk - 1].flat : g_wj.mk0) == flat)
        return;
    if (g_wj.nmk == 64) {                               /* (too many: the rest are taken for the world's) */
        g_wj.mk[63].flat = 0;
        return;
    }
    g_wj.mk[g_wj.nmk].at = g_wj.n; g_wj.mk[g_wj.nmk++].flat = flat;
}
static int wj_marked(unsigned i)
{
    int f = g_wj.mk0;
    for (unsigned k = 0; k < g_wj.nmk && g_wj.mk[k].at <= i; k++) f = g_wj.mk[k].flat;
    return f;
}
/* the triangle at pair i is one of a flat picture */
static int wj_flat_at(unsigned i, uint32_t omh)
{
    const uint32_t w0 = g_wj.w[2 * i];
    return wj_is_flat(w0, omh) || (g_wide_panel && wj_is_flat(w0, omh & ~0x80000u) && wj_marked(i));
}

/* Its corners are at different depths (the texture's W changes over it): a camera drew it, and that one is squeezed already (NBA Live 99's team
 * badges; with the perspective off, Indiana Jones' bubbles and spray). A flat picture's W is the same all over. */
static int wj_deep(const uint32_t *t)
{
    const unsigned op = t[0] >> 24 & 63;
    const uint32_t *x = t + (op & 4 ? 24 : 8);
    if (!(op & 2))
        return 0;
    for (int i = 3; i < 16; i += 8) {                   /* W's step along x, and along y */
        const int32_t d = (int32_t)((x[i] & 0xffff0000u) | x[i + 4] >> 16);
        if (d > 4096 || d < -4096)
            return 1;
    }
    return 0;
}

/* a line microcode was loaded (1), or another one (0) */
static void wj_text(int line)
{
    if (!g_wj.on || (g_wj.nln ? g_wj.ln[g_wj.nln - 1].on : g_wj.ln0) == line)
        return;
    if (g_wj.nln == 16) {                               /* (too many: no lines from here) */
        g_wj.ln[15].on = 0;
        return;
    }
    g_wj.ln[g_wj.nln].at = g_wj.n; g_wj.ln[g_wj.nln++].on = line;
}
static int wj_line_at(unsigned i)
{
    int f = g_wj.ln0;
    for (unsigned k = 0; k < g_wj.nln && g_wj.ln[k].at <= i; k++) f = g_wj.ln[k].on;
    return f;
}
/* A line of a line microcode (its scissor comes right before it): no texture, two of its sides parallel. Steep, it is one piece as high as the
 * line; lying down, it runs from its first point's height to its last's and the scissor cuts it at both. */
static int wj_line(const uint32_t *t)
{
    const unsigned op = t[0] >> 24 & 63;
    if (op < 8 || op >= 16 || (op & 2))
        return 0;
    return (t[0] & 0x3fff) == (t[1] >> 16 & 0x3fff) ? t[5] == t[7] : t[3] == t[5] && !t[7];
}
/* a line's scissor squeezed as the line is; a side at the picture's own stays there */
static void wj_line_scissor(const uint32_t *t, uint32_t *e0, uint32_t *e1)
{
    const struct wide2d_win w = wide2d_window();
    const int l = (int)(t[0] >> 12 & 0xfff), r = (int)(t[1] >> 12 & 0xfff);
    int a = l > w.l + 4 ? wide2d_x(l, w.c) : l, b = r < w.r - 4 ? wide2d_x(r, w.c) + 1 : r;
    if (a < 0) a = 0;
    if (b > 0xfff) b = 0xfff;
    *e0 = ((t[0] & 0x3fffffffu) | 0xc0000000u) & 0xff000fffu; *e0 |= (uint32_t)a << 12;
    *e1 = (t[1] & 0xff000fffu) | (uint32_t)b << 12;
}

/* A shade in front of the camera that covered the 4:3 picture to its sides and, squeezed with the world, stops short of them: one colour (no
 * texture), see-through, no depth written, over the whole height and as far from one side as from the other (Rogue Squadron's settings page). */
static int wj_shade(const uint32_t *t, uint32_t omh, uint32_t oml)
{
    const struct wide2d_win w = wide2d_window();
    struct wide2d_piece a;
    int gap;
    if ((t[0] >> 24 & 6) != 4 || (omh >> 20 & 3) >= 2 || (oml & 0x4020) != 0x4000)
        return 0;
    a = wj_box(t);
    gap = a.l - w.l;
    return gap > 0 && abs(gap - (w.r - a.r)) <= 8 && a.t <= w.t && a.b >= w.b && (int64_t)(a.r - a.l) * 65536 >= (int64_t)(w.r - w.l) * g_wide_k;
}
static void wj_moved(int l, int t, int r, int b)
{
    struct wide2d_piece *p = &g_wj.sq[g_wj.nsq++ % WJ_SQ];
    p->l = (int16_t)l; p->t = (int16_t)t; p->r = (int16_t)r; p->b = (int16_t)b;
}
/* The box a lies on what was squeezed: a gauge's needle, a frame's line drawn as triangles (World Driver Championship, Stunt Racer 64). The
 * pieces it touches, as one box, hold it, or all of it but an end 12 pixels long (a needle's tail). */
static int wj_on(const struct wide2d_piece *a)
{
    const unsigned n = g_wj.nsq < WJ_SQ ? g_wj.nsq : WJ_SQ;
    int l = 32767, t = 32767, r = -32768, b = -32768;
    for (unsigned i = 0; i < n; i++) {
        const struct wide2d_piece *p = &g_wj.sq[i];
        if (p->l > a->r + 8 || p->r < a->l - 8 || p->t > a->b + 8 || p->b < a->t - 8)
            continue;
        if (p->l < l) l = p->l;
        if (p->t < t) t = p->t;
        if (p->r > r) r = p->r;
        if (p->b > b) b = p->b;
    }
    return a->l >= l - 48 && a->r <= r + 48 && a->t >= t - 48 && a->b <= b + 48 && a->r - a->l <= r - l + 8 && a->b - a->t <= b - t + 8;
}
/* The fill rectangle at pair i, clear of the picture's sides, is a box: rectangles inside it follow and nothing of the world (Morita Shougi 64's
 * messages, whose box is cleared in fill mode). */
static int wj_is_box(unsigned i, int l, int t, int r, int b)
{
    const struct wide2d_win w = wide2d_window();
    unsigned in = 0;
    if (l < w.l + 8 || r > w.r - 8 || t < w.t + 8 || b > w.b - 8 || r - l < 64 || b - t < 32)
        return 0;
    for (i += 1; i < g_wj.scan && in < 4; i += wj_len[g_wj.w[2 * i] >> 24 & 63]) {
        const uint32_t *q = g_wj.w + 2 * i;
        const unsigned op = q[0] >> 24 & 63;
        if (op == 0x3f || op == 0x29 || (op >= 8 && op < 16))
            break;
        if (op == 0x24 || op == 0x25 || op == 0x36) {
            const int x1 = (int)(q[0] >> 12 & 0xfff), y1 = (int)(q[0] & 0xfff), x0 = (int)(q[1] >> 12 & 0xfff), y0 = (int)(q[1] & 0xfff);
            if (x0 < l - 8 || x1 > r + 8 || y0 < t - 8 || y1 > b + 8) {
                if (op != 0x36) break;
                continue;
            }
            in += op != 0x36;
        }
    }
    return in >= 4;
}

/* Backgrounds of S2DEX side by side (V-Rally 99's sky, wide2d_bgs), here as the strips they are drawn in: columns of rectangles a quarter of
 * the picture wide or more (less at its sides), one after the other and as high as each other, that make a band across it (the same
 * image may be set again between them). end: the pair after
 * the last rectangle looked at that this answer holds for. */
static int wj_band(unsigned i, unsigned *end)
{
    const struct wide2d_win w = wide2d_window();
    const int W = w.r - w.l;
    int l = 0, r = 0, t = 0, b = 0, cl = 0, cr = 0, ct = 0, cb = 0, n = 0, open = 0, ok = 1;     /* the band; the column being read */
    unsigned last = i, first = 0;
    for (;; i += wj_len[g_wj.w[2 * i] >> 24 & 63]) {
        const uint32_t *q = g_wj.w + 2 * i;
        const unsigned op = i < g_wj.scan ? q[0] >> 24 & 63 : 0x29;
        const int stop = op == 0x25 || op == 0x36 || (op == 0x3f && (q[1] & 0xffffff) != g_w2s.ca) || op == 0x29 || (op >= 8 && op < 16);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        if (op != 0x24 && !stop)
            continue;
        if (!stop) {
            x1 = (int)(q[0] >> 12 & 0xfff); y1 = (int)(q[0] & 0xfff); x0 = (int)(q[1] >> 12 & 0xfff); y0 = (int)(q[1] & 0xfff);
            if (open && x0 == cl && x1 == cr && abs(y0 - cb) < 8) { cb = y1; last = i; continue; }
        }
        if (open) {                                     /* a column ends */
            if (!first) first = last;
            if (cr - cl < W / 4 && cl > w.l + 4 && cr < w.r - 4) ok = 0;
            if (!n) { l = cl; r = cr; t = ct; b = cb; }
            else if (abs(ct - t) >= 8 || abs(cb - b) >= 8) break;
            else if (abs(cl - r) < 8) r = cr;
            else if (abs(cr - l) < 8) l = cl;
            else break;
            if (!ok) break;
            n++;
            *end = last + 2;
        }
        if (stop) break;
        cl = x0; cr = x1; ct = y0; cb = y1; last = i; open = 1;
    }
    if (ok && n >= 2 && b - t >= W / 8 && l <= w.l + W / 24 && r >= w.r - W / 24)
        return 1;
    *end = first + 2;                                   /* (the first column only) */
    return 0;
}

/* the flat triangles from pair i on (up to anything that draws otherwise, or another image): which are background */
static void wj_run(unsigned i, uint32_t omh)
{
    struct wide2d_run *q = &g_wj.tr;
    const struct wide2d_win v = wide2d_window();
    q->i = q->n = q->np = 0;
    memset(q->keep, 0, sizeof(q->keep));
    for (; i < g_wj.scan && q->np < W2_PIECES; i += wj_len[g_wj.w[2 * i] >> 24 & 63]) {
        const uint32_t *t = g_wj.w + 2 * i;
        const unsigned op = t[0] >> 24 & 63;
        if (op == 0x2f)
            omh = t[0];
        else if (op == 0x24 || op == 0x25 || op == 0x36 || op == 0x3f || op == 0x29)
            break;
        else if (op >= 8 && op < 16) {
            struct wide2d_piece *p = &q->p[q->np], *l = p - 1;
            if (!wj_flat_at(i, omh) || wj_deep(t))
                break;
            *p = wj_box(t);
            p->id = (uint16_t)q->n;
            if (q->np && l->l == p->l && l->r == p->r && l->t == p->t && l->b == p->b)      /* (the two halves of one rectangle) */
                p->id = l->id;
            else
                q->n++;
            q->np++;
        }
    }
    if (q->np)
        wide2d_judge(q, &v);
}

/* whole commands to the plugin, and at most one cut one at the end: a block that ended inside a command would stay in its buffer with all
 * that follows, until that is full and the rest of the picture is dropped */
static void wj_send(const uint32_t *w, unsigned n)
{
    for (unsigned i = 0; i < n; ) {
        unsigned k = 0;
        while (i + k < n && k < 4096)
            k += wj_len[w[2 * (i + k)] >> 24 & 63];
        if (k > n - i)
            k = n - i;
        g_wj.feed(w + 2 * i, k);
        i += k;
    }
}

/* the whole commands kept so far: judged, and sent on */
static void wj_flush(void)
{
    const int vp[8] = { g_w2s.vp_sx, g_w2s.vp_tx, g_w2s.vp_sy, g_w2s.vp_ty, g_w2s.vw[2], g_w2s.scr, g_sq2d, g_ortho_pending };
    unsigned i, gi = 0, run = 0;        /* run: flat triangles left of the ones judged */
    int bad = 0, soft = 0;              /* soft: the RDP has a bilinear othermode of ours */
    int fw = g_w2s.fw[0], cut = 0;      /* cut: the command before was a line's scissor, 1 squeezed, 2 left as the game's */
    unsigned band = 0; int in = 0;      /* wj_band's answer for the rectangles before this pair */
    if (!g_wj.scan)
        return;
    g_w2s.vp_sx = g_w2s.vp_tx = g_w2s.vp_sy = g_w2s.vp_ty = g_w2s.vw[2] = g_sq2d = g_ortho_pending = 0;    /* (viewports are not seen here) */
    g_w2s.scr = g_wj.own;
    g_w2s.rr.i = g_w2s.rr.n = 0;
    g_wj.gn = g_wj.on_ = 0;
    for (i = 0; i < g_wj.scan && !bad; i += wj_len[g_wj.w[2 * i] >> 24 & 63]) {
        const uint32_t *t = g_wj.w + 2 * i;
        const unsigned op = t[0] >> 24 & 63;
        if (g_wide_load)
            wj_learn(op, t, &fw);
        if (op >= 8 && op < 16)
            bad = wj_put(&g_wj.g, &g_wj.gn, &g_wj.gcap, 0x05000000u, 0);
        else {
            bad = wj_put(&g_wj.g, &g_wj.gn, &g_wj.gcap, (t[0] & 0x3fffffffu) | 0xc0000000u, t[1]);
            if (op == 0x24 || op == 0x25)
                bad = bad || wj_put(&g_wj.g, &g_wj.gn, &g_wj.gcap, 0xe1000000u, t[2]) || wj_put(&g_wj.g, &g_wj.gn, &g_wj.gcap, 0xf1000000u, t[3]);
        }
    }
    for (i = 0; i < g_wj.scan && !bad; ) {
        const uint32_t *t = g_wj.w + 2 * i;
        const unsigned op = t[0] >> 24 & 63, len = wj_len[op];
        const uint32_t w0 = (t[0] & 0x3fffffffu) | 0xc0000000u;
        int line = 0;
        gi += op == 0x24 || op == 0x25 ? 3 : 1;         /* (the next command in the list wide2d_layer reads) */
        if (op == 0x24 || op == 0x25) {
            struct wide2d_src s = { NULL, WJ_PC + 8 * gi, 2, 1, wj_rd, wj_seg, NULL, NULL, 0, 0, { 0 } };
            const unsigned long sq0 = g_w2.rect_sq;
            bad = soft && (wj_emit(NULL, 0xe7000000u, 0) || wj_emit(NULL, g_omh, g_oml));
            soft = 0;
            if (op == 0x25) in = 0;
            else if (i >= band) in = wj_band(i, &band);
            g_w2_keep = in;
            bad = bad || wide2d_rect(NULL, wj_emit, w0, t[1], t[2], t[3], g_omh, g_oml, &s);
            g_w2_keep = 0;
            if (g_w2.rect_sq != sq0)
                wj_moved((int)(t[1] >> 12 & 0xfff), (int)(t[1] & 0xfff), (int)(t[0] >> 12 & 0xfff), (int)(t[0] & 0xfff));
            run = 0;
            g_wj.rects++;
        } else if (op >= 8 && op < 16) {
            uint32_t v[44];
            int sq = 0;
            memcpy(v, t, len * 8);
            if (!cut)                                   /* (a line's scissor is no part of the picture's) */
                wide2d_commit();
            if (g_om_seen && wj_flat_at(i, g_omh) && !wj_deep(t) && !wide2d_offscreen()) {
                if (!run) {
                    wj_run(i, g_omh);
                    run = (unsigned)g_wj.tr.np;
                }
                if (run) {
                    const unsigned id = g_wj.tr.p[(unsigned)g_wj.tr.np - run--].id;
                    sq = !(g_wj.tr.keep[id >> 3] >> (id & 7) & 1);
                    if (sq) g_wj.tris++; else g_wj.tri_kept++;
                }
            } else {
                run = 0;
                g_wj.tri_other++;
                if (g_om_seen && !(op & 1) && g_wj.nsq && !wj_deep(t) && !wide2d_offscreen()) {
                    const struct wide2d_piece a = wj_box(t);
                    sq = wj_on(&a);
                    g_wj.tri_on += (unsigned)sq;
                }
                if (cut)                                /* (a line, as its scissor) */
                    sq = cut == 1;
                else if (g_om_seen && !sq && !wide2d_offscreen() && wj_shade(t, g_omh, g_oml))
                    wj_scale(v, wide2d_window().c, ((int64_t)1 << 32) / g_wide_k);
            }
            WIDE_TR("jit tri deep %d flat %d W %08x %08x op %02x %d,%d..%d,%d om %08x %08x cc %08x sq %d", wj_deep(t), wj_is_flat(t[0], g_omh), t[(op & 4 ? 24 : 8) + 3], t[(op & 4 ? 24 : 8) + 7], op, wj_box(t).l / 4, wj_box(t).t / 4, wj_box(t).r / 4, wj_box(t).b / 4, g_omh, g_oml, g_cc0, sq);
            if (sq) {
                const struct wide2d_piece a = wj_box(t);
                wj_moved(a.l, a.t, a.r, a.b);
                wj_squeeze(v, wide2d_window().c);
                if (!soft && wide_soften() && (g_omh >> 12 & 3) == 0) {
                    bad = wj_emit(NULL, 0xe7000000u, 0) || wj_emit(NULL, g_omh | 2u << 12, g_oml);
                    soft = 1;
                }
            } else if (soft) {
                bad = wj_emit(NULL, 0xe7000000u, 0) || wj_emit(NULL, g_omh, g_oml);
                soft = 0;
            }
            for (unsigned j = 0; j < len && !bad; j++)
                bad = wj_emit(NULL, v[2 * j], v[2 * j + 1]);
        } else {
            const unsigned long fill0 = g_w2.fill_sq;
            const int bl = (int)(t[1] >> 12 & 0xfff), bt = (int)(t[1] & 0xfff), br = (int)(t[0] >> 12 & 0xfff) + 4, bb = (int)(t[0] & 0xfff) + 4;
            if (op == 0x36 || op == 0x3f || op == 0x29)
                run = 0;
            if (op == 0x3f || op == 0x29)
                g_wj.nsq = 0;
            if (op == 0x36 && (g_omh >> 20 & 3) == 3 && wj_is_box(i, bl, bt, br, bb)) {
                g_w2s.bx[0] = bl; g_w2s.bx[1] = bt; g_w2s.bx[2] = br; g_w2s.bx[3] = bb;
            }
            if (op == 0x2f)
                soft = 0;
            else if (soft && (op == 0x36 || op == 0x29)) {
                bad = wj_emit(NULL, 0xe7000000u, 0) || wj_emit(NULL, g_omh, g_oml);
                soft = 0;
            }
            if (op == 0x3f)
                g_wj.own = wj_panel(t[1] & 0xffffff);
            bad = bad || wide2d_pass(NULL, wj_emit, w0, t[1]);
            g_w2s.scr = g_wj.own;
            if (op == 0x2d && i + 1 < g_wj.scan && wj_line_at(i) && wj_line(t + 2) && g_wide_k > 0 && !g_w2s.sc_as && !wide2d_offscreen()) {
                uint32_t e0 = g_w2s.sc0, e1 = g_w2s.sc1;
                line = i < g_wj.cam ? 1 : 2;
                if (line == 1) wj_line_scissor(t, &e0, &e1);
                if (e0 != g_w2s.se0 || e1 != g_w2s.se1) {
                    g_w2s.se0 = e0; g_w2s.se1 = e1;
                    bad = bad || wj_emit(NULL, e0, e1);
                }
                g_wj.lines++;
            }
            if (g_w2.fill_sq != fill0)
                wj_moved(bl, bt, br, bb);
        }
        cut = line;
        i += len;
    }
    if (soft && !bad)
        bad = wj_emit(NULL, 0xe7000000u, 0) || wj_emit(NULL, g_omh, g_oml);
    if (bad)                          /* (no memory: as the microcode made them) */
        wj_send(g_wj.w, g_wj.scan);
    else
        wj_send(g_wj.o, g_wj.on_);
    memmove(g_wj.w, g_wj.w + 2 * g_wj.scan, (size_t)(g_wj.n - g_wj.scan) * 8);
    g_wj.n -= g_wj.scan;
    { unsigned k = 0, m = 0;
      for (; k < g_wj.nmk && g_wj.mk[k].at <= g_wj.scan; k++) g_wj.mk0 = g_wj.mk[k].flat;
      for (; k < g_wj.nmk; k++, m++) { g_wj.mk[m] = g_wj.mk[k]; g_wj.mk[m].at -= g_wj.scan; }
      g_wj.nmk = m; }
    { unsigned k = 0, m = 0;
      for (; k < g_wj.nln && g_wj.ln[k].at <= g_wj.scan; k++) g_wj.ln0 = g_wj.ln[k].on;
      for (; k < g_wj.nln; k++, m++) { g_wj.ln[m] = g_wj.ln[k]; g_wj.ln[m].at -= g_wj.scan; }
      g_wj.nln = m; }
    if (g_wj.cam != ~0u)
        g_wj.cam -= g_wj.cam < g_wj.scan ? g_wj.cam : g_wj.scan;
    g_wj.scan = 0;
    g_w2s.vp_sx = vp[0]; g_w2s.vp_tx = vp[1]; g_w2s.vp_sy = vp[2]; g_w2s.vp_ty = vp[3]; g_w2s.vw[2] = vp[4]; g_w2s.scr = vp[5]; g_sq2d = vp[6]; g_ortho_pending = vp[7];
}

/* more commands (pairs) */
static int wj_add(uint32_t a, uint32_t b)
{
    if (wj_put(&g_wj.w, &g_wj.n, &g_wj.cap, a, b))
        return 1;
    while (g_wj.scan < g_wj.n) {
        const unsigned op = g_wj.w[2 * g_wj.scan] >> 24 & 63;
        if (g_wj.scan + wj_len[op] > g_wj.n)
            break;
        g_wj.scan += wj_len[op];
        if (op == 0x29)
            wj_flush();
    }
    return 0;
}
/* the plugin's command buffer gets the kept commands and the part of one after them; the rest of that one goes straight to it */
static void wj_end(void)
{
    wj_flush();
    if (g_wj.n) {
        g_wj.need = wj_len[g_wj.w[0] >> 24 & 63] - g_wj.n;
        wj_send(g_wj.w, g_wj.n);
        g_wj.n = 0;
    }
}
#endif
