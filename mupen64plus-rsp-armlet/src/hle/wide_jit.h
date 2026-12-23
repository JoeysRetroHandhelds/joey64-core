/*
 * Joey64 - wide_jit.h: N64_WIDE's 2D rule for graphics tasks that run on the recompiler (a microcode without a native build, or a task the
 * native build declined). Included by f3d.c, which owns the state. Only while such a task draws a wide picture:
 *  - the RDP commands it hands to the video plugin are kept (wj_take) up to the G_RDPFULLSYNC or the task's end, then judged as a whole and
 *    sent on (wj_flush), so nothing of the microcode's own display list has to be known;
 *  - texture rectangles, fills and scissors go through wide2d.h, with the kept commands as the list it reads ahead;
 *  - flat triangles (textured, without perspective and depth: text and panels drawn as triangles) are squeezed as RDP triangles: the edges about
 *    the picture's centre, the slopes with them, the x steps of colour and texture the other way. Those that make a background stay.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef WIDE_JIT_H
#define WIDE_JIT_H

#include <stdlib.h>
#include <string.h>
#include "wide2d.h"

#define WJ_PC 0x40000000u               /* wide2d_src addresses from here on are the kept commands, below it RDRAM */
typedef void (*wj_feed_fn)(const uint32_t *words, unsigned pairs);
static struct wide_jit {
    int on;
    uint32_t *w; unsigned n, cap;       /* the words kept: whole commands, and at the end a part of one (pairs) */
    unsigned scan, need;                /* pairs looked at; pairs of a command whose start was already sent */
    uint32_t *g; unsigned gn, gcap;     /* the same as display list commands for wide2d_layer */
    uint32_t *o; unsigned on_, ocap;    /* what goes out */
    const uint8_t *ram;
    wj_feed_fn feed;
    unsigned long tasks, rects, tris, tri_kept;
    int prev; int win[4], bar[2], fw;   /* the last recompiler task's: a declined native run has begun the task before us */
    struct wide2d_run tr;
} g_wj;

static const uint8_t wj_len[64] = {     /* pairs a command */
    1,1,1,1,1,1,1,1, 4,6,12,14,12,14,20,22, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
    1,1,1,1,2,2,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1 };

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
    double x[5], lo, hi;
    struct wide2d_piece p;
    x[0] = e[4] + a * e[5]; x[1] = e[4] + b * e[5];
    x[2] = e[6] + a * e[7]; x[3] = e[6] + (ym / 4.0 - y0) * e[7];
    x[4] = yl > ym ? e[2] + (yl - ym) / 4.0 * e[3] : x[3];
    lo = hi = x[0];
    for (int i = 1; i < 5; i++) { if (x[i] < lo) lo = x[i]; if (x[i] > hi) hi = x[i]; }
    lo = lo / 16384.0; hi = hi / 16384.0;
#define WJ_C(v) (int16_t)((v) < -8000 ? -8000 : (v) > 8000 ? 8000 : (v))
    p.l = WJ_C(lo + (lo < 0 ? -0.5 : 0.5)); p.r = WJ_C(hi + (hi < 0 ? -0.5 : 0.5)); p.t = WJ_C(yh); p.b = WJ_C(yl); p.id = 0;
#undef WJ_C
    return p;
}
static int32_t wj_mul(int32_t v, int64_t k) { const int64_t r = ((int64_t)v * k) >> 16; return r > INT32_MAX ? INT32_MAX : r < INT32_MIN ? INT32_MIN : (int32_t)r; }
/* the triangle t (its whole command) squeezed about c (10.2) */
static void wj_squeeze(uint32_t *t, int c)
{
    const unsigned op = t[0] >> 24 & 63;
    const int64_t k = g_wide_k, inv = ((int64_t)1 << 32) / g_wide_k;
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
}
static int wj_is_flat(uint32_t w0, uint32_t omh) { const unsigned op = w0 >> 24 & 63; return op >= 8 && op < 16 && !(op & 1) && (op & 2) && !(omh & 0x80000u) && (omh >> 20 & 3) < 2; }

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
            if (!wj_is_flat(t[0], omh))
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

static void wj_send(const uint32_t *w, unsigned n)
{
    for (unsigned i = 0; i < n; i += 4096)
        g_wj.feed(w + 2 * i, n - i < 4096 ? n - i : 4096);
}

/* the whole commands kept so far: judged, and sent on */
static void wj_flush(void)
{
    const int vp[8] = { g_w2s.vp_sx, g_w2s.vp_tx, g_w2s.vp_sy, g_w2s.vp_ty, g_w2s.vw[2], g_w2s.scr, g_sq2d, g_ortho_pending };
    unsigned i, gi = 0, run = 0;        /* run: flat triangles left of the ones judged */
    int bad = 0, soft = 0;              /* soft: the RDP has a bilinear othermode of ours */
    if (!g_wj.scan)
        return;
    g_w2s.vp_sx = g_w2s.vp_tx = g_w2s.vp_sy = g_w2s.vp_ty = g_w2s.vw[2] = g_w2s.scr = g_sq2d = g_ortho_pending = 0;    /* (viewports are not seen here) */
    g_w2s.rr.i = g_w2s.rr.n = 0;
    g_wj.gn = g_wj.on_ = 0;
    for (i = 0; i < g_wj.scan && !bad; i += wj_len[g_wj.w[2 * i] >> 24 & 63]) {
        const uint32_t *t = g_wj.w + 2 * i;
        const unsigned op = t[0] >> 24 & 63;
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
        gi += op == 0x24 || op == 0x25 ? 3 : 1;         /* (the next command in the list wide2d_layer reads) */
        if (op == 0x24 || op == 0x25) {
            struct wide2d_src s = { NULL, WJ_PC + 8 * gi, 2, 1, wj_rd, wj_seg, NULL, NULL, 0, 0, { 0 } };
            bad = soft && (wj_emit(NULL, 0xe7000000u, 0) || wj_emit(NULL, g_omh, g_oml));
            soft = 0;
            bad = bad || wide2d_rect(NULL, wj_emit, w0, t[1], t[2], t[3], g_omh, g_oml, &s);
            run = 0;
            g_wj.rects++;
        } else if (op >= 8 && op < 16) {
            uint32_t v[44];
            int sq = 0;
            memcpy(v, t, len * 8);
            wide2d_commit();
            if (g_om_seen && wj_is_flat(t[0], g_omh) && !wide2d_offscreen()) {
                if (!run) {
                    wj_run(i, g_omh);
                    run = (unsigned)g_wj.tr.np;
                }
                if (run) {
                    const unsigned id = g_wj.tr.p[(unsigned)g_wj.tr.np - run--].id;
                    sq = !(g_wj.tr.keep[id >> 3] >> (id & 7) & 1);
                    if (sq) g_wj.tris++; else g_wj.tri_kept++;
                }
            } else
                run = 0;
            if (sq) {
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
            if (op == 0x36 || op == 0x3f || op == 0x29)
                run = 0;
            if (op == 0x2f)
                soft = 0;
            else if (soft && (op == 0x36 || op == 0x29)) {
                bad = wj_emit(NULL, 0xe7000000u, 0) || wj_emit(NULL, g_omh, g_oml);
                soft = 0;
            }
            bad = bad || wide2d_pass(NULL, wj_emit, w0, t[1]);
        }
        i += len;
    }
    if (soft && !bad)
        bad = wj_emit(NULL, 0xe7000000u, 0) || wj_emit(NULL, g_omh, g_oml);
    if (bad)                                            /* (no memory: as the microcode made them) */
        wj_send(g_wj.w, g_wj.scan);
    else
        wj_send(g_wj.o, g_wj.on_);
    memmove(g_wj.w, g_wj.w + 2 * g_wj.scan, (size_t)(g_wj.n - g_wj.scan) * 8);
    g_wj.n -= g_wj.scan;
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
