/* Joey64 - tests for src/hle/wide.h (automatic geometry widescreen, dev prototype). Build on the PC:
 *   cc -O1 -I src/hle -o /tmp/test_wide tools/wide/test_wide.c src/hle/f3d_vtx_fx.c -lm -lpthread && /tmp/test_wide
 * Matrices are made as libultra makes them (guPerspectiveF / guOrthoF, then guMtxF2L's s15.16 split). */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "wide.h"
#include "wide2d.h"
#include "wide_shape.h"
static unsigned g_test_up;                               /* (the renderer's upscaling, 0 as without one) */
unsigned joey64_rdp_upscaling(void) { return g_test_up; }
static unsigned g_test_down;                             /* (down, where it differs: 2 by 3, 3 by 4) */
unsigned joey64_rdp_upscaling_down(void) { return g_test_down ? g_test_down : g_test_up; }
static int g_wide_load;                                  /* (f3d.c's) */
#include "wide_jit.h"

/* what wide_board.h needs of the core */
#define M64MSG_INFO 0
#define M64MSG_WARNING 0
#define armlet_log(level, ...) ((void)(level))
struct hle_task { uint8_t *rdram; };
static uint32_t hle_rd32(const struct hle_task *t, uint32_t a) { return *(const uint32_t *)(t->rdram + (a & 0x7ffffc)); }
static void hle_rdram_write(struct hle_task *t, uint32_t a, const uint32_t *w, uint32_t n) { memcpy(t->rdram + a, w, n); }
#define HLE_SEEN(t, a, n) ((void)0) /* hle.h: what a task read, for interpolation */
#include "wide_board.h"

/* wide2d.h's state (f3d.c's in the core) */
int32_t g_wide_k = 49152;
int g_wide_hud;
int g_wide2d_cur, g_ortho_pending, g_cc_seen, g_om_seen, g_sq2d, g_om_restore, g_wide_down, g_wide_edge, g_wide_panel, g_wide_bar, g_wide_wall, g_wide_ink, g_wide_tiny, g_wide_park;
uint32_t g_cc0, g_cc1, g_omh, g_oml;
struct wide2d_counts g_w2;
struct wide2d_state g_w2s;
int g_wide_vt;
int g_wide_bd;
int32_t g_wide_on = 49152;
static int g_wide_seen, g_wide_norm, g_wide_turns, g_prod, g_wide_recheck, g_ws_kind, g_ws_cam, g_wide_dma16, g_wide_dma_bal;
static double g_wide_box = 1, g_wide_shape;
static int32_t g_mp_x[4];
#include "wide_replay.h"
static int g_ws_seen;
int g_ws_img, g_ws_img_new;
static uint32_t ws_rdram(void *t, uint32_t a) { return *(const uint32_t *)((const uint8_t *)t + (a & 0x7ffffc)); }
#include "wide_still.h"
static int g_wide_paused;
#ifndef WIDE_TEST_OWN
static double g_wide_own;
#endif
#include "wide_dma.h"
static uint32_t cap[4096][2];
static int ncap;
static int capture(void *c, uint32_t w0, uint32_t w1) { (void)c; cap[ncap][0] = w0; cap[ncap][1] = w1; ncap++; return 0; }

const uint16_t rsp_reciprocal_rom[1024];   /* (f3d_vtx_fx.c links it; the matrix multiply does not read it) */

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void f2l(const float mf[4][4], struct f3d_mtx *m)
{
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            int32_t e = (int32_t)(mf[r][c] * 65536.0f);
            m->i[r][c] = (int16_t)(e >> 16);
            m->f[r][c] = (uint16_t)(e & 0xffff);
        }
}
static void persp(struct f3d_mtx *m, float fovy, float aspect, float n, float f, float scale)
{
    float mf[4][4] = { { 0 } }, cot = cosf(fovy * (float)M_PI / 360.f) / sinf(fovy * (float)M_PI / 360.f);
    mf[0][0] = cot / aspect; mf[1][1] = cot; mf[2][2] = (n + f) / (n - f); mf[2][3] = -1; mf[3][2] = 2 * n * f / (n - f); mf[3][3] = 0;
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) mf[r][c] *= scale;
    f2l(mf, m);
}
static void ortho(struct f3d_mtx *m, float l, float r_, float b, float t, float n, float f, float scale)
{
    float mf[4][4] = { { 0 } };
    mf[0][0] = 2 / (r_ - l); mf[1][1] = 2 / (t - b); mf[2][2] = -2 / (f - n);
    mf[3][0] = -(r_ + l) / (r_ - l); mf[3][1] = -(t + b) / (t - b); mf[3][2] = -(f + n) / (f - n); mf[3][3] = 1;
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) mf[r][c] *= scale;
    f2l(mf, m);
}
/* clip = v x M (row vector), doubles */
static void xform(const struct f3d_mtx *m, const double v[4], double out[4])
{
    for (int c = 0; c < 4; c++) {
        out[c] = 0;
        for (int r = 0; r < 4; r++) out[c] += v[r] * wide_mtx_get(m, r, c) / 65536.0;
    }
}

static void replays(void);
/* ---- the layout rules, with commands measured in games (pixels) ---- */
#define W0(op, xh, yh) ((uint32_t)(op) << 24 | (uint32_t)((xh) * 4) << 12 | (uint32_t)((yh) * 4))
#define W1(xl, yl) ((uint32_t)((xl) * 4) << 12 | (uint32_t)((yl) * 4))
#define CL(i) ((cap[i][1] >> 12 & 0xfff) / 4.0)                     /* a captured rectangle's left and right */
#define CR(i) ((cap[i][0] >> 12 & 0xfff) / 4.0)
#define SL(i) ((cap[i][0] >> 12 & 0xfff) / 4.0)                     /* a captured scissor's */
#define SR(i) ((cap[i][1] >> 12 & 0xfff) / 4.0)
static uint8_t tex[256];
static uint32_t tex_rd(void *t, uint32_t a) { (void)t; return a < 256 ? (uint32_t)tex[a] << 24 | tex[a + 1] << 16 | tex[a + 2] << 8 | tex[a + 3] : 0; }
static uint32_t dl[8192];
static int ndl;
static uint32_t dl_rd(void *t, uint32_t a) { (void)t; return a / 4 < 8192 ? dl[a / 4] : 0; }
static uint32_t dl_seg(void *t, uint32_t a) { (void)t; return a & 0xffffff; }
static void put(uint32_t a, uint32_t b) { dl[ndl++] = a; dl[ndl++] = b; }
static void cimg(int w) { wide2d_pass(0, capture, 0xff100000u | (uint32_t)(w - 1), 0x100000); }
static void scissor(double l, double t, double r, double b) { wide2d_pass(0, capture, 0xed000000u | (uint32_t)(l * 4) << 12 | (uint32_t)(t * 4), (uint32_t)(r * 4) << 12 | (uint32_t)(b * 4)); }
static void fillrect(double l, double t, double r, double b) { wide2d_pass(0, capture, W0(0xf6, r, b), W1(l, t)); }
static void mode(unsigned cyc) { wide2d_pass(0, capture, 0xef000000u | cyc << 20 | 2u << 12, 0); }
/* a running game: two pictures cw wide drawn under one scissor, both widened; then the test's own task */
static void game(int cw, double l, double t, double r, double b)
{
    memset(&g_w2s, 0, sizeof(g_w2s)); memset(&g_w2, 0, sizeof(g_w2));
    g_wide_k = 49152; g_wide_down = 0; g_wide_vt = 0; g_sq2d = g_om_restore = g_ortho_pending = 0;
    g_cc_seen = 1; g_cc0 = 0xfc121824u; g_cc1 = 0xff33ffffu;
    for (int i = 0; i < 3; i++) {
        wide2d_task_begin();
        g_wide2d_cur = 1;
        cimg(cw); scissor(0, 0, cw, 240); mode(3); fillrect(0, 0, cw - 1, 239);     /* (the clear is wider than the picture) */
        scissor(l, t, r, b); mode(0); fillrect(l, t, r, b);
    }
    mode(0);
    ncap = 0;
}
/* a texture rectangle sent through, with the list after it (dl from pc) */
static void trect(double l, double t, double r, double b, uint32_t st, unsigned step, uint32_t pc, int gbi2)
{
    struct wide2d_src src = { 0, pc, gbi2 ? 2 : 1, 0, dl_rd, dl_seg, 0, 0, 0, 0, { 0 } };
    CHECK(!wide2d_rect(0, capture, W0(0xe4, r, b), W1(l, t), st, step << 16 | 1024u, 0, 0, pc ? &src : 0), "rect emit failed");
}
struct tr { double l, t, r, b; };
/* a list of rectangles as a game writes it (load, rectangle, halves), then each sent through in order; how many kept their place */
static uint32_t depth[2048];                        /* run: G_SETPRIMDEPTH before the rectangle (0: none) */
static double sent[2048][2];                        /* run: where each rectangle went */
static int run(const struct tr *q, int n, int gbi2, unsigned step, uint32_t tail)
{
    int kept = 0, copy = step == 4096;
    ndl = 2;
    for (int i = 0; i < n; i++) {
        put(0xfd100000u | 31u, 0x200000); put(depth[i] ? 0xee000000u : 0xf3000000u, depth[i] ? depth[i] : 0x073ff100u);
        put(W0(0xe4, q[i].r, q[i].b), W1(q[i].l, q[i].t)); put(gbi2 ? 0xe1000000u : 0xb4000000u, 0); put(gbi2 ? 0xf1000000u : 0xb3000000u, 0);
    }
    put(tail, 0); put(gbi2 ? 0xdf000000u : 0xb8000000u, 0);
    if (copy) mode(2);
    for (int i = 0; i < n; i++) {
        if (depth[i]) wide2d_pass(0, capture, 0xee000000u, depth[i]);
        ncap = 0;
        trect(q[i].l, q[i].t, q[i].r, q[i].b, 0, step, (uint32_t)(2 + 10 * i + 10) * 4, gbi2);
        kept += ncap == 2 && CL(0) == q[i].l && CR(0) == q[i].r;
        for (int j = 0; j < ncap; j++) if (cap[j][0] >> 24 == 0xe4) { sent[i][0] = CL(j); sent[i][1] = CR(j); }
    }
    return kept;
}
/* flat tiles, each with a matrix of its own: loaded, or pushed and multiplied onto the last one and popped; four or five vertices, two
 * triangles, or four that meet in the middle. Sent through in order; how many kept their place. gbi 0 Fast3D, 1 F3DEX, 2 F3DEX2. */
static int fvp[4] = { 640, 640, 480, 480 };
static int flats(const struct tr *q, int n, int gbi, int push, int fan)
{
    static const int two[2][3] = { { 0, 1, 2 }, { 1, 3, 2 } }, four[4][3] = { { 0, 1, 4 }, { 1, 3, 4 }, { 3, 2, 4 }, { 2, 0, 4 } };
    struct f3d_mtx pj, mv, mp;
    double v[5][3];
    int kept = 0, pc[200], nv = fan ? 5 : 4;
    ortho(&pj, 0, 320, 0, 240, -10, 10, 1);
    ndl = 0;
    for (int i = 0; i <= n; i++) {                      /* its matrix at 0x4000 + 160 i, its vertices behind it; the last one is the base, on the game's stack */
        uint32_t *m = dl + (i < n ? 0x4000 + 160 * i : 0x3000 - 64) / 4, *vt = m + 16;
        int w = (int)(q[i].r - q[i].l), h = (int)(q[i].b - q[i].t), tx = i < n ? (int)(q[i].l * 65536) : 0, ty = i < n ? (int)((240 - q[i].b) * 65536) : 0;
        memset(m, 0, 64);
        m[0] = 1u << 16; m[2] = 1; m[5] = 1u << 16; m[7] = 1;      /* (whole parts: 1 on the diagonal) */
        m[6] = ((uint32_t)tx & 0xffff0000u) | (uint32_t)ty >> 16;
        m[14] = (uint32_t)tx << 16 | ((uint32_t)ty & 0xffff);
        if (i == n) break;
        for (int k = 0; k < nv; k++) { vt[k * 4] = (uint32_t)(k == 4 ? w / 2 : k & 1 ? w : 0) << 16 | (uint32_t)(k == 4 ? h / 2 : k & 2 ? h : 0); vt[k * 4 + 1] = 0; }
        put(gbi == 2 ? 0xda380000u | (push ? 0 : 3) : 0x01000040u | (push ? 4u : 2u) << 16, 0x4000 + 160 * i);
        pc[i] = ndl * 4;
        put(gbi == 2 ? 0x01000000u | (uint32_t)nv << 12 | (uint32_t)nv * 2 : gbi ? 0x04000000u | (uint32_t)nv << 10 | 0x3f : 0x04000040u | (uint32_t)(nv - 1) << 20, 0x4000 + 160 * i + 64);
        for (int k = 0; k < (fan ? 4 : 2); k++) {
            const int *t = fan ? four[k] : two[k], x = gbi ? 2 : 10;
            uint32_t tri = (uint32_t)(t[0] * x) << 16 | (uint32_t)(t[1] * x) << 8 | (uint32_t)(t[2] * x);
            put(gbi == 2 ? 0x05000000u | tri : 0xbf000000u, gbi == 2 ? 0 : tri);
        }
        if (push) put(gbi == 2 ? 0xd8380002u : 0xbd000000u, gbi == 2 ? 64 : 0);
    }
    put(gbi == 2 ? 0xdf000000u : 0xb8000000u, 0);
    g_w2s.vp_sx = fvp[0]; g_w2s.vp_tx = fvp[1]; g_w2s.vp_sy = fvp[2]; g_w2s.vp_ty = fvp[3];
    for (int i = 0; i < n; i++) {
        struct wide2d_src src = { 0, (uint32_t)pc[i], gbi, 0, dl_rd, dl_seg, &mv, &pj, 0x3000, 0, { 0 } };
        double w = q[i].r - q[i].l, h = q[i].b - q[i].t;
        memset(&mv, 0, sizeof(mv));
        for (int k = 0; k < 4; k++) mv.i[k][k] = 1;
        mv.i[3][0] = (int16_t)floor(q[i].l); mv.f[3][0] = (uint16_t)((q[i].l - floor(q[i].l)) * 65536); mv.i[3][1] = (int16_t)(240 - q[i].b);
        f3d_mtx_mul_scalar(&mv, &pj, &mp);
        for (int k = 0; k < nv; k++) { v[k][0] = k == 4 ? w / 2 : k & 1 ? w : 0; v[k][1] = k == 4 ? h / 2 : k & 2 ? h : 0; v[k][2] = 0; }
        g_ortho_pending = 1; g_sq2d = 0;
        kept += !wide2d_batch(&mp, v, (unsigned)nv, &src);
    }
    return kept;
}
/* backgrounds (l, w, y, h in pixels) one after the other in a list, a call of another list between them: how many are background */
static int bgs(const double (*q)[4], int n)
{
    int kept = 0;
    ndl = 0;
    for (int i = 0; i < n; i++) { put(i ? 0xde000000u : 0xed000000u, i ? 0xa1130u : 1312u << 12 | 960u); put(0x0a000000u, 0x4000u + 64u * (uint32_t)i); }
    put(0xdf000000u, 0);
    for (int i = 0; i < n; i++) {
        dl[0x1001 + 16 * i] = (uint32_t)(uint16_t)(int)(q[i][0] * 4) << 16 | (uint32_t)(q[i][1] * 4);
        dl[0x1003 + 16 * i] = (uint32_t)(uint16_t)(int)(q[i][2] * 4) << 16 | (uint32_t)(q[i][3] * 4);
    }
    for (int i = 0; i < n; i++) {
        const struct wide2d_src src = { 0, (uint32_t)(16 * i + 16), 2, 0, dl_rd, dl_seg, 0, 0, 0, 0, { 0 } };
        kept += wide2d_bgs(&src, 0x4000u + 64u * (uint32_t)i, 0x09, 0x0a);
    }
    return kept;
}
/* a sky of one quad among 28 points loaded at once, under a camera: whether its triangles' four points are found (b: a fifth point used) */
static int used4(int b)
{
    struct f3d_mtx mp;
    double v[28][3], q[4][3];
    const struct wide2d_src src = { 0, 0, 2, 0, dl_rd, dl_seg, 0, 0, 0, 0, { 0 } };
    memset(&mp, 0, sizeof(mp));
    for (int k = 0; k < 4; k++) mp.i[k][k] = 1;
    memset(v, 0, sizeof(v));
    for (int i = 0; i < 28; i++) { v[i][0] = i & 1 ? 0.76 : -0.76; v[i][1] = i & 2 ? 1.02 : -1.02; }
    ndl = 0;
    put(0x0101c038u, 0x5000);
    put(0x06101612u, b ? 0x00101418u : 0x00101416u);
    put(0xdf000000u, 0);
    g_ortho_pending = 2; g_om_seen = 1; g_oml = 0;
    return wide2d_used4(&mp, (const double (*)[3])v, 28, &src, q);
}
/* the same sky under a turned camera, with a haze drawn from the same points: how far (thousandths of half a picture) its corners end from where the
 * game had them, across and up; the haze's points must stay. what: 1 the sky reaches in to 0.9 only, 2 with depth; -1 when nothing is moved */
static int cover4(int what)
{
    struct f3d_mtx mp;
    double v[28][3], worst = 0;
    int16_t in[28][3];
    struct { int16_t x, y, z; } p[28];
    const struct wide2d_src src = { 0, 0, 2, 0, dl_rd, dl_seg, 0, 0, 0, 0, { 0 } };
    /* the camera turned by a, tilted by b, its picture 1.1 and 1.4 by the distance */
    const double a = 0.7, b = 0.3, X[3] = { cos(a), 0, -sin(a) }, Y[3] = { sin(a) * sin(b), cos(b), cos(a) * sin(b) }, Z[3] = { sin(a) * cos(b), -sin(b), cos(a) * cos(b) };
    double m[4][4] = { { 0 } }, half = what == 1 ? 0.9 : 0.996;
    for (int r = 0; r < 3; r++) { m[r][0] = 0.75 * 1.1 * X[r]; m[r][1] = 1.4 * Y[r]; m[r][3] = Z[r]; }
    m[3][3] = 100;
    memset(&mp, 0, sizeof(mp));
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) { const int32_t q = (int32_t)lrint(m[r][c] * 65536); mp.i[r][c] = (int16_t)(q >> 16); mp.f[r][c] = (uint16_t)q; }
    for (int i = 0; i < 28; i++) {
        const int sky = i >= 8 && i < 12;
        const double w = sky ? 5300 : 3000 + 40 * i, x = (i & 1 ? 1 : -1) * (sky ? half : 1.3) * w / 1.1, y = (i & 2 ? -1 : 1) * (sky ? 0.996 : 0.6) * w / 1.4, z = w - 100;
        for (int r = 0; r < 3; r++) { in[i][r] = (int16_t)lrint(x * X[r] + y * Y[r] + z * Z[r]); v[i][r] = in[i][r]; }
        p[i].x = in[i][0]; p[i].y = in[i][1]; p[i].z = in[i][2];
    }
    ndl = 0;
    put(0x0101c038u, 0x5000);
    put(0x06101612u, 0x00101416u);
    put(0x06000602u, 0x00000406u);
    put(0xdf000000u, 0);
    memset(&g_w2s, 0, sizeof(g_w2s)); g_w2s.vp_sx = 640; g_w2s.vp_tx = 640; g_w2s.vp_sy = 480; g_w2s.vp_ty = 480;
    g_ortho_pending = 2; g_om_seen = 1; g_oml = what == 2 ? 0x30 : 0;
    if (wide2d_batch(&mp, (const double (*)[3])v, 28, &src) || !g_w2s.cov)
        return -1;
    wide2d_cover_in(&mp, p, 28);
    for (int i = 0; i < 28; i++) {
        const double q[3] = { p[i].x, p[i].y, p[i].z };
        double o[4], g[4];
        for (int c = 0; c < 4; c++) { o[c] = m[3][c]; g[c] = m[3][c]; for (int r = 0; r < 3; r++) { o[c] += q[r] * m[r][c]; g[c] += v[i][r] * m[r][c]; } }
        const double k = i >= 8 && i < 12 ? 0.75 : 1;
        worst = fmax(worst, fmax(fabs(o[0] / o[3] - g[0] / g[3] / k), fabs(o[1] / o[3] - g[1] / g[3])));
    }
    return g_w2s.cov ? -2 : (int)ceil(worst * 1000);
}
/* the first column (n corners at x, h high) of a grid through an orthographic projection whose list can't be read: whether it stays as it is */
static int column(double x, double h, int n)
{
    struct f3d_mtx mp;
    double v[8][3];
    memset(&mp, 0, sizeof(mp));
    for (int k = 0; k < 4; k++) mp.i[k][k] = 1;
    for (int i = 0; i < n; i++) { v[i][0] = x; v[i][1] = 1 - h * i / (n - 1); v[i][2] = 0; }
    memset(&g_w2s, 0, sizeof(g_w2s)); g_om_seen = 1; g_oml = 0; g_ortho_pending = 1; g_sq2d = 0;
    g_w2s.vp_sx = 640; g_w2s.vp_tx = 640; g_w2s.vp_sy = 480; g_w2s.vp_ty = 480;
    return !wide2d_batch(&mp, (const double (*)[3])v, (unsigned)n, NULL);
}
/* a small flat item from x to x + w (half pictures): whether it stays as it is */
static int parked(double x, double w)
{
    struct f3d_mtx mp;
    const double v[4][3] = { { x, 0.1, 0 }, { x + w, 0.1, 0 }, { x + w, 0.2, 0 }, { x, 0.2, 0 } };
    memset(&mp, 0, sizeof(mp));
    for (int k = 0; k < 4; k++) mp.i[k][k] = 1;
    memset(&g_w2s, 0, sizeof(g_w2s)); g_om_seen = 1; g_oml = 0; g_ortho_pending = 1; g_sq2d = 0;
    g_w2s.vp_sx = 640; g_w2s.vp_tx = 640; g_w2s.vp_sy = 480; g_w2s.vp_ty = 480;
    return !wide2d_batch(&mp, v, 4, NULL);
}
/* a flat panel w wide at x (half pictures) under a camera, 20 points at the address at: whether it stays as it is */
static double lean;
static int panel4(double x, double w, uint32_t at)      /* the same in 4 vertices, past the top and the bottom */
{
    struct f3d_mtx mp;
    double v[4][3];
    const struct wide2d_src src = { 0, 0, 2, 0, dl_rd, dl_seg, 0, 0, 0, 0, { 0 } };
    memset(&mp, 0, sizeof(mp));
    for (int k = 0; k < 4; k++) mp.i[k][k] = 1;
    for (int i = 0; i < 4; i++) { v[i][0] = 0.75 * (x + (i & 1 ? w : 0)); v[i][1] = (i & 2 ? 2.7 : -0.7) + lean * (x + (i & 1 ? w : 0)); v[i][2] = 0; }
    ndl = 0;
    put(0x01004008u, at); put(0xdf000000u, 0);
    g_ortho_pending = 2; g_om_seen = 1; g_oml = 0;
    return wide2d_batch(&mp, v, 4, &src) && g_ortho_pending == 4;
}
static int panel(double x, double w, uint32_t at)
{
    struct f3d_mtx mp;
    double v[20][3];
    const struct wide2d_src src = { 0, 0, 2, 0, dl_rd, dl_seg, 0, 0, 0, 0, { 0 } };
    memset(&mp, 0, sizeof(mp));
    for (int k = 0; k < 4; k++) mp.i[k][k] = 1;
    for (int i = 0; i < 20; i++) { v[i][0] = 0.75 * (x + w * (i % 5) / 4); v[i][1] = 0.1 + 0.3 * (i / 5); v[i][2] = 0; }
    ndl = 0;
    put(0x01014028u, at); put(0xdf000000u, 0);
    g_ortho_pending = 2; g_om_seen = 1; g_oml = 0;
    return wide2d_batch(&mp, v, 20, &src) && g_ortho_pending == 4;
}
/* a grid of 16 corners under a camera, with depth, half pictures w wide and h high: whether it stays as it is. what: 1 a textured one, 2 one of 4 corners, 3 it leans away,
 * 4 its corners are four small patches in the picture's corners, 5 one square of it isn't drawn, 6 the combiner changes before its triangles,
 * 7 two triangles from corner to corner */
static int shade3d(double w, double h, int what)
{
    struct f3d_mtx mp;
    double v[16][3];
    const struct wide2d_src src = { 0, 0, 2, 0, dl_rd, dl_seg, 0, 0, 0, 0, { 0 } };
    const int e = what == 2 ? 2 : 4;
    memset(&mp, 0, sizeof(mp));
    for (int k = 0; k < 4; k++) mp.i[k][k] = 1;
    if (what == 3) mp.f[1][3] = 0x1000;
    for (int i = 0; i < e * e; i++) { v[i][0] = 0.75 * w * (2.0 * (i % e) / (e - 1) - 1); v[i][1] = h * (2.0 * (i / e) / (e - 1) - 1); v[i][2] = 0; }
    for (int i = 0; what == 4 && i < 16; i++) { v[i][0] = 0.75 * w * (i % 4 < 2 ? -1 : 1) * (i % 2 ? 1 : 0.95); v[i][1] = h * (i / 4 < 2 ? -1 : 1) * (i / 4 % 2 ? 1 : 0.95); }
    ndl = 0;
    put(0x01000000u | (uint32_t)(e * e) << 12 | (uint32_t)(e * e) * 2, 0x7100);
    if (what == 6) put(0xfcffffffu, 0xfffcf87cu);
    for (int i = 0; i < (e - 1) * (e - 1); i++) {
        const uint32_t x = i % (e - 1), y = i / (e - 1), a = 2 * (y * e + x), d = 2 * e;
        if (what == 7) { if (!i) put(0x06000000u | 0u << 16 | 6u << 8 | 24u, 6u << 16 | 30u << 8 | 24u); continue; }
        if ((what == 4 && (x == 1 || y == 1)) || (what == 5 && i == 4)) continue;
        put(0x06000000u | a << 16 | (a + 2) << 8 | (a + d), (a + 2) << 16 | (a + d + 2) << 8 | (a + d));
    }
    put(0xdf000000u, 0);
    memset(&g_w2s, 0, sizeof(g_w2s)); g_ortho_pending = 2; g_om_seen = 1; g_oml = 0x00552078; g_cc_seen = 1; g_cc0 = 0xfcffffffu; g_cc1 = what == 1 ? 0xfffcf87cu : 0xfffe793cu;
    const int r = wide2d_batch(&mp, (const double (*)[3])v, (unsigned)(e * e), &src) && g_ortho_pending == 4;
    g_ortho_pending = g_om_seen = g_cc_seen = 0;
    return r;
}
static void layout(void)
{
    static struct tr q[400];
    int n, d;
    /* the picture: what the scissors cover, centred on the image unless the game shows only a part of it */
    game(320, 0, 0, 320, 240); CHECK(wide2d_window().c == 640, "full frame: centre %d", wide2d_window().c);
    g_w2s.have_sc = 1; g_w2s.sc0 = 80u << 12 | 80u; g_w2s.sc1 = 1200u << 12 | 880u;
    CHECK(wide2d_window().l == 80 && wide2d_window().r == 1200, "Hey You, Pikachu: %d .. %d (want 20 .. 300)", wide2d_window().l / 4, wide2d_window().r / 4);
    g_w2s.sc0 = 80u << 12 | 680u;
    CHECK(wide2d_window().l == 0 && wide2d_window().r == 1280, "a text box's scissor: %d .. %d (want the picture)", wide2d_window().l / 4, wide2d_window().r / 4);
    game(320, 0, 0, 320, 240);
    {
        static const double sky[2][4] = { { -112, 256, -23, 84 }, { 144, 256, -23, 84 } }, one[1][4] = { { 40, 200, 180, 40 } }, two[2][4] = { { 16, 64, 180, 40 }, { 240, 64, 180, 40 } }, part[2][4] = { { 16, 64, 180, 40 }, { 80, 64, 180, 40 } };
        CHECK(bgs(sky, 2) == 2, "V-Rally 99's sky: %d of 2 kept", bgs(sky, 2));
        g_w2_band.h = 0;
        CHECK(bgs(one, 1) == 0 && bgs(two, 2) == 0 && bgs(part, 2) == 0, "backgrounds that are no band were kept%s", "");
    }
    game(320, 0, 0, 320, 240);
    CHECK(column(-1, 1.0, 7) == 1, "a grid's first column on the picture's side moved");
    CHECK(column(-0.9, 1.0, 7) == 0 && column(-1, 0.2, 7) == 0, "a column inside the picture, or a short one, is background");
    {
        const int a0 = panel(-1.9, 1.5, 0x5000), a1 = panel(-0.4, 1.5, 0x5000);
        wide2d_task_begin();
        const int b0 = panel(-1.8, 1.5, 0x5000), b1 = panel(-0.3, 1.5, 0x5000);
        game(320, 0, 0, 320, 240);
        const int c0 = panel(-1.9, 1.5, 0x5000), c1 = panel(-0.2, 1.5, 0x5000), c2 = panel(1.3, 1.5, 0x6000);
        CHECK(!a0 && a1 && b0 && b1 && !c0 && !c1 && !c2, "Vigilante 8's sky: %d %d, then %d %d; panels apart %d %d %d", a0, a1, b0, b1, c0, c1, c2);
    }
    game(320, 0, 0, 320, 240);
    {   /* Star Fox 64's: its first covers the picture, the second begins at the first one's side (it was squeezed over it); both stay as the view turns */
        const int a0 = panel4(-1.1, 2.2, 0x5000), a1 = panel4(1.1, 2.2, 0x5000);
        wide2d_task_begin();
        const int m = panel(-1.9, 1.5, 0x7000);         /* (another panel, in many vertices, between them) */
        const int b0 = panel4(-0.7, 2.2, 0x5000), b1 = panel4(-2.9, 2.2, 0x5000);
        game(320, 0, 0, 320, 240);
        const int c0 = panel4(-0.7, 2.2, 0x5000), c1 = panel4(1.8, 2.2, 0x5000);
        game(320, 0, 0, 320, 240); lean = 0.1;          /* (the view leans) */
        const int d0 = panel4(-0.7, 2.2, 0x5000), d1 = panel4(-2.9, 2.2, 0x5000);
        lean = 0;
        CHECK(!d0 && d1, "Star Fox 64's sky, leaning: %d %d", d0, d1);
        CHECK(a0 && a1 && !m && b0 && b1 && !c0 && !c1, "Star Fox 64's sky: %d %d, then %d %d; apart %d %d", a0, a1, b0, b1, c0, c1);
    }
    CHECK(shade3d(0.95, 0.95, 0) && shade3d(1.1, 1.2, 0), "Robotron 64's backdrop squeezed");
    CHECK(!shade3d(0.8, 0.95, 0) && !shade3d(0.95, 0.8, 0) && !shade3d(1.6, 1.6, 0) && !shade3d(0.95, 0.95, 1) && !shade3d(0.95, 0.95, 2) && !shade3d(0.95, 0.95, 3) && !shade3d(0.95, 0.95, 4) && !shade3d(0.95, 0.95, 5) && !shade3d(0.95, 0.95, 6) && !shade3d(0.95, 0.95, 7), "a panel that is no backdrop of shading kept as wide as the picture");
    CHECK(used4(0) == 1 && used4(1) == 0, "F-Zero X's sky: %d %d", used4(0), used4(1)); g_ortho_pending = g_om_seen = 0;
    {
        const int c0 = cover4(0), c1 = cover4(1), c2 = cover4(2);
        CHECK(c0 >= 0 && c0 <= 1 && c1 == -1 && c2 == -1, "a sky drawn from the same points as a haze: %d %d %d", c0, c1, c2);
        g_ortho_pending = g_om_seen = 0; g_oml = 0;
    }
    game(384, 0, 8, 304, 232); CHECK(wide2d_window().c == 608, "Mario Tennis: centre %d (want 152 px)", wide2d_window().c);
    game(320, 0, 12, 308, 228); CHECK(wide2d_window().c == 616 || wide2d_window().c == 640, "Paper Mario: centre %d", wide2d_window().c);
    game(320, 12, 8, 308, 232); CHECK(wide2d_window().c == 640, "Tsumi: centre %d", wide2d_window().c);
    game(640, 0, 0, 320, 240); CHECK(wide2d_window().c == 640, "a picture in half of a 640 image: centre %d", wide2d_window().c);
    game(640, 16, 20, 304, 460); CHECK(wide2d_window().c == 640, "NBA in the Zone 2000, the frame in half of a 640 image: centre %d", wide2d_window().c);
    /* Banjo-Kazooie's pause: the last picture drawn back in 32 x 32 pieces from an image as wide as the picture */
    game(292, 0, 0, 292, 216);
    wide2d_pass(0, capture, 0xfd100000u | 291u, 0x200000);
    for (int y = 0; y < 7; y++) for (int x = 0; x < 9; x++) {
        ncap = 0; trect(x * 32, y * 32, x * 32 + 32, y * 32 + 32, (uint32_t)(x * 32 * 32) << 16 | (uint32_t)(y * 32 * 32), 1024, 0, 0);
        CHECK(ncap == 2 && CL(0) == x * 32, "Banjo-Kazooie's frozen frame: piece %d,%d moved to %.2f", x, y, CL(0));
    }
    ncap = 0; trect(100, 20, 116, 36, 0, 1024, 0, 0);
    CHECK(CL(0) != 100, "an item from a 292 wide image not at its own place: not squeezed");
    /* Paper Mario's background: two columns of strips 12 .. 160 .. 308; its HUD after it */
    for (n = 0; n < 60; n++) { q[n].l = n & 1 ? 160 : 12; q[n].r = n & 1 ? 308 : 160; q[n].t = 20 + (n / 2) * 6; q[n].b = q[n].t + 6; }
    q[n].l = 40; q[n].t = 30; q[n].r = 56; q[n].b = 46; n++;
    game(320, 12, 20, 308, 220); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 60, "Paper Mario's background: %d of 60 kept, the HUD on it squeezed", d);
    game(320, 12, 20, 308, 220); d = run(q, n, 0, 1024, 0xbf000000u); CHECK(d == 60, "the same with F3DEX commands: %d of 60", d);
    {   /* its status bar: two blocks of four, the left one lower: one item, all of it moves; one height from side to side stays */
        static const struct tr bar[8] = { { 12, 18, 99, 35 }, { 99, 18, 186, 35 }, { 12, 35, 99, 53 }, { 99, 35, 186, 53 },
                                          { 186, 18, 247, 30 }, { 247, 18, 308, 30 }, { 186, 30, 247, 43 }, { 247, 30, 308, 43 } };
        for (int slide = -30; slide <= 0; slide += 5) {
            for (n = 0; n < 8; n++) { q[n] = bar[n]; q[n].t = bar[n].t + slide < 0 ? 0 : bar[n].t + slide; q[n].b = bar[n].b + slide < 0 ? 0 : bar[n].b + slide; }
            game(320, 12, 20, 308, 220); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 0, "Paper Mario's status bar, %d up: %d of 8 kept", -slide, d);
        }
        for (n = 0; n < 8; n++) { q[n] = bar[n]; if (n > 5) q[n].b = 53; }
        game(320, 12, 20, 308, 220); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 8, "a bar of one height: %d of 8 kept", d);
    }
    {   /* its pause menu: a panel almost as wide as the picture, in four pieces, with an item on it: all of it moves */
        static const struct tr menu[5] = { { 15, 36, 159, 113 }, { 159, 36, 304, 113 }, { 15, 113, 159, 190 }, { 159, 113, 304, 190 }, { 150, 137, 166, 153 } };
        for (n = 0; n < 5; n++) q[n] = menu[n];
        game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 0, "Paper Mario's pause menu: %d of 5 kept", d);
    }
    /* Road Rash 64's sky in five columns (the first row has no height), its text far below */
    for (n = 0; n < 20; n++) { static const int x[5] = { 76, 0, 316, 156, 236 }, y[5] = { 0, 0, 16, 80, 88 }; q[n].l = x[n / 4]; q[n].r = n / 4 == 1 ? 76 : x[n / 4] + 80; q[n].t = y[n % 4]; q[n].b = y[n % 4 + 1]; }
    for (; n < 30; n++) { q[n].l = 111 + (n - 20) * 7; q[n].r = q[n].l + 12; q[n].t = 201; q[n].b = 213; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 20, "Road Rash 64's sky: %d kept (want 20)", d);
    /* Shadows of the Empire's stars from the left (24 tiles) and the planet over them from the right (16); four buttons in a row */
    { static const double x[4] = { 0, 18, 146, 210 }, y[6] = { 0, 14, 46, 78, 110, 158 }, x2[5] = { 106, 170, 234, 298, 319 }, y2[5] = { 1, 65, 129, 193, 239 };
    for (n = 0; n < 15; n++) { q[n].l = x[n % 3]; q[n].r = x[n % 3 + 1]; q[n].t = y[n / 3]; q[n].b = y[n / 3 + 1]; }
    for (int i = 0; i < 16; i++, n++) { q[n].l = x2[i % 4]; q[n].r = x2[i % 4 + 1]; q[n].t = y2[i / 4]; q[n].b = y2[i / 4 + 1]; } }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == n, "two layers that make a picture: %d of %d kept", d, n);
    for (n = 0; n < 4; n++) { q[n].l = 20 + n * 72; q[n].r = q[n].l + 64; q[n].t = 196; q[n].b = 220; }
    game(320, 8, 8, 311, 231); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 0, "a row of buttons: %d kept", d);
    /* a band of small tiles from side to side, over a fifth of the height (behind Pokemon Snap's scores): background; a low one is not */
    { static struct tr z[400]; int m = 0;
      for (int y = 0; y < 9; y++) for (int x = 0; x < 40; x++, m++) z[m] = (struct tr){ x * 8, 86 + y * 8, x * 8 + 8, 94 + y * 8 };
      game(320, 0, 0, 320, 240); d = run(z, m, 1, 1024, 0x05000000u); CHECK(d == m, "a band of small tiles: %d of %d kept", d, m);
      game(320, 0, 0, 320, 240); d = run(z, 80, 1, 1024, 0x05000000u); CHECK(d == 0, "a low row of small tiles: %d of 80 kept", d); }
    /* a page of tiles between the game's own bars (Mischief Makers, 14 .. 302 of 320): background; without the bars a panel */
    { static struct tr z[54]; int m = 0; uint32_t f0, f1;
      for (int y = 0; y < 6; y++) for (int x = 0; x < 9; x++, m++) z[m] = (struct tr){ 14 + x * 32, 21 + y * 32, 46 + x * 32, 53 + y * 32 };
      game(320, 0, 0, 320, 240); d = run(z, m, 1, 1024, 0x05000000u); CHECK(d == 0, "tiles 14 .. 302 without bars: %d kept", d);
      game(320, 0, 0, 320, 240);
      mode(3); f0 = 0xf6000000u | (14 * 4) << 12 | 248 * 4; f1 = 4 * 4; wide2d_fill(&f0, &f1);
      f0 = 0xf6000000u | (320 * 4) << 12 | 248 * 4; f1 = (302 * 4) << 12 | 4 * 4; wide2d_fill(&f0, &f1); mode(0);
      d = run(z, m, 1, 1024, 0x05000000u); CHECK(d == m, "tiles between the bars: %d of %d kept", d, m); memset(g_w2s.bar, 0, sizeof(g_w2s.bar)); }
    /* a shade around a panel (Virtual Pool 64: 640 x 480): the pieces at its sides go on to the picture's; without the band above they are boxes */
    for (int band = 0; band < 2; band++) {
        uint32_t f0 = 0xf6000000u | 2560u << 12 | 280, f1 = 0, l0 = 0xf6000000u | 480u << 12 | 1640, l1 = 280, r0 = 0xf6000000u | 2560u << 12 | 1640, r1 = 2080u << 12 | 280;
        game(640, 0, 0, 640, 480);
        if (band) wide2d_fill(&f0, &f1);
        wide2d_fill(&l0, &l1); wide2d_fill(&r0, &r1);
        CHECK((l1 >> 12 & 0xfff) == (band ? 0u : 320u) && (l0 >> 12 & 0xfff) == 680 && (r1 >> 12 & 0xfff) == 1880 && (r0 >> 12 & 0xfff) == (band ? 2560u : 2240u), "a shade's sides, band %d: %u..%u %u..%u",
              band, l1 >> 12 & 0xfff, l0 >> 12 & 0xfff, r1 >> 12 & 0xfff, r0 >> 12 & 0xfff);
    }
    /* a panel at the side as high as the picture keeps its outer side, a wider one does not */
    game(320, 0, 0, 320, 240); ncap = 0; trect(0, 0, 92, 240, 0, 1024, 0, 0); CHECK(CL(0) == 0 && CR(0) == 109, "a side panel: %.2f .. %.2f", CL(0), CR(0));
    game(320, 0, 0, 320, 240); ncap = 0; trect(0, 0, 200, 240, 0, 1024, 0, 0); CHECK(CL(0) == 40 && CR(0) == 190, "a panel over half the picture: %.2f .. %.2f", CL(0), CR(0));
    /* Goemon's status bar over tiles that fill the picture's lower part, with N64_WIDE_BAR: the four pieces move with what is on them; off: they stay */
    for (int e = 0; e < 2; e++) {
        static const struct tr q[] = { { 16, 198, 80, 230 }, { 80, 198, 144, 230 }, { 144, 198, 240, 230 }, { 240, 198, 304, 230 }, { 58, 200, 66, 213 }, { 68, 200, 76, 213 } };
        int k;
        game(320, 16, 8, 304, 232);
        g_wide_bar = e;
        k = run(q, 6, 1, 1024, 0xe7000000u);
        CHECK(k == (e ? 0 : 4), "status bar, N64_WIDE_BAR=%d: %d pieces kept", e, k);
    }
    g_wide_bar = 0;
    /* Fighters Destiny's wall, with N64_WIDE_WALL: its tiles stay either way, the panels on it go with it, a line of text does not */
    for (int e = 0; e < 2; e++) {
        static const struct tr q[] = { { 0, 79, 64, 159 }, { 64, 79, 160, 159 }, { 160, 79, 224, 159 }, { 224, 79, 320, 159 }, { 0, 159, 64, 239 }, { 64, 159, 160, 239 },
            { 160, 159, 224, 239 }, { 224, 159, 320, 239 }, { 9, 98, 57, 141 }, { 120, 99, 184, 163 }, { 100, 170, 108, 186 } };
        int k;
        game(320, 0, 0, 320, 240);
        g_wide_wall = e;
        k = run(q, 11, 1, 1024, 0xe7000000u);
        CHECK(k == (e ? 10 : 8), "a wall, N64_WIDE_WALL=%d: %d pieces kept", e, k);
    }
    for (int e = 0; e < 2; e++) {                       /* its side pieces, a column of five tiles, after the lights; a row of letters after them */
        static const struct tr q[] = { { 304, 25, 319, 46 }, { 304, 46, 319, 67 }, { 304, 67, 319, 88 }, { 304, 88, 319, 109 }, { 304, 109, 319, 130 }, { 32, 22, 40, 30 }, { 40, 22, 48, 30 } };
        int k;
        game(320, 0, 0, 320, 240);
        g_wide_wall = e;
        k = run(q, 7, 1, 1024, 0xe7000000u);
        CHECK(k == (e ? 5 : 0), "a wall's column, N64_WIDE_WALL=%d: %d pieces kept", e, k);
    }
    for (int e = 0; e < 2; e++) {                       /* a panel's lower part, 28 high, under its upper; a mark beside it is an item */
        static const struct tr q[] = { { 0, 29, 160, 109 }, { 160, 29, 320, 109 }, { 0, 109, 160, 189 }, { 160, 109, 320, 189 }, { 25, 114, 57, 146 }, { 25, 146, 57, 174 }, { 70, 146, 90, 160 } };
        int k;
        game(320, 0, 0, 320, 240);
        g_wide_wall = e;
        k = run(q, 7, 1, 1024, 0xe7000000u);
        CHECK(k == (e ? 6 : 4), "a panel in two, N64_WIDE_WALL=%d: %d pieces kept", e, k);
    }
    g_wide_wall = 0;
    /* a low layer of tiles in two parts, either side of its image's seam, and one over it (Fighting Cup's title) */
    for (int e = 0; e < 2; e++) {
        struct tr q[40]; int n = 0, k;
        for (int y = 0; y < 2; y++) for (int x = 196; x < 319; x += 64) { q[n].l = x; q[n].r = x + 64 > 319 ? 319 : x + 64; q[n].t = 34 + 32 * y; q[n].b = 66 + 32 * y; n++; }
        for (int y = 0; y < 2; y++) for (int x = -60; x < 196; x += 64) { q[n].l = x < 0 ? 0 : x; q[n].r = x + 64; q[n].t = 34 + 32 * y; q[n].b = 66 + 32 * y; n++; }
        q[n].l = 60; q[n].t = 50; q[n].r = 92; q[n].b = 98; n++;
        game(320, 0, 0, 320, 240);
        g_wide_wall = e;
        k = run(q, n, 1, 1024, 0xe7000000u);
        CHECK(!e || k == n, "a layer in two parts, N64_WIDE_WALL=%d: %d of %d kept", e, k, n);
    }
    g_wide_wall = 0;
    /* N64_WIDE_INK: a letter goes out in pieces of whole columns, each with its own texels, none left out; a wide piece and a stack of tiles whole */
    for (int e = 0; e < 2; e++) {
        static const struct tr a[] = { { 58, 165, 65, 173 } }, b[] = { { 58, 165, 98, 173 } }, d[] = { { 58, 165, 66, 173 }, { 58, 173, 66, 181 } };
        int na, nb, nd;
        game(320, 0, 0, 320, 240);
        g_wide_ink = e;
        wide2d_pass(0, capture, 0xef000000u | 2u << 12, 0x4000);
        run(b, 1, 1, 1024, 0xe7000000u); nb = ncap;
        run(d, 2, 1, 1024, 0xe7000000u); nd = ncap;
        run(a, 1, 1, 1024, 0xe7000000u); na = ncap;
        CHECK((e ? na == 4 || na == 6 : na == 2) && nb == 2 && nd == 2, "letters by column, N64_WIDE_INK=%d: %d %d %d commands", e, na, nb, nd);
        for (int i = 0, k = 0; e && k < na / 2; k++)
            for (int x = (int)CL(2 * k); x < (int)CR(2 * k); x++, i++) {
                const int s0 = (int16_t)(cap[1][0] >> 16), sn = (int16_t)(cap[2 * k + 1][0] >> 16), want = (int)floor(160 + (58.5 + i - 160) * .75);
                CHECK(x == want && sn - s0 + 32 * (x - (int)CL(2 * k)) == 32 * i && i < 7, "column %d: at %d not %d, S %+d", i, x, want, sn - s0);
            }
    }
    {   /* At Native the three columns and the gap of a 3x5 font cannot share three pixels. */
        static struct wide2d_run q;
        int left = 0, right = 0, to[W2_GN];
        uint16_t v[W2_GN][16] = { { 0 } };
        q.n = q.np = 3;
        for (int j = 0; j < 3; j++)
            q.p[j] = (struct wide2d_piece){ 400 + j * 16, 80, 412 + j * 16, 100, j };
        q.i = 1;
        CHECK(wide2d_label(&q, 100, 20, 3, 5, 640, 0, &left), "a short label lost its spacing");
        q.i = 3;
        CHECK(wide2d_label(&q, 108, 20, 3, 5, 640, 0, &right) && right == left + 8, "short label changed its stride");
        q.p[0].b++;
        CHECK(!wide2d_label(&q, 108, 20, 3, 5, 640, 0, &right), "unlike cells grew");
        q.i = 0;
        CHECK(!wide2d_label(&q, 108, 20, 3, 5, 640, 0, &right), "a missing run grew");
        for (int j = 0; j < 7; j++) v[j][4] = 1;
        CHECK(wide2d_spaced(v, 16, 12, 100, 640, 0, 115, to) == 7 && to[0] == 0 && to[6] == 4,
              "a padded glyph filled the gap at its right");
        CHECK(wide2d_spaced(v, 8, 13, 100, 640, 0, 115, to) == 7 && to[6] == 4,
              "a proportional glyph filled the gap at its right");
        v[13][4] = 1;
        CHECK(!wide2d_spaced(v, 16, 12, 100, 640, 0, 115, to), "a wide sprite was treated as padded text");
    }
    /* with the letter's texels at hand: a thick stroke's two columns share a pixel, not a stroke and the gap beside it; a thin stroke keeps a pixel */
    for (int e = 0; e < 40; e++) {
        static const char *g[2][4] = { { "11111.", "11.11.", "11.11.", "11.11." }, { "1.1.1.", "1.1.1.", "1.1.1.", "1.1.1." } };
        uint16_t v[W2_GN][16]; int at[24], to[24], lost, x = 40 + e, n = 6, m = 0;
        for (int i = 0; i < n; i++) { at[i] = (int)floor(160 + (x + i + .5 - 160) * .75); m = at[i] - at[0] + 1; }
        for (int i = n - 1; i >= 0; i--) at[i] -= at[0];
        for (int f = 0; f < 2; f++) {
            for (int i = 0; i < n; i++) for (int y = 0; y < 4; y++) v[i][y] = g[f][y][i] == '1' ? 0x1ff : 0;
            lost = wide2d_share(v, n, 4, m, at, to);
            for (int i = 1; i < n; i++) CHECK(to[i] - to[i - 1] == 0 || to[i] - to[i - 1] == 1, "letter %d at %d: column %d", f, x, i);
            CHECK(to[0] == 0 && to[n - 1] == m - 1 && (f || lost < 32), "letter %d at %d: %d pixels, lost %d", f, x, m, lost);
        }
    }
    /* N64_WIDE_INK unset (2): only letters with strokes one pixel wide; and letters of two triangles, the texture upright or turned a quarter (Super Mario 64) */
    for (int e = 0; e < 800; e++) {
        const int turned = e & 1, thick = e >> 1 & 1, sm = turned && e >= 400, x = 40 + e % 400 / 4, nx = 8, ny = turned ? 16 : 8;
        struct wide2d_src src = { 0, 0, 0, 0, tex_rd, 0, 0, 0, 0, 0, { 0 } };
        const int cx = 640, sq = 3;                     /* (squeezed to 3/4 about 160) */
        struct wide2d_lv q[4];
        int got[8] = { 0 }, rc, tw = turned ? 16 : 8;
        game(320, 0, 0, 320, 240);
        memset(tex, 0, sizeof(tex));
        for (int c = 0; c < nx; c++) for (int y = 0; y < ny; y++)      /* the letter's column c, row y: strokes at 1 and 4 (thick: 1 2 and 5 6) */
            if (thick ? c == 1 || c == 2 || c == 5 || c == 6 : c == 1 || c == 4) tex[turned ? (sm ? (nx - c) % nx : nx - 1 - c) * tw + y : y * tw + c] = 0xff;
        g_w2s.td[0][0] = 0xf5000000u | 4u << 21 | 1u << 19 | (unsigned)(tw / 8) << 9; g_w2s.td[0][1] = sm ? 3u << 14 | 4u << 4 : 0; g_w2s.tz[0] = 0;
        g_w2s.ld[0] = 0xf3000000u; g_w2s.ld[1] = (unsigned)(nx * ny - 1) << 12 | 0x400; g_w2s.ld[2] = 0xfd000000u | 4u << 21 | 1u << 19; g_w2s.ld[3] = 0; g_w2s.ld[4] = g_w2s.td[0][0];
        g_wide_ink = 2;
        wide2d_pass(0, capture, 0xfcffffffu, 0xfffcf279u);
        wide2d_pass(0, capture, 0xef000000u | (sm ? 2u << 12 | 1u << 19 : 0), 0x4000);     /* sm: Super Mario 64's own numbers: 15 rows on 16 pixels, filtered, the first column from a wrap */
        g_sq2d = 1; g_w2s.bk = g_wide_k; g_w2s.vp_tx = cx;
        for (int i = 0; i < 4; i++) {
            const int r = i == 1 || i == 2, b = i >= 2, px = x + r * nx, py = 100 + b * ny;
            q[i].x = cx + (px * 4 - cx) * sq / 4; q[i].y = py * 4;
            q[i].s = sm ? (b ? 0 : 479) : turned ? (b ? 511 : 0) : r ? 255 : 0; q[i].t = turned ? (r ? 0 : 255) : b ? 255 : 0;
        }
        ncap = 0;
        rc = wide2d_letter(0, capture, q, 0, &src);
        CHECK(rc == !thick, "letter of triangles at %d, turned %d thick %d: %d", x, turned, thick, rc);
        for (int i = 0; rc == 1 && i + 1 < ncap; i++) {
            if (cap[i][0] >> 24 != (turned ? 0xe5 : 0xe4)) continue;
            for (int p = (int)CL(i); p < (int)CR(i); p++) {
                const int s0 = (int16_t)(cap[i + 1][0] >> 16), t0 = (int16_t)cap[i + 1][0], ds = (int16_t)(cap[i + 1][1] >> 16), dt = (int16_t)cap[i + 1][1], d = p - (int)CL(i);
                const int col = sm ? (nx - ((t0 + d * dt / 32 + 16) >> 5)) % nx : turned ? nx - 1 - ((t0 + d * dt / 32) >> 5) : (s0 + d * ds / 32) >> 5;
                CHECK((turned ? ds : dt) == (sm ? -958 : 1024) && col >= 0 && col < nx, "steps %d %d, column %d", ds, dt, col);
                CHECK(p >= (int)floor(160 + (x - 160) * .75) && p <= (int)floor(160 + (x + nx - 160) * .75), "column %d at %d", col, p);
                if (col >= 0 && col < nx) got[col]++;
            }
            i++;
        }
        for (int c = 0; rc == 1 && c < nx; c++) CHECK(got[c] == 1, "letter at %d, turned %d: column %d drawn %d times", x, turned, c, got[c]);
        CHECK(!rc || (cap[ncap - 1][0] == om_h_eff() && cap[0][0] == 0xe7000000u && !(cap[1][0] & 1u << 19) && (cap[1][0] >> 12 & 3) == (sm ? 2 : 0)), "the othermode around it: %08x", cap[ncap - 1][0]);
        g_sq2d = 0;
        if (!turned) {                                  /* the same letter as a texture rectangle */
            ncap = 0;
            wide2d_rect(0, capture, W0(0xe4, x + nx, 100 + ny), W1(x, 100), 0, 1024u << 16 | 1024, g_omh, g_oml, &src);
            CHECK(thick ? ncap == 4 || ncap == 6 || ncap == 2 : 1, "thick letter: %d commands", ncap);
            CHECK(g_w2.rect_ink > 0 || thick, "a thin letter of a rectangle is not drawn by column");
        }
    }
    /* an S, whose strokes all slant, goes out by column too; a dash only in a line of such letters */
    for (int e = 0; e < 4; e++) {                       /* 0: a dash alone, 1: an S, 2: the dash after it, 3: the dash a line lower */
        static const char *const S_[8] = { "...##...", "..#..#..", "..#.....", "...#....", "....#...", ".....#..", "..#..#..", "...##..." };
        struct wide2d_src src = { 0, 0, 0, 0, tex_rd, 0, 0, 0, 0, 0, { 0 } };
        struct wide2d_lv q[4];
        int rc;
        if (!e) game(320, 0, 0, 320, 240);
        memset(tex, 0, sizeof(tex));
        for (int c = 0; c < 8; c++) for (int y = 0; y < 8; y++) if (e == 1 ? S_[y][c] == '#' : (y == 3 || y == 4) && c > 1 && c < 6) tex[y * 8 + c] = 0xff;
        g_w2s.td[0][0] = 0xf5000000u | 4u << 21 | 1u << 19 | 1u << 9; g_w2s.td[0][1] = 0; g_w2s.tz[0] = 0;
        g_w2s.ld[0] = 0xf3000000u; g_w2s.ld[1] = 63u << 12 | 0x400; g_w2s.ld[2] = 0xfd000000u | 4u << 21 | 1u << 19; g_w2s.ld[3] = 0; g_w2s.ld[4] = g_w2s.td[0][0];
        g_wide_ink = 2;
        wide2d_pass(0, capture, 0xfcffffffu, 0xfffcf279u);
        wide2d_pass(0, capture, 0xef000000u, 0x4000);
        g_sq2d = 1; g_w2s.bk = g_wide_k; g_w2s.vp_tx = 640;
        for (int i = 0; i < 4; i++) {
            const int r = i == 1 || i == 2, b = i >= 2, px = 40 + e * 8 + r * 8, py = (e == 3 ? 120 : 100) + b * 8;
            q[i].x = 640 + (px * 4 - 640) * 3 / 4; q[i].y = py * 4; q[i].s = r ? 255 : 0; q[i].t = b ? 255 : 0;
        }
        rc = wide2d_letter(0, capture, q, 0, &src);
        CHECK(rc == (e == 1 || e == 2), "an S and a dash, %d: %d", e, rc);
        g_sq2d = 0;
    }
    g_wide_ink = 0;
    /* a point-sampled letter made filtered, one texel a pixel: its texels start on whole ones, by column too, so none of the next row or column is mixed in */
    for (int e = 0; e < 8; e++) {
        const uint32_t st = (e & 1 ? 24u : 0u) << 16 | (uint16_t)(e & 2 ? 24 : -8);
        int rows = 0, old;
        game(320, 0, 0, 320, 240);
        g_test_up = 1;
        g_wide_ink = e >> 2;
        old = (int)g_w2.rect_ink;
        wide2d_pass(0, capture, 0xef000000u, 0x4000);
        ncap = 0;
        trect(58, 165, 65, 173, st, 1024, 0, 0);
        for (int i = 0; i + 1 < ncap; i++)
            if (cap[i][0] >> 24 == 0xe4) {
                const int s = (int16_t)(cap[i + 1][0] >> 16), t = (int16_t)cap[i + 1][0];
                CHECK(t == (e & 2 ? 0 : -32), "a letter's rows, %d: T %d", e, t);
                CHECK(!g_wide_ink || !(s & 31), "a letter's columns, %d: S %d", e, s);
                rows++;
            }
        CHECK(rows > 0 && ((int)g_w2.rect_ink > old) == (e >> 2), "a letter's rows, %d: %d pieces, by column %d", e, rows, (int)g_w2.rect_ink - old);
        g_test_up = 0;
    }
    g_wide_ink = 0;
    /* Snowboard Kids 2's title: a logo of tiles from side to side, by a task without a camera on the world the task before it drew; without that world, or with the picture cleared first (Fighters Destiny's title), it is a band like others */
    for (int e = 0; e < 3; e++) {
        struct tr q[30];
        int k;
        for (int i = 0; i < 30; i++) { q[i].l = i % 10 * 32; q[i].t = 16 + i / 10 * 32; q[i].r = i % 10 == 9 ? 318 : q[i].l + 32; q[i].b = q[i].t + 32; }
        game(320, 8, 8, 311, 231);
        g_wide2d_cur = e > 0;
        wide2d_task_begin();
        cimg(320); scissor(8, 8, 311, 231); mode(0);
        g_w2s.world = e ? g_w2s.ca : 0;
        if (e == 2) { mode(3); fillrect(0, 0, 319, 239); mode(0); }
        k = run(q, 30, 1, 1024, 0xe7000000u);
        CHECK(k == (e == 1 ? 0 : 30), "a logo, a world under it %d: %d tiles kept", e, k);
    }
    /* Pokemon Snap's film counter, with N64_WIDE_EDGE: the strip and its digits move on to the side, the Z icon does not; off: as ever */
    { static const double f[7][4] = { { 268, 189, 296, 217 }, { 257, 22, 301, 40 }, { 301, 22, 320, 40 }, { 257, 40, 301, 42 }, { 301, 40, 320, 42 }, { 286, 24, 294, 40 }, { 278, 24, 286, 40 } };
    static const double wl[7] = { 241, 273, 306, 273, 306, 295, 289 }, wr[7] = { 262, 306, 320, 306, 320, 301, 295 };
    for (int e = 0; e < 2; e++) {
        g_wide_edge = e;
        for (n = 0; n < 7; n++) { q[n].l = f[n][0]; q[n].t = f[n][1]; q[n].r = f[n][2]; q[n].b = f[n][3]; }
        game(320, 0, 0, 320, 240); run(q, n, 1, 1024, 0x05000000u);
        for (int i = 0; i < 7; i++) {
            double o = e || !i ? 0 : 40;
            CHECK(sent[i][0] == wl[i] - o && sent[i][1] == wr[i] - o, "film counter, edge %d, piece %d: %.2f..%.2f (want %.2f..%.2f)", e, i, sent[i][0], sent[i][1], wl[i] - o, wr[i] - o);
        }
    }
    g_wide_edge = 0; }
    /* an effect put together in a corner of the depth image stays as it is there, and moves when it is drawn into the picture */
    game(384, 0, 0, 384, 224); wide2d_pass(0, capture, 0xfe000000u, 0x400);
    wide2d_pass(0, capture, 0xff100000u | 383u, 0x400); ncap = 0; scissor(0, 0, 58, 49);
    CHECK(ncap == 1 && SL(0) == 0 && SR(0) == 58, "the scratch corner's scissor: %g..%g", SL(0), SR(0));
    ncap = 0; trect(0, 0, 58, 49, 0, 1024, 0, 1); CHECK(CL(0) == 0 && CR(0) == 58, "a rectangle in it: %g..%g", CL(0), CR(0));
    cimg(384); scissor(0, 0, 384, 224); ncap = 0; trect(32, 74, 88, 91, 0, 1024, 0, 1); CHECK(CL(0) == 72 && CR(0) == 114, "drawn from there: %g..%g", CL(0), CR(0));
    wide2d_pass(0, capture, 0xff100000u | 383u, 0x400); mode(3); ncap = 0; fillrect(0, 0, 57, 48); CHECK(CL(0) == 0 && CR(0) == 57, "the corner's clear: %g..%g", CL(0), CR(0));
    /* one mixed with the picture under it (Mario Tennis's ball on fire): narrower in the corner already, and the picture's piece from where it is drawn */
    { const uint32_t P = 0x200000;
    game(384, 0, 0, 384, 224); wide2d_pass(0, capture, 0xff10017fu, P); scissor(0, 0, 384, 224); wide2d_commit(); wide2d_pass(0, capture, 0xfe000000u, 0x400);
    for (int own = 0; own < 2; own++) {
        wide2d_pass(0, capture, 0xff10017fu, 0x400); scissor(0, 0, 58, 49);
        ndl = 2; put(0xe1000000u, 0); put(0xf1000000u, 0x023402aau); put(0xdb060004u, 0x80000000u | P); put(0xff10017fu, 0x01000000u); put(0xfd10017fu, 0x400); put(0xf4000000u, 0x070e4040u);
        put(0xfd10017fu, own ? 0x01000000u : 0x300000u); put(0xf4078128u, 0x0615c168u); put(W0(0xe4, 87, 91), W1(30, 74)); put(0xdf000000u, 0);
        ncap = 0; trect(0, 0, 58, 49, 0, 0x234, 24, 1);
        CHECK(CL(0) == 0 && CR(0) == (own ? 44 : 58) && (cap[1][1] >> 16) == (own ? 0x2f0u : 0x234u), "own %d: the effect in the corner %g..%g step %x", own, CL(0), CR(0), cap[1][1] >> 16);
        wide2d_pass(0, capture, 0xff10017fu, P); scissor(0, 0, 384, 224);
        wide2d_pass(0, capture, 0xfd10017fu, 0x400); ncap = 0; wide2d_pass(0, capture, 0xf4000000u, 0x070e4040u);
        CHECK((cap[0][0] >> 12 & 0xfff) == 0 && (cap[0][1] >> 12 & 0xfff) == (own ? 43 * 4 : 57 * 4), "own %d: the corner loaded to %u", own, cap[0][1] >> 14 & 0x3ff);
        wide2d_pass(0, capture, 0xfd10017fu, P); ncap = 0; wide2d_pass(0, capture, 0xf4078128u, 0x0615c168u);
        CHECK((cap[0][0] >> 14 & 0x3ff) == (own ? 71 : 30) && (cap[0][1] >> 14 & 0x3ff) == (own ? 114 : 87) && (cap[0][0] & 0xfff) == 0x128, "own %d: the picture's piece %u..%u", own, cap[0][0] >> 14 & 0x3ff, cap[0][1] >> 14 & 0x3ff);
        if (own) { ncap = 0; trect(30, 74, 87, 91, 0, 1024, 0, 1); CHECK(CL(0) == 71 && CR(0) == 114 && cap[1][1] >> 16 == 1024, "drawn back: %g..%g step %u", CL(0), CR(0), cap[1][1] >> 16); }
    }
    wide2d_task_begin(); CHECK(!g_w2s.fx, "an effect of the last task"); }
    /* a room looked for past the picture's sides: a left side below 0 (12 bits), a right side past the image */
    {
        const int t[4] = { g_w2s.vp_sx, g_w2s.vp_tx, g_w2s.vp_sy, g_w2s.vp_ty };
        #define ROOM(l, r) wide2d_pass(0, capture, 0xed000000u | ((uint32_t)((l) * 4) & 0xfff) << 12 | 40, ((uint32_t)((r) * 4) & 0xfff) << 12 | 916)
        game(320, 10, 10, 309, 229); g_w2s.vp_sx = 600; g_w2s.vp_tx = 640; g_w2s.vp_sy = 440; g_w2s.vp_ty = 480;
        ncap = 0; ROOM(-40, 360); CHECK(ncap == 1 && SL(0) == 10 && SR(0) == 309, "the room one is in: %g..%g", SL(0), SR(0));
        ncap = 0; ROOM(-14, 26); CHECK(ncap == 1 && SL(0) == 29 && SR(0) == 60, "a room at the left: %g..%g", SL(0), SR(0));
        ncap = 0; ROOM(-38, 2); CHECK(ncap == 1 && SL(0) == 11 && SR(0) == 42, "a room only in the wide part at the left: %g..%g", SL(0), SR(0));
        ncap = 0; ROOM(273, 334); CHECK(ncap == 1 && SL(0) == 244 && SR(0) == 291, "a room at the right: %g..%g", SL(0), SR(0));
        ncap = 0; ROOM(330, 356); CHECK(ncap == 1 && SL(0) == 287 && SR(0) == 307, "a room only in the wide part at the right: %g..%g", SL(0), SR(0));
        ncap = 0; ROOM(10, 309); CHECK(ncap == 1 && SL(0) == 10 && SR(0) == 309, "the picture's own: %g..%g", SL(0), SR(0));
        ncap = 0; ROOM(900, 100); CHECK(ncap == 1 && SL(0) == 900 && SR(0) == 100, "one that cuts everything: %g..%g", SL(0), SR(0));
        { const int32_t k = g_wide_k; g_wide_k = 0; ncap = 0; ROOM(-14, 26); CHECK(ncap == 1 && SL(0) == 10 && SR(0) == 26, "a room at the left of a 4:3 picture: %g..%g", SL(0), SR(0)); g_wide_k = k; }
        #undef ROOM
        /* (the same in a picture drawn at 4:3, where nothing else is changed) */
        #define PLAIN(l, r) (a = 0xed000000u | ((uint32_t)((l) * 4) & 0xfff) << 12 | 40, b = ((uint32_t)((r) * 4) & 0xfff) << 12 | 916, wide2d_plain(&a, &b), a >> 14 & 0x3ff)
        { uint32_t a = 0xff10013fu, b = 0x200000, l; wide2d_plain(&a, &b); CHECK(a == 0xff10013fu && b == 0x200000 && g_w2s.cw == 320, "an image set");
          l = PLAIN(-40, 360); CHECK(l == 10 && b >> 14 == 310 && (a & 0xfff) == 40 && (b & 0xfff) == 916, "4:3, the room one is in: %u..%u", l, b >> 14);
          l = PLAIN(-14, 26); CHECK(l == 10 && b >> 14 == 26, "4:3, a room at the left: %u..%u", l, b >> 14);
          l = PLAIN(135, 226); CHECK(l == 135 && b >> 14 == 226, "4:3, a door: %u..%u", l, b >> 14);
          l = PLAIN(0, 320); CHECK(l == 0 && b >> 14 == 320, "4:3, the whole image: %u..%u", l, b >> 14);
          wide2d_plain_view(320, 480, 320, 480); l = PLAIN(-10, 330); CHECK(l == 0 && b >> 14 == 160, "4:3, a player's half: %u..%u", l, b >> 14);
          wide2d_plain_view(640, 480, 640, 480); l = PLAIN(-10, 330); CHECK(l == 0 && b >> 14 == 320, "4:3, the whole view after it: %u..%u", l, b >> 14); }
        #undef PLAIN
        g_w2s.vp_sx = t[0]; g_w2s.vp_tx = t[1]; g_w2s.vp_sy = t[2]; g_w2s.vp_ty = t[3];
    }
    /* a map's box at one side: its top line, as wide as its scissor, moves with it */
    game(320, 0, 0, 320, 240); scissor(39, 159, 105, 221); mode(3); ncap = 0; fillrect(40, 159, 103, 159);
    CHECK(ncap == 1 && (cap[0][1] >> 14 & 0x3ff) == 70 && (cap[0][0] >> 14 & 0x3ff) == 117, "a box's top line under its own scissor: %u..%u", cap[0][1] >> 14 & 0x3ff, cap[0][0] >> 14 & 0x3ff);
    /* point sampled and drawn larger both ways it stays point sampled at 1x; at one texel a pixel, or bilinear already, it is as ever */
    for (int e = 0; e < 3; e++) {
        const uint32_t step = e == 1 ? 1024 : 512, omh = e == 2 ? 2u << 12 : 0;
        game(320, 0, 0, 320, 240); wide2d_pass(0, capture, 0xef000000u | omh, 0x00504240u); ncap = 0;
        const unsigned was = (unsigned)g_w2.rect_relin;
        CHECK(!wide2d_rect(0, capture, W0(0xe4, 118, 134), W1(70, 86), 0, step << 16 | step, 0, 0, 0) && ncap, "a larger sprite: emit failed");
        CHECK(g_w2.rect_relin - was == (e == 1), "a larger sprite, %d: made bilinear %u", e, (unsigned)(g_w2.rect_relin - was));
        CHECK(g_w2.rect_sq, "a larger sprite, %d: not squeezed", e);
    }
    /* THPS3's name bar, past the picture's right side: with N64_WIDE_EDGE=2 the bar, its outline and its letters move on together; else as ever. A wider one stays */
    { static const double f[5][4] = { { 133, 188, 320, 214 }, { 132, 187, 321, 189 }, { 132, 187, 134, 215 }, { 319, 187, 321, 215 }, { 142.5, 195, 153.25, 211.75 } };
    double at[3][5];
    for (int e = 0; e < 3; e++) {
        g_wide_edge = e;
        for (n = 0; n < 5; n++) { q[n].l = f[n][0]; q[n].t = f[n][1]; q[n].r = f[n][2]; q[n].b = f[n][3]; }
        game(320, 8, 8, 311, 231); run(q, n, 1, 1024, 0x05000000u);
        for (int i = 0; i < 5; i++) at[e][i] = sent[i][0];
        CHECK(e < 2 ? sent[0][1] < 285 : sent[0][1] >= 311, "name bar, edge %d: ends at %.2f", e, sent[0][1]);
    }
    for (int i = 0; i < 5; i++) CHECK(at[1][i] == at[0][i] && fabs(at[2][i] - at[0][i] - (at[2][0] - at[0][0])) < 0.01, "name bar, piece %d: %.2f %.2f %.2f", i, at[0][i], at[1][i], at[2][i]);
    q[0].l = 90; q[0].r = 320; q[0].t = 188; q[0].b = 214; game(320, 8, 8, 311, 231); run(q, 1, 1, 1024, 0x05000000u);
    CHECK(sent[0][1] < 285, "a bar over two thirds wide moved: %.2f", sent[0][1]); }
    g_wide_edge = 0;
    /* a squeezed rectangle starts at a whole pixel, and that pixel reads the rectangle's own first texels, never one before them */
    for (int64_t l = 400; l < 404; l++)
        for (int wd = 4; wd <= 64; wd += 4) {
            int64_t nd = 1024 * 4 / 3, nl = l, nr = l + wd * 3 / 4;
            uint32_t h = wide2d_whole_px(0, &nl, nr, nd, 0);
            double s0 = (int16_t)(h >> 16) / 32.0, want = (nl - l) / 4.0 * 4 / 3;
            if (((l + 3) & ~3) >= nr) CHECK(nl == l && !h, "a rectangle inside one pixel moved");
            else CHECK(!(nl & 3) && nl >= l && nl < l + 4 && s0 >= 0 && fabs(s0 - want) < 0.05, "start %d, %d wide: at %d, S %.3f (want %.3f)", (int)l, wd, (int)nl, s0, want);
            nl = l; h = wide2d_whole_px(0, &nl, nr, nd, (int64_t)wd * 1024);
            CHECK((int16_t)(h >> 16) >= 0 && (int16_t)(h >> 16) / 32.0 <= want + 0.05, "bilinear start %d, %d wide: S %.3f", (int)l, wd, (int16_t)(h >> 16) / 32.0);
        }
    /* upscaled: every texel of a point sampled rectangle is drawn, none from beside it, and neighbours leave no gap */
    for (int u = 2; u <= 9; u++)
        for (int64_t l = 400; l < 432; l++)
            for (int wd = 4; wd <= 64; wd++) {
                int64_t nl = 640 + (((l - 640) * 49152) >> 16), nr = 640 + (((l + wd * 4 - 640) * 49152) >> 16), s0 = nl, q = wide2d_unit(u == 8 ? 4 : u), e = (nr + q - 1) / q * q;
                if ((s0 + q - 1) / q * q >= nr) continue;        /* (all of it in one pixel) */
                int64_t nd = 1365; uint32_t h = wide2d_fine_px(0, &nl, nr, &nd, (int64_t)wd * 4096, u == 8 ? 4 : u), seen[2] = { 0, 0 };
                CHECK(nl == (s0 + q - 1) / q * q, "fine start");
                CHECK((e - nl) * u % 4 == 0 && nl * u % 4 == 0, "%dx: from %d to %d: not whole pixels", u, (int)nl, (int)e);
                for (int x = 0; x < (e - nl) * u / 4; x++) {
                    int t = (int)floor((int16_t)(h >> 16) / 32.0 + (x + .5) / u * nd / 1024);
                    CHECK(t >= 0 && t < wd, "%dx, start %d, %d wide: texel %d", u, (int)l, wd, t);
                    if (t >= 0 && t < 64) seen[t >> 5] |= 1u << (t & 31);
                }
                for (int t = 0; t < wd; t++) CHECK(seen[t >> 5] >> (t & 31) & 1, "%dx, start %d, %d wide: texel %d not drawn", u, (int)l, wd, t);
            }
    /* upscaled, down: the last row shows the texel row the last N64 row shows (a T a quarter of a texel up), the first none above its own */
    for (int z = 2; z <= 10; z++)
        for (int yl = 764; yl < 768; yl++)
            for (int h = 8; h <= 96; h += 4)
                for (int t0 = -16; t0 <= 16; t0 += 4) {
                    g_test_up = z > 8 ? z - 7 : z; g_test_down = z > 8 ? z - 6 : 0;
                    const int u = (int)joey64_rdp_upscaling_down(), yh = yl + h, y0 = yl >> 2, n = (yh * u + 3) / 4 - y0 * u, first = (yl * u + 3) / 4 - y0 * u;
                    const int t = (int16_t)wide2d_fine_t((uint16_t)t0, yl, yh, 1024), own = (int)floor((t0 + ((yh - 1) / 4 - y0) * 32) / 32.0);
                    const int last = (int)floor(t / 32.0 + (n - .5) / u), was = (int)floor(t0 / 32.0 + (n - .5) / u);
                    CHECK(t == t0 || last == own, "%dx, y %d, %d high, T %d: last row %d (want %d)", u, yl, h, t0, last, own);
                    CHECK(yl != 765 || was - own != 1 || t0 != -8 || last == own, "%dx, y %d, %d high, T %d: a row past the last", u, yl, h, t0);
                    CHECK(t == t0 || floor(t / 32.0 + (first + .5) / u) >= floor(t0 / 32.0), "%dx, y %d, %d high, T %d: a row before the first", u, yl, h, t0);
                }
    /* the same for an image stored upside down: each upscaled row shows the texel row its N64 row does, and none past the image */
    for (int z = 2; z <= 10; z++)
        for (int h = 1; h <= 16; h++) {
            g_test_up = z > 8 ? z - 7 : z; g_test_down = z > 8 ? z - 6 : 0;
            const int u = (int)joey64_rdp_upscaling_down(), t = (int16_t)wide2d_fine_t((uint16_t)((h - 1) * 32), 400, 400 + h * 4, -1024);
            for (int k = 0; k < h * u; k++) {
                const int row = (int)floor(t / 32.0 - (k + .5) / u);
                CHECK(row == h - 1 - k / u, "%dx, upside down, %d high: row %d shows %d (want %d)", u, h, k, row, h - 1 - k / u);
            }
        }
    /* filtered and smaller than its texels: the first and last upscaled pixels read what the first and last N64 pixels do at 4:3 */
    for (int z = 2; z <= 10; z++)
        for (int64_t l = 400; l < 404; l++)
            for (int wd = 8; wd <= 64; wd += 4) {
                g_test_up = z > 8 ? z - 7 : z; g_test_down = z > 8 ? z - 6 : 0;
                const int u = (int)g_test_up, v = (int)joey64_rdp_upscaling_down(), q = wide2d_unit(wide2d_up()); const int64_t range = (int64_t)(wd - 1) * 1536;
                int64_t nl = l, nr = l + wd * 3, nd = 2048; int dt = 1536; const uint32_t h = wide2d_small_px(0, &nl, nr, &nd, &dt, range, wd * 4);
                const int n = (int)(((nr + q - 1) / q * q - nl) * u / 4), m = wd * v; const double c = (u - 1) / 2.0 / u, cv = (v - 1) / 2.0 / v;
                const double s0 = (int16_t)(h >> 16) / 32.0 - nd / 1024.0 * c, s1 = s0 + (n - 1) * nd / 1024.0 / u, e0 = (int16_t)h / 32.0 - dt / 1024.0 * cv, e1 = e0 + (m - 1) * dt / 1024.0 / v;
                CHECK(fabs(s0) < 0.07 && fabs(s1 - range / 1024.0) < 0.2, "%dx, start %d, %d wide: S %.3f to %.3f (want 0 to %.3f)", u, (int)l, wd, s0, s1, range / 1024.0);
                CHECK(fabs(e0) < 0.07 && fabs(e1 - range / 1024.0) < 0.2, "%d by %d, %d high: T %.3f to %.3f (want 0 to %.3f)", u, v, wd, e0, e1, range / 1024.0);
            }
    g_test_up = g_test_down = 0;
    /* its fade: a 3D rectangle that fills the 4:3 picture to its sides; a smaller one, a turned one and one of a skybox's size are scenery */
    { struct f3d_mtx p, m = { { { 0 } } }, mp0;
    static const double z[4] = { 1.0, 0.9, 1.0, 1.4 };
    persp(&p, 45, 4 / 3.f, 8, 1000, 1);
    for (int r = 0; r < 4; r++) m.i[r][r] = 1;
    m.i[3][2] = -290;
    f3d_mtx_mul_scalar(&m, &p, &mp0);
    for (int i = 0; i < 4; i++) {
        double h = 290 * tan(22.5 * M_PI / 180) * z[i], w = h * 4 / 3, v[4][3];
        struct f3d_mtx mp = mp0;
        for (int j = 0; j < 4; j++) { v[j][0] = j == 0 || j == 3 ? -w : w; v[j][1] = j < 2 ? -h : h; v[j][2] = i == 2 && j < 2 ? 30 : 0; }
        game(320, 0, 0, 320, 240); wide_squeeze_x(&mp, g_wide_k); g_w2s.vp_sx = 640; g_w2s.vp_tx = 640; g_ortho_pending = 2;
        d = wide2d_pending(4) && wide2d_batch(&mp, v, 4, 0);
        CHECK(d == (i == 0), "3D rectangle %d: taken for a cover: %d", i, d);
        if (d) { wide_squeeze_x(&mp, g_w2s.bk); for (int r = 0; r < 4; r++) CHECK(abs(wide_mtx_get(&mp, r, 0) - wide_mtx_get(&mp0, r, 0)) <= 2, "the squeeze taken back, row %d", r); }
        CHECK(g_ortho_pending == (i == 0 ? 4 : i == 2 ? 0 : 3), "3D rectangle %d: pending %d after it", i, g_ortho_pending);
        /* the next piece, smaller and facing the camera too, gets the squeeze again after a cover */
        if (i == 0) {
            for (int j = 0; j < 4; j++) { v[j][0] *= .3; v[j][1] *= .3; }
            d = wide2d_pending(4) && wide2d_batch(&mp, v, 4, 0);
            CHECK(d && g_w2s.bk == g_wide_k && g_ortho_pending == 3, "a piece after a cover not squeezed again");
            wide_squeeze_x(&mp, g_w2s.bk);
            for (int j = 0; j < 4; j++) v[j][0] /= .3;
            d = wide2d_pending(4) && wide2d_batch(&mp, v, 4, 0);    /* a band: low, from side to side */
            CHECK(d && g_ortho_pending == 4, "a band placed in the scene not left full");
        }
    }
    /* Perfect Dark's blurred picture behind its menus, three quads each a few pixels off, past the bottom of the 220 lines; its menu's own quad */
    for (int i = 0; i < 4; i++) {
        static const int o[4][4] = { { 0, 0, 3240, 2450 }, { -30, -30, 3210, 2420 }, { 30, 30, 3270, 2480 }, { 400, 950, 2800, 1460 } };
        struct f3d_mtx pp = { { { 0 } } }, mm = { { { 0 } } }, mp;
        double v[4][3];
        pp.f[0][0] = 4096; pp.f[1][1] = 5958; pp.i[2][2] = pp.i[2][3] = -1; pp.i[3][2] = -20;
        mm.f[0][0] = 6554; mm.i[1][1] = -1; mm.f[1][1] = 58982; mm.i[2][2] = 1; mm.i[3][0] = -160; mm.i[3][1] = 110; mm.i[3][3] = 1;
        f3d_mtx_mul_scalar(&mm, &pp, &mp);
        for (int j = 0; j < 4; j++) { v[j][0] = o[i][j == 0 || j == 3 ? 0 : 2]; v[j][1] = o[i][j < 2 ? 1 : 3]; v[j][2] = -10; }
        game(320, 0, 0, 320, 220); wide_squeeze_x(&mp, g_wide_k); g_w2s.vp_sx = 640; g_w2s.vp_tx = 640; g_ortho_pending = 2;
        d = wide2d_pending(4) && wide2d_batch(&mp, v, 4, 0);
        CHECK(d == (i < 3), "Perfect Dark's backdrop, quad %d: %d", i, d);
    }
    /* Mario Party's rules page, the mist in front of the players: two see-through pictures with a depth test, off the bottom (they stay full). Then: off centre, solid, not off
     * the bottom, narrower, and as wide but off the top and the bottom (a scene's own wall) */
    for (int i = 0; i < 7; i++) {
        static const struct { double s, y, z, h, dx; uint32_t om; int want; } o[7] = { { 2.2, -218.138, -2130, 100, 0, 0x504a50, 1 }, { 2.1, -234.761, -1943, 49, 0, 0x504a50, 1 },
            { 2.2, -218.138, -2130, 100, 3, 0x504a50, 0 }, { 2.2, -218.138, -2130, 100, 0, 0x552078, 0 }, { 2.2, -100, -2130, 100, 0, 0x504a50, 0 },
            { 1.9, -218.138, -2130, 100, 0, 0x504a50, 0 }, { 2.2, -218.138, -2130, 300, 0, 0x504a50, 0 } };
        const double A[3] = { 8.573, 11.43, -1.02 }, k = 0.75;
        struct f3d_mtx pp = { { { 0 } } }, mm = { { { 0 } } }, mp;
        double v[4][3];
        #define SETM(m, r, c, x) do { const int32_t q_ = (int32_t)lrint((x) * 65536); (m).i[r][c] = (int16_t)(q_ >> 16); (m).f[r][c] = (uint16_t)q_; } while (0)
        SETM(pp, 0, 0, A[0]); SETM(pp, 1, 1, A[1]); SETM(pp, 2, 2, A[2]); SETM(pp, 2, 3, -1); SETM(pp, 3, 2, -161.616);
        SETM(mm, 0, 0, o[i].s); SETM(mm, 1, 1, o[i].s); SETM(mm, 2, 2, o[i].s); SETM(mm, 3, 0, o[i].dx); SETM(mm, 3, 1, o[i].y); SETM(mm, 3, 2, o[i].z); SETM(mm, 3, 3, 1);
        f3d_mtx_mul_scalar(&mm, &pp, &mp); (void)k;
        for (int j = 0; j < 4; j++) { v[j][0] = j < 2 ? -108 : 108; v[j][1] = j == 0 || j == 3 ? o[i].h : 0; v[j][2] = 0; }
        game(320, 0, 0, 320, 240); wide_squeeze_x(&mp, g_wide_k); g_w2s.vp_sx = 640; g_w2s.vp_tx = 640; g_ortho_pending = 2; g_om_seen = 1; g_oml = o[i].om;
        d = wide2d_pending(4) && wide2d_batch(&mp, v, 4, 0);
        CHECK(d == o[i].want && g_ortho_pending == (d ? 4 : 3), "a rules page's mist %d: %d, pending %d", i, d, g_ortho_pending);
        #undef SETM
    }
    g_ortho_pending = 2; CHECK(!wide2d_pending(3) && g_ortho_pending == 2, "3 vertices looked at");
    g_ortho_pending = 4; CHECK(wide2d_pending(3), "3 vertices after a cover not looked at"); g_ortho_pending = 0; }
    /* each row in a list of its own, called one after the other */
    for (int gbi2 = 0; gbi2 < 2; gbi2++) {
        int kept = 0, sub[10];
        ndl = 100;
        for (int y = 0; y < 10; y++) {
            sub[y] = ndl;
            for (int x = 0; x < 2; x++) { put(W0(0xe4, 160 + x * 160, 24 + y * 24), W1(x * 160, y * 24)); put(gbi2 ? 0xe1000000u : 0xb4000000u, 0); put(gbi2 ? 0xf1000000u : 0xb3000000u, 0); }
            put(gbi2 ? 0xdf000000u : 0xb8000000u, 0);
            put(gbi2 ? 0x05000000u : 0xbf000000u, 0);     /* (what follows a list isn't part of it) */
        }
        /* (the first rectangle as the microcode meets it: its list's stack is not known here, so the look ahead starts in a list that jumps to the rest) */
        put(W0(0xe4, 160, 24), W1(0, 0)); int pc = ndl; put(gbi2 ? 0xde000000u : 0x06000000u, (uint32_t)(sub[0] + 6) * 4);
        for (int y = 1; y < 10; y++) put(gbi2 ? 0xde000000u : 0x06000000u, (uint32_t)sub[y] * 4);
        put(0x05000000u, 0);
        game(320, 0, 0, 320, 240);
        for (int i = 0; i < 20; i++) { ncap = 0; trect(i % 2 * 160, i / 2 * 24, i % 2 * 160 + 160, i / 2 * 24 + 24, 0, 1024, i ? 4 : (uint32_t)pc * 4, gbi2); kept += CL(0) == i % 2 * 160; }
        CHECK(kept == 20, "a background in lists of its own (%s): %d of 20 kept", gbi2 ? "F3DEX2" : "F3DEX", kept);
    }
    /* two bars, then the sky behind them by the primitive's depth: the bars are squeezed, the sky is not (Road Rash 64) */
    {
        static const int cx[5][2] = { { 35, 115 }, { 0, 35 }, { 275, 355 }, { 115, 195 }, { 195, 275 } }, ry[5] = { 0, 0, 19, 83, 91 };
        for (n = 0; n < 2; n++) { q[n].l = 24; q[n].r = 60; q[n].t = 24 + 9 * n; q[n].b = 27 + 9 * n; }
        for (; n < 22; n++) { q[n].l = cx[(n - 2) / 4][0]; q[n].r = cx[(n - 2) / 4][1]; q[n].t = ry[(n - 2) % 4]; q[n].b = ry[(n - 2) % 4 + 1]; }
        game(320, 0, 0, 320, 240); g_om_seen = 1; g_omh = 0xef002000u; g_oml = 0x00552234u; depth[0] = 0x01000000u; depth[2] = 0x7fff0000u;
        d = run(q, n, 1, 1024, 0x05000000u); g_om_seen = 0; depth[0] = depth[2] = 0;
        CHECK(d == 20 && sent[0][0] > 24, "bars in front of a sky drawn after them: %d of %d kept", d, n);
    }
    /* a strip of tiles that changes to a depth no further back in the middle is still one */
    for (int z = 0; z < 2; z++) {
        for (n = 0; n < 10; n++) { q[n].l = n * 32; q[n].r = q[n].l + 32; q[n].t = 100; q[n].b = 124; }
        game(320, 0, 0, 320, 240); g_om_seen = 1; g_omh = 0xef002000u; g_oml = 0x00552234u; depth[0] = 0x01000000u; depth[5] = z ? 0x00800000u : 0x01000000u;
        d = run(q, n, 1, 1024, 0x05000000u); g_om_seen = 0; depth[0] = depth[5] = 0;
        CHECK(d == n, "a strip of tiles at %s depth: %d of %d kept", z ? "a nearer" : "the same", d, n);
    }
    /* a strip across the picture, low as it is; one cut by the picture's edge starts with a sliver */
    for (n = 0; n < 10; n++) { q[n].l = n * 32; q[n].r = q[n].l + 32; q[n].t = 100; q[n].b = 124; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == n, "a strip of tiles: %d of %d kept", d, n);
    for (n = 0; n < 4; n++) { q[n].l = n ? n * 128 - 126.5 : 0; q[n].r = n * 128 + 1.5; q[n].t = 0; q[n].b = 11; }
    game(320, 0, 0, 320, 240); d = run(q, n, 0, 1024, 0xbf000000u); CHECK(d == n, "a strip that starts with a sliver: %d of %d kept", d, n);
    /* a line of 8 pixel letters from side to side is not one; lines thinner than the look ahead's cells on a whole picture */
    for (n = 0; n < 38; n++) { q[n].l = 8 + n * 8; q[n].r = q[n].l + 8; q[n].t = 100; q[n].b = 108; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 0, "a line of letters: %d kept", d);
    q[0].l = 0; q[0].r = 320; q[0].t = 0; q[0].b = 240;
    for (n = 1; n < 40; n++) { q[n].l = 30; q[n].r = 118; q[n].t = 22 + n; q[n].b = q[n].t + 1; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 1, "thin lines on a picture: %d kept (want 1)", d);
    /* text above a layer of rows; a title on top of a tiled layer; a title under one; pieces with no size among them */
    for (n = 0; n < 4; n++) { q[n].l = 24 + n * 55; q[n].r = q[n].l + 48; q[n].t = 50; q[n].b = 62; }
    for (; n < 24; n++) { q[n].l = n & 1 ? 160 : 0; q[n].r = q[n].l + 160; q[n].t = 62 + (n - 4) / 2 * 16; q[n].b = q[n].t + 16; }
    game(320, 0, 24, 320, 232); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 20, "text above a layer: %d kept (want 20)", d);
    for (n = 0; n < 40; n++) { q[n].l = n % 10 * 32; q[n].r = q[n].l + 32; q[n].t = n / 10 * 64; q[n].b = n < 30 ? q[n].t + 64 : 240; }
    for (; n < 48; n++) { q[n].l = 35 + n % 4 * 64; q[n].r = q[n].l + 64; q[n].t = n < 44 ? 35 : 67; q[n].b = q[n].t + 32; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 40, "a title on a tiled layer: %d kept (want 40)", d);
    for (n = 0; n < 6; n++) { q[n].l = 97 + n % 2 * 64; q[n].r = q[n].l + 64; q[n].t = 86 + n / 2 * 32; q[n].b = q[n].t + 32; }
    for (; n < 46; n++) { q[n].l = (n - 6) % 5 * 64; q[n].r = q[n].l + 64; q[n].t = (n - 6) / 5 * 32; q[n].b = q[n].t + 32; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 40, "a tiled layer over a title: %d kept (want 40)", d);
    for (n = 0; n < 36; n++) { q[n].l = n % 3 * 128; q[n].r = n % 3 == 2 ? 320 : q[n].l + 128; q[n].t = n / 6 * 40; q[n].b = n / 3 & 1 ? q[n].t : q[n].t + 40; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == n, "rows with no height between: %d of %d kept", d, n);
    /* one of the run's rectangles never sent (its halves are not there): the ones after it are not taken for it */
    for (n = 0; n < 24; n++) { q[n].l = n < 20 ? n % 2 * 160 : 100 + (n - 20) * 20; q[n].r = q[n].l + (n < 20 ? 160 : 16); q[n].t = n < 20 ? n / 2 * 24 : 100; q[n].b = q[n].t + (n < 20 ? 24 : 16); }
    game(320, 0, 0, 320, 240); run(q, n, 1, 1024, 0x05000000u); g_w2s.rr.i = g_w2s.rr.n = 0; d = 0;
    for (int i = 0; i < n; i++) { if (i == 7) continue; ncap = 0; trect(q[i].l, q[i].t, q[i].r, q[i].b, 0, 1024, (uint32_t)(2 + 10 * i + 10) * 4, 1); d += CL(0) == q[i].l && CR(0) == q[i].r; }
    CHECK(d == 19, "one of a layer's rectangles left out: %d kept (want 19)", d);
    /* a counter's digits right before a shade of one-line strips (F-Zero X's retired screen): the strips stay, every digit is squeezed; the same
     * over a tiled background in the run, which stays too */
    for (int bg = 0; bg < 2; bg++) {
        static const double x[5][4] = { { 118, 20, 146, 52 }, { 146, 20, 174, 52 }, { 172, 40, 180, 52 }, { 180, 40, 188, 52 }, { 187, 40, 195, 52 } };
        for (n = 0; n < (bg ? 20 : 0); n++) { q[n].l = n & 1 ? 160 : 12; q[n].r = n & 1 ? 308 : 160; q[n].t = 16 + n / 2 * 20.75; q[n].b = q[n].t + 20.75; }
        for (int i = 0; i < 5; i++, n++) { q[n].l = x[i][0]; q[n].t = x[i][1]; q[n].r = x[i][2]; q[n].b = x[i][3]; }
        for (int y = 16; y < 224; y++, n++) { q[n].l = 12; q[n].r = 308; q[n].t = y; q[n].b = y + 1; }
        game(320, 12, 16, 308, 224); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == n - 5, "digits under a shade of lines%s: %d kept (want %d)", bg ? " on tiles" : "", d, n - 5);
    }
    /* a picture in two columns, the wide one nearly from side to side: the narrow one stays with it (J.League Eleven Beat 1997's title) */
    for (n = 0; n < 40; n++) { q[n].l = n < 20 ? 0 : 308.5; q[n].r = n < 20 ? 308.5 : 318.5; q[n].t = n % 20 * 12; q[n].b = q[n].t + 12; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == n, "a picture in two columns: %d of %d kept", d, n);
    /* flat tiles with a matrix each: Super Mario 64's title, 4 x 3 of 80; 9 x 6 of 64 that go on past the picture's sides; icons; a title over tiles */
    for (int gbi = 0; gbi < 3; gbi++) for (int push = 0; push < 2; push++) for (int fan = 0; fan < 2; fan++) {
        for (n = 0; n < 12; n++) { q[n].l = n % 4 * 80; q[n].r = q[n].l + 80; q[n].t = n / 4 * 80; q[n].b = q[n].t + 80; }
        game(320, 0, 0, 320, 240); d = flats(q, n, gbi, push, fan); CHECK(d == n, "flat tiles (gbi %d, push %d, fan %d): %d of %d kept", gbi, push, fan, d, n);
        for (n = 0; n < 54; n++) { q[n].l = (6 - n % 9) * 64 + 0.25; q[n].r = q[n].l + 64; q[n].t = (n / 9 - 1) * 64; q[n].b = q[n].t + 64; }
        game(320, 0, 0, 320, 240); d = flats(q, n, gbi, push, fan); CHECK(d == n, "flat tiles past the picture (gbi %d, push %d, fan %d): %d of %d kept", gbi, push, fan, d, n);
        for (n = 0; n < 8; n++) { q[n].l = 20 + n * 34; q[n].r = q[n].l + 32; q[n].t = 20; q[n].b = 52; }
        game(320, 0, 0, 320, 240); d = flats(q, n, gbi, push, fan); CHECK(d == 0, "flat icons (gbi %d, push %d, fan %d): %d kept", gbi, push, fan, d);
        for (n = 0; n < 12; n++) { q[n].l = n % 4 * 80; q[n].r = q[n].l + 80; q[n].t = n / 4 * 80; q[n].b = q[n].t + 80; }
        for (; n < 15; n++) { q[n].l = 60 + (n - 12) * 64; q[n].r = q[n].l + 64; q[n].t = 40; q[n].b = 104; }
        game(320, 0, 0, 320, 240); d = flats(q, n, gbi, push, fan); CHECK(d == 12, "a flat title over tiles (gbi %d, push %d, fan %d): %d kept (want 12)", gbi, push, fan, d);
    }
    /* a shade of tiles down the left side, 100 of 320 wide (Snap's score pages): its first column keeps the side; 200 wide, or not to the bottom: it moves */
    for (int e = 0; e < 3; e++) {
        int cols = e == 1 ? 13 : 7, rows = e == 2 ? 10 : 15;
        for (n = 0; n < cols * rows; n++) { int k = n % cols; q[n].l = k ? k * 16 - 12 : 0; q[n].r = k * 16 + 4; q[n].t = n / cols * 16; q[n].b = q[n].t + 16; }
        game(320, 0, 0, 320, 240); run(q, n, 1, 1024, 0x05000000u); g_w2s.rr.i = g_w2s.rr.n = 0; d = 0;
        for (int i = 0; i < n; i++) { ncap = 0; trect(q[i].l, q[i].t, q[i].r, q[i].b, 0, 1024, (uint32_t)(2 + 10 * i + 10) * 4, 1); d += i % cols == 0 && CL(0) == 0; }
        CHECK(d == (e ? 0 : rows), "a side panel of tiles, case %d: %d of %d rows at the side", e, d, rows);
    }
    /* what hides the picture around a small view reaches the wide picture's sides (BattleTanx: Global Assault); the lines of a box's frame go with the box */
    game(320, 0, 0, 320, 240); mode(3); fillrect(0, 0, 319, 239); mode(0); scissor(34, 19, 286, 134); mode(1); fillrect(60, 40, 90, 60); scissor(0, 0, 319, 239);
    mode(3); ncap = 0; fillrect(286, 0, 319, 133); fillrect(0, 0, 33, 133);
    CHECK(ncap == 2 && (cap[0][0] >> 12 & 0xfff) == 319 * 4 && abs((int)(cap[0][1] >> 12 & 0xfff) - 1018) <= 4, "right of a small view: %.2f..%.2f", (cap[0][1] >> 12 & 0xfff) / 4., (cap[0][0] >> 12 & 0xfff) / 4.);
    CHECK((cap[1][1] >> 12 & 0xfff) == 0 && abs((int)(cap[1][0] >> 12 & 0xfff) - 258) <= 4, "left of a small view: %.2f..%.2f", (cap[1][1] >> 12 & 0xfff) / 4., (cap[1][0] >> 12 & 0xfff) / 4.);
    ncap = 0; fillrect(286, 140, 319, 200); CHECK((cap[0][0] >> 12 & 0xfff) != 319 * 4 || (cap[0][1] >> 12 & 0xfff) == 286 * 4, "a box beside nothing taken for a mask");
    /* a frame's line six lines thick in a 640x480 picture (Morita Shougi 64) */
    memset(&g_w2s, 0, sizeof(g_w2s)); g_om_seen = 1;
    for (int i = 0; i < 3; i++) { wide2d_task_begin(); g_wide2d_cur = 1; cimg(640); scissor(0, 0, 640, 480); mode(3); fillrect(0, 0, 639, 479); }
    ncap = 0; fillrect(110, 60, 529, 65); CHECK(CL(0) > 150 && CR(0) < 490, "a thick line kept its place: %.2f..%.2f", CL(0), CR(0));
    /* a pause shade between the game's own borders (Beetle Adventure Racing), and the same shape without them */
    for (int e = 0; e < 2; e++) {
        static const struct tr shade[] = { { 21, 16, 297, 224 }, { 0, 0, 0, 0 } };
        game(320, 0, 0, 320, 240); mode(3);
        if (!e) { fillrect(0, 224, 319, 239); fillrect(0, 0, 319, 17); fillrect(0, 17, 21, 223); fillrect(296, 17, 319, 223); }
        mode(1); ncap = 0; int d = flats(shade, 1, 0, 1, 0); CHECK(d == !e, "a shade %s: %d kept", e ? "without borders" : "between borders", d);
    }
    /* a flipped rectangle: a frame's side, one pixel wide */
    game(320, 0, 0, 320, 240); mode(1); ncap = 0;
    CHECK(!wide2d_rect(0, capture, W0(0xe5, 226, 155), W1(225, 88), 0, 1024u << 16 | 1024u, 0, 0, 0), "flip emit"); CHECK(ncap == 2 && CL(0) == 209 && CR(0) == 210, "a flipped side at %.2f..%.2f", CL(0), CR(0));
    ncap = 0; CHECK(!wide2d_rect(0, capture, W0(0xe5, 200, 100), W1(120, 60), 0, 1024u << 16 | 1024u, 0, 0, 0), "flip emit"); CHECK(CL(0) == 130 && CR(0) == 190 && cap[1][1] == (1024u << 16 | 1365u), "a flipped picture at %.2f..%.2f, step %x", CL(0), CR(0), cap[1][1]);
    /* a band from side to side keeps its side lines; the same line under it moves */
    game(320, 0, 0, 320, 240); mode(1); ncap = 0; fillrect(0, 0, 320, 45); fillrect(0, 0, 1, 44); fillrect(319, 0, 320, 44); fillrect(0, 100, 1, 130);
    CHECK(CL(1) == 0 && CR(2) == 320, "a band's side lines moved: %.2f, %.2f", CL(1), CR(2)); CHECK(CL(3) > 30, "a line beside nothing kept: %.2f", CL(3));
    game(320, 0, 0, 320, 240); scissor(0, 4, 320, 235); mode(1); ncap = 0; fillrect(120, 13, 298, 226); mode(3); fillrect(120, 13, 120, 225); fillrect(297, 13, 297, 225);
    CHECK(ncap == 4 && (cap[2][1] >> 12 & 0xfff) == 130 * 4 && abs((int)(cap[3][1] >> 12 & 0xfff) - 1052) <= 4, "the frame's sides at %.2f and %.2f", (cap[2][1] >> 12 & 0xfff) / 4., (cap[3][1] >> 12 & 0xfff) / 4.);
    /* the whole view drawn smaller about the centre (Mario Kart 64's race as it closes): a scissor at its sides stays; one inside it, or a view of another shape, is squeezed */
    g_wide_edge = 0; game(320, 0, 0, 320, 240); {
        int e0, e1;
        wide2d_view(0, capture, 420, 316, 640, 480); ncap = 0; wide2d_pass(0, capture, 0xed000000u, (1060u << 12) | 796u);
        e0 = cap[0][0] >> 12 & 0xfff; e1 = cap[0][1] >> 12 & 0xfff;
        CHECK(e0 == 0 && e1 == 1060, "a closing view's scissor %d..%d (want 0..1060)", e0, e1);
        ncap = 0; wide2d_pass(0, capture, 0xed000000u | (400u << 12) | 240u, (880u << 12) | 720u);
        e0 = cap[0][0] >> 12 & 0xfff; e1 = cap[0][1] >> 12 & 0xfff;
        CHECK(abs(e0 - 460) <= 4 && abs(e1 - 820) <= 4, "a scissor inside it %d..%d (want 460..820)", e0, e1);
        g_w2s.vp_sx = g_w2s.vp_sy = 200; { struct wide2d_win w = wide2d_window(); CHECK(!wide2d_inner(&w), "a square view in the middle taken for the whole one"); }
    }
    /* a view three times as wide as the picture, scrolled by moving it (Mario Party's boards): the picture's scissors stay, its centre moves with the squeeze; a player's part keeps its own */
    for (int i = 0; i < 4; i++) {
        const int tx = (int[]){ 588, 630, 640, -196 }[i], want = (int[]){ 13, 2, 0, 209 }[i];
        int d = 0, in;
        game(320, 0, 0, 320, 240); g_w2s.vp_sx = 1920; g_w2s.vp_sy = 1440; g_w2s.vp_tx = tx; g_w2s.vp_ty = -296; ncap = 0;
        scissor(0, 0, 320, 240); scissor(16, 12, 304, 228);
        CHECK(SL(0) == 0 && SR(0) == 320 && SL(1) == 16 && SR(1) == 304, "view at %d: the scissors %.2f..%.2f, %.2f..%.2f", tx, SL(0), SR(0), SL(1), SR(1));
        in = wide2d_inset(1920, tx, &d);
        CHECK(in == (tx != 640) && abs((in ? d : 0) - want) <= 1, "view at %d: inset %d, moved %d (want %d)", tx, in, d, want);
    }
    /* two and four players' views, each scissor after its viewport and before the matrix: the sides of its own view stay (Tony Hawk's Pro Skater 3, Duke Nukem - Zero Hour) */
    game(320, 0, 0, 320, 240); wide2d_view(0, capture, 320, 478, 320, 484); ncap = 0; scissor(8, 8, 160, 231); CHECK(ncap == 1 && SL(0) == 8 && SR(0) == 160, "the left player's scissor: %g..%g", SL(0), SR(0));
    wide2d_view(0, capture, 320, 478, 960, 484); ncap = 0; scissor(160, 8, 311, 231); CHECK(ncap == 1 && SL(0) == 160 && SR(0) == 311, "the right player's scissor: %g..%g", SL(0), SR(0));
    game(512, 0, 0, 512, 384); wide2d_view(0, capture, 512, 384, 550, 422); ncap = 0; scissor(19, 19, 255, 191); CHECK(ncap == 1 && SL(0) == 19 && SR(0) == 255, "the first of four players' scissors: %g..%g", SL(0), SR(0));
    wide2d_view(0, capture, 512, 384, 1502, 422); ncap = 0; scissor(257, 19, 493, 191); CHECK(ncap == 1 && SL(0) == 257 && SR(0) == 493, "the second: %g..%g", SL(0), SR(0));
    /* each player's scissor set before their view: judged by the view before it, and again when the view is loaded (Ridge Racer 64, side by side) */
    game(320, 0, 0, 320, 240); wide2d_view(0, capture, 640, 480, 640, 480); scissor(8, 6, 159, 233); ncap = 0; wide2d_view(0, capture, 304, 456, 336, 480);
    CHECK(ncap == 1 && SL(0) == 8 && SR(0) == 159, "the left player's scissor before their view: %d commands, %g..%g", ncap, SL(0), SR(0));
    scissor(160, 6, 311, 233); ncap = 0; wide2d_view(0, capture, 304, 456, 944, 480); CHECK(ncap == 1 && SL(0) == 160 && SR(0) == 311, "the right player's: %d commands, %g..%g", ncap, SL(0), SR(0));
    wide2d_view(0, capture, 640, 480, 640, 480); scissor(100, 6, 200, 233); ncap = 0; wide2d_view(0, capture, 640, 480, 640, 480); CHECK(!ncap, "a door in the whole picture's view judged again");
    /* the board opens from the left, its scissor going across the picture: the view and the scissor move about the picture's centre all the way */
    for (int seen = 0; seen < 3; seen++)
        for (int r = 48; r <= 304; r += 32) {
            int d = 0, in;
            const double want = r == 304 ? 304 : 160 + (r - 160) * 0.75;
            memset(&g_w2s, 0, sizeof(g_w2s)); g_wide_bd = 1;
            cimg(320); mode(0);
            if (seen) { if (seen == 2) scissor(0, 0, 320, 240); else scissor(16, 12, 304, 228); wide2d_commit(); (void)wide2d_window(); memset(g_w2s.win, 0, sizeof(g_w2s.win)); }
            g_w2s.vp_sx = 1920; g_w2s.vp_sy = 1440; g_w2s.vp_tx = 900; g_w2s.vp_ty = -296; ncap = 0;
            scissor(16, 12, r, 228); wide2d_commit();
            in = wide2d_inset(1920, 900, &d); ncap = 0; scissor(16, 12, r, 228);
            CHECK(in == 1 && abs(d + 65) <= 1, "a board open to %d: inset %d, moved %d (want -65)", r, in, d);
            CHECK(fabs(SR(0) - want) <= 1 && fabs(SL(0) - 16) <= 1, "a board open to %d: scissor %.2f..%.2f (want ..%.2f)", r, SL(0), SR(0), want);
        }
    g_wide_bd = 0;
    { int d = 0; game(320, 0, 0, 320, 240); scissor(0, 0, 160, 120); CHECK(!wide2d_inset(960, 320, &d), "player 1's wider view moved by %d", d); }
    /* corners the game places on the screen itself (G_MODIFYVTX): a gauge is squeezed about the centre, tiles over the whole picture stay */
    for (int ex2 = 0; ex2 < 2; ex2++) {
        struct wide2d_src src = { 0, 0x100, ex2 ? 2 : 1, 0, dl_rd, dl_seg, 0, 0, 0, 0, { 0 } };
        const uint32_t mod = ex2 ? 0x02180000u : 0xb2180000u, end = ex2 ? 0xdf000000u : 0xb8000000u;
        int x[3] = { 1000, 1100, 1100 }, y[3] = { 700, 700, 800 }, i, at = 0x100 / 4;
        game(320, 0, 0, 320, 240); g_w2s.mv_n = 0;
        memset(dl, 0, sizeof(dl));
        for (i = 1; i < 3; i++) { dl[at++] = mod | (uint32_t)(2 * i); dl[at++] = (uint32_t)x[i] << 16 | (uint32_t)y[i]; }
        dl[at++] = ex2 ? 0x05000204u : 0xbf000000u; dl[at++] = ex2 ? 0 : 0x00000204u;
        dl[at++] = end; dl[at++] = 0;
        for (i = 0; i < 3; i++) {
            uint32_t o = wide2d_modxy(&src, mod | (uint32_t)(2 * i), (uint32_t)x[i] << 16 | (uint32_t)y[i]);
            CHECK(abs((int)(o >> 16) - (640 + (x[i] - 640) * 3 / 4)) <= 1 && (o & 0xffff) == (uint32_t)y[i], "a placed corner at %u %u", o >> 16, o & 0xffff);
        }
        CHECK(!g_w2s.mv_n, "%d corners left over", g_w2s.mv_n);
        memset(dl, 0, sizeof(dl)); at = 0x100 / 4;
        for (int k = 0; k < 5; k++) {                   /* five tiles 64 pixels wide, side by side */
            for (i = 0; i < 4; i++) { dl[at++] = mod | (uint32_t)(2 * i); dl[at++] = (uint32_t)((k + (i & 1)) * 256) << 16 | (uint32_t)(i & 2 ? 960 : 0); }
            dl[at++] = ex2 ? 0x06000204u : 0xb1000204u; dl[at++] = 0x00020604u;
        }
        dl[at++] = end; dl[at++] = 0;
        src.pc = 0x108;
        for (int k = 0, a = 0x100 / 4; k < 5; k++, a += 2)
            for (i = 0; i < 4; i++, a += 2, src.pc += 8) {
                uint32_t o = wide2d_modxy(&src, dl[a], dl[a + 1]);
                CHECK(o == dl[a + 1], "a page's corner moved from %u to %u", dl[a + 1] >> 16, o >> 16);
            }
    }
    /* a circle closing on the scene: 16 triangles from outside the picture to the hole, and its rim; the outside stays, the hole is squeezed */
    g_wide_edge = 0; game(320, 0, 0, 320, 240); {
        static struct wide2d_run m;
        struct f3d_mtx mp;
        m.np = 0;
        for (int i = 0; i < 32; i++) {
            double x0 = 1e9, x1 = -1e9, y0 = 1e9, y1 = -1e9;
            for (int k = 0; k < 3; k++) {
                double an = (i / 2 + (k & 1)) * 3.14159265 / 8, ra = i & 1 ? (k == 2 ? 40 : 44) : (k == 2 ? 44 : 210), x = 160 + ra * cos(an), y = 120 + ra * sin(an);
                x0 = fmin(x0, x); x1 = fmax(x1, x); y0 = fmin(y0, y); y1 = fmax(y1, y);
            }
            m.p[m.np++] = (struct wide2d_piece){ (int16_t)(x0 * 4), (int16_t)(y0 * 4), (int16_t)(x1 * 4), (int16_t)(y1 * 4), 0 };
        }
        CHECK(wide2d_is_mask(&m, 0), "a closing circle is not taken for a mask");
        m.p[1].l -= 640; m.p[1].r -= 640;               /* (something beside the hole: a menu) */
        CHECK(!wide2d_is_mask(&m, 0), "pieces beside the middle are taken for a mask");
        CHECK(!wide2d_is_mask(&m, 1), "nothing of this matrix, and a mask");
        ortho(&mp, 0, 320, 0, 240, -10, 10, 1); wide_squeeze_x(&mp, g_wide_k);
        g_w2s.vp_sx = g_w2s.vp_tx = 640; g_w2s.vp_sy = g_w2s.vp_ty = 480;
        { static const int in[6][2] = { { -50, 120 }, { 0, 120 }, { 160, 120 }, { 120, 120 }, { 370, 100 }, { 100, 250 } }, want[6] = { -50, 0, 160, 130, 370, 100 };
          for (int i = 0; i < 6; i++) {
            double at = 160 + (wide2d_mask_x(&mp, (int16_t)in[i][0], (int16_t)in[i][1], 0) - 160) * .75;
            CHECK(fabs(at - want[i]) <= 1, "a mask's vertex at %d %d: %.1f (want %d)", in[i][0], in[i][1], at, want[i]);
          }
          for (int x = 1, last = 0; x < 160; x++) {
            int at = wide2d_mask_x(&mp, (int16_t)x, 120, 0);
            CHECK(x == 1 || (at >= last && at - last <= 5), "a mask's edge jumps at %d: %d to %d", x, last, at);
            last = at;
          } }
    }
    /* a shade over one player's quarter of the picture stays, one that stops short of the side does not */
    game(320, 0, 0, 320, 240); mode(0);
    ncap = 0; fillrect(160, 0, 320, 120); CHECK(CL(0) == 160 && CR(0) == 320, "a quarter's shade: %.2f..%.2f", CL(0), CR(0));
    ncap = 0; fillrect(0, 120, 159, 240); CHECK(CL(0) == 0 && CR(0) == 159, "a quarter's shade, left: %.2f..%.2f", CL(0), CR(0));
    ncap = 0; fillrect(160, 0, 300, 120); CHECK(CL(0) == 160 && CR(0) == 265, "a box from the middle: %.2f..%.2f", CL(0), CR(0));
    /* a round wipe: a picture in the middle and fills from it to the sides, which stay at the sides (Pokemon Stadium Kin Gin) */
    game(320, 0, 0, 320, 240); mode(0);
    ncap = 0; fillrect(0, 0, 117, 88); CHECK(CL(0) > 30, "a corner's fill without the picture: %.2f..%.2f", CL(0), CR(0));
    g_w2s.lr[0] = 117 * 4; g_w2s.lr[1] = 88 * 4; g_w2s.lr[2] = 202 * 4; g_w2s.lr[3] = 152 * 4;
    ncap = 0; fillrect(0, 0, 117, 88); CHECK(CL(0) == 0 && CR(0) < 130, "a wipe's corner: %.2f..%.2f", CL(0), CR(0));
    ncap = 0; fillrect(0, 88, 117, 152); CHECK(CL(0) == 0 && CR(0) < 130, "a wipe's side: %.2f..%.2f", CL(0), CR(0));
    ncap = 0; fillrect(202, 152, 320, 240); CHECK(CR(0) == 320 && CL(0) > 185, "a wipe's right corner: %.2f..%.2f", CL(0), CR(0));
    ncap = 0; fillrect(0, 20, 117, 60); CHECK(CL(0) > 30, "a box beside the picture: %.2f..%.2f", CL(0), CR(0));
    g_w2s.lr[2] = 0;
    /* a round wipe of four quarters, each a black rectangle under its texture's cover: their outer ends go on to the picture's sides, and the
     * circle keeps its shape about where its middle was (the end of Conker's opening: 2..290 of 292) */
    {
        const uint32_t c0 = g_cc0, c1 = g_cc1, t0 = g_w2s.td[0][0], t1 = g_w2s.td[0][1], z0 = g_w2s.tz[0]; const int cs = g_cc_seen;
        game(292, 2, 0, 290, 216); mode(0);
        g_cc_seen = 1; g_cc0 = 0xfcffffffu; g_cc1 = 0xfffff3f9u; g_w2s.td[0][0] = 0xf5881000u; g_w2s.td[0][1] = 0x00098260u; g_w2s.tz[0] = 0xf2002002u;
#define WIPE(l, t, r, b, st, dd) (ncap = 0, wide2d_rect(0, capture, W0(0xe4, r, b), W1(l, t), (st), (dd), g_omh, g_oml, 0))
        const double m = 146 + (189 - 146) * .75;       /* 178.25 */
        WIPE(189, 66, 275, 152, 0x0819081eu, 0xfcffu << 16 | 0xfcffu); CHECK(ncap == 2 && fabs(CL(0) - m) <= .5 && CR(0) == 290, "a wipe's right half: %.2f..%.2f", CL(0), CR(0));
        CHECK((int16_t)(cap[1][1] >> 16) == -1025 && abs((int16_t)(cap[1][0] >> 16) - 0x819) <= 16, "its texture: %d by %d", (int16_t)(cap[1][0] >> 16), (int16_t)(cap[1][1] >> 16));
        WIPE(103, 66, 189, 152, 0x0006081eu, 0x0301u << 16 | 0xfcffu); CHECK(ncap == 2 && CL(0) == 2 && fabs(CR(0) - m) <= .5, "a wipe's left half: %.2f..%.2f", CL(0), CR(0));
        { const double s = (int16_t)(cap[1][0] >> 16) / 32. + (m - CL(0)) * (int16_t)(cap[1][1] >> 16) / 1024.; CHECK(fabs(s - 0x819 / 32.) < 1, "its texture at the middle: %.2f", s); }
        WIPE(0, 0, 189, 66, 0x009b0560u, 0x013fu << 16 | 0x013fu); CHECK(CL(0) == 2 && fabs(CR(0) - m) <= .5, "a wipe's left half, cut at the side: %.2f..%.2f", CL(0), CR(0));
        g_w2s.td[0][1] = 0x00098060u;                   /* (a texture that repeats) */
        WIPE(103, 66, 189, 152, 0x0006081eu, 0x0301u << 16 | 0xfcffu); CHECK(CL(0) > 110, "a black sprite that repeats: %.2f..%.2f", CL(0), CR(0));
        g_w2s.td[0][1] = 0x00098260u; g_cc1 = 0xfffcf279u;
        WIPE(103, 66, 189, 152, 0x0006081eu, 0x0301u << 16 | 0xfcffu); CHECK(CL(0) > 110, "a sprite with a colour: %.2f..%.2f", CL(0), CR(0));
        g_cc1 = 0xfffff3f9u;
        WIPE(120, 66, 126, 80, 0x00000000u, 0x0400u << 16 | 0x0400u); CHECK(CL(0) > 120, "a letter's shadow: %.2f..%.2f", CL(0), CR(0));
#undef WIPE
        g_cc_seen = cs; g_cc0 = c0; g_cc1 = c1; g_w2s.td[0][0] = t0; g_w2s.td[0][1] = t1; g_w2s.tz[0] = z0;
    }
    /* the round corners of a screen, one piece each, stay in the picture's corners; three of them, or a pair of gauges, don't (Donkey Kong 64's demos) */
    {
        static const struct tr co[4] = { { -2, -2, 126, 126 }, { 194, -2, 322, 126 }, { 194, 114, 322, 242 }, { -2, 114, 126, 242 } };
        struct wide2d_piece pc[4]; struct wide2d_run r = g_w2s.fr;
        game(320, 10, 10, 309, 229);
        for (int m = 3; m <= 4; m++) {
            g_w2s.fr.np = m;
            for (int i = 0; i < 4; i++) { pc[i].l = (int16_t)(co[i].l * 4); pc[i].r = (int16_t)(co[i].r * 4); pc[i].t = (int16_t)(co[i].t * 4); pc[i].b = (int16_t)(co[i].b * 4); pc[i].id = (uint16_t)(i + 2); g_w2s.fr.p[i] = pc[i]; }
            for (int i = 0; i < 4; i++) {
                const int e = wide2d_corner(&g_w2s.fr, i + 2), x = i == 1 || i == 2 ? pc[i].r : pc[i].l;
                if (m == 3) CHECK(!e, "a frame of three corners moved %d", e);
                else CHECK(e && wide2d_x(x, wide2d_window().c) + e == x, "a screen's corner %d ends at %.2f, not %.2f", i, (wide2d_x(x, wide2d_window().c) + e) / 4., x / 4.);
            }
        }
        g_w2s.fr = r; g_wide_vt = 0;
        for (int i = 0; i < 4; i++) { q[i].l = co[i].l + (i == 0 || i == 3 ? 2 : -2); q[i].r = co[i].r + (i == 0 || i == 3 ? 2 : -2); q[i].t = co[i].t + (i < 2 ? 2 : -2); q[i].b = co[i].b + (i < 2 ? 2 : -2); }
        game(320, 0, 0, 320, 240); d = flats(q, 4, 2, 0, 0); CHECK(d == 0 && g_wide_vt < -100, "a screen's four corners: %d kept, the last moved %d", d, g_wide_vt);
        g_wide_vt = 0;
    }
    /* two halves of a portrait meet at a whole pixel, no part-covered pixel between them (Mario Kart 64's player select) */
    g_wide_edge = 0; game(320, 0, 0, 320, 240); { static const double x[3] = { 231, 263, 295 }; for (int i = 0; i < 2; i++) { q[i].l = x[i]; q[i].r = x[i + 1]; q[i].t = 63; q[i].b = 95; } }
    run(q, 2, 1, 1024, 0x05000000u); CHECK(sent[0][1] == sent[1][0] && sent[1][0] == 238, "a portrait's halves: %.2f and %.2f", sent[0][1], sent[1][0]);
    /* a player's sky fills their quarter of the picture, or their half (Mario Kart 64); an item in it is squeezed */
    for (int e = 0; e < 5; e++) {
        static const int vp[5][4] = { { 320, 320, 240, 240 }, { 320, 960, 240, 240 }, { 320, 960, 240, 720 }, { 320, 320, 480, 480 }, { 640, 640, 240, 720 } };
        memcpy(fvp, vp[e], sizeof(fvp));
        q[0].l = 0; q[0].r = 320; q[0].t = 0; q[0].b = 120; q[1] = q[0]; q[1].t = 120; q[1].b = 240;
        game(320, 0, 0, 320, 240); d = flats(q, 2, 0, 1, 0); CHECK(d == 2, "a player's sky, view %d: %d of 2 kept", e, d);
        q[0].l = 40; q[0].r = 104; q[0].t = 40; q[0].b = 104;
        game(320, 0, 0, 320, 240); d = flats(q, 1, 0, 1, 0); CHECK(d == 0, "an item in a player's view %d kept", e);
    }
    fvp[0] = fvp[1] = 640; fvp[2] = fvp[3] = 480;
    /* in copy mode (inclusive right edges) */
    for (n = 0; n < 35; n++) { q[n].l = n % 5 * 64; q[n].r = q[n].l + 63; q[n].t = n / 5 * 32; q[n].b = q[n].t + 31; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 4096, 0x05000000u); CHECK(d == n, "a copied background: %d of %d kept", d, n);
    /* a row of HUD icons, a text box half as wide, a letter grid: not a picture */
    for (n = 0; n < 16; n++) { q[n].l = 20 + n * 17; q[n].r = q[n].l + 16; q[n].t = 20; q[n].b = 36; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 0, "a row of icons: %d kept", d);
    for (n = 0; n < 48; n++) { q[n].l = 64 + n % 6 * 32; q[n].r = q[n].l + 32; q[n].t = n / 6 * 28; q[n].b = q[n].t + 28; }
    game(320, 0, 0, 320, 240); d = run(q, n, 1, 1024, 0x05000000u); CHECK(d == 0, "a middle panel: %d kept", d);
    /* off the picture: Snap's 8 wide read-back, a 64 wide shadow */
    game(320, 0, 0, 320, 240); cimg(8); scissor(0, 0, 8, 8); mode(2); ncap = 0; trect(0, 0, 7, 7, 0, 4096, 0, 1);
    CHECK(ncap == 2 && CL(0) == 0 && CR(0) == 7 && wide2d_offscreen(), "Snap's read-back squeezed");
    ncap = 0; mode(3); ncap = 0; fillrect(0, 0, 3, 7); CHECK(CL(0) == 0 && CR(0) == 3, "a fill off the picture moved");
    ncap = 0; cimg(320); CHECK(!wide2d_offscreen() && wide2d_window().r == 1280, "back on the picture");
    /* Tsumi: the health bar in 1-cycle fills, its borders */
    game(320, 12, 8, 308, 232);
    fillrect(194, 21, 297, 28); CHECK(CL(0) == 185.5 && CR(0) == 262.75, "Tsumi's bar at %.2f .. %.2f", CL(0), CR(0));
    ncap = 0; fillrect(307, 8, 309, 232); CHECK(CL(0) == 307 && CR(0) == 309, "Tsumi's side line moved to %.2f", CL(0));
    ncap = 0; fillrect(12, 8, 308, 232); CHECK(CL(0) == 12 && CR(0) == 308, "a whole picture's shade moved");
    /* fill mode: a clear stays, a narrow bar goes, at least one pixel wide */
    game(320, 0, 0, 320, 240); mode(3); ncap = 0;
    fillrect(0, 0, 319, 239); CHECK(CL(0) == 0 && CR(0) == 319, "a clear moved");
    ncap = 0; fillrect(0, 0, 159, 119); CHECK(CL(0) == 0 && CR(0) == 159, "a player's clear moved");
    ncap = 0; fillrect(200, 30, 200, 40); CHECK(CL(0) == CR(0) && CL(0) == 190, "a one pixel column at %.2f .. %.2f", CL(0), CR(0));
    game(320, 0, 0, 320, 240); mode(3); ncap = 0;       /* Choro Q 64's sky: line under line, a little in from the sides */
    for (int i = 0; i < 4; i++) fillrect(16, 12 + i, 302, 12 + i);
    for (int i = 1; i < 4; i++) CHECK(CL(i) == 16 && CR(i) == 302, "a sky's lines: %.2f..%.2f", CL(i), CR(i));
    game(320, 10, 10, 310, 230); mode(3); ncap = 0;     /* Smash's pause frame: four thin lines, moved together */
    fillrect(17, 17, 302, 18); fillrect(17, 17, 18, 200); fillrect(17, 199, 192, 200); fillrect(286, 199, 302, 200); fillrect(301, 17, 302, 200);
    CHECK(CL(0) == CL(1) && CL(1) == CL(2) && CR(0) == CR(3) && CR(3) == CR(4) && CL(0) > 50 && CR(0) < 270, "a thin frame's lines: %.2f %.2f %.2f, %.2f %.2f %.2f", CL(0), CL(1), CL(2), CR(0), CR(3), CR(4));
    /* scissors: the picture's stays, one inside moves; a split screen's halves stay */
    game(320, 0, 0, 320, 240); scissor(8, 8, 312, 232); CHECK(SL(0) == 8 && SR(0) == 312, "the picture's scissor moved");
    ncap = 0; scissor(0, 0, 160, 120); CHECK(SL(0) == 0 && SR(0) == 160, "player 1's scissor moved: %.2f .. %.2f", SL(0), SR(0));
    ncap = 0; scissor(160, 120, 320, 240); CHECK(SL(0) == 160 && SR(0) == 320, "player 4's scissor moved: %.2f .. %.2f", SL(0), SR(0));
    ncap = 0; scissor(186, 9, 231, 54); CHECK(SL(0) == 179 && SR(0) == 214, "Ocarina's button scissor: %.2f .. %.2f", SL(0), SR(0));
    g_w2s.vp_sx = 320; g_w2s.vp_tx = 960;               /* player 2's quarter: a door in it goes about 240 */
    ncap = 0; scissor(200, 20, 280, 100); CHECK(SL(0) == 210 && SR(0) == 270, "a door in player 2's view: %.2f .. %.2f", SL(0), SR(0));
    ncap = 0; scissor(160, 0, 320, 120); CHECK(SL(0) == 160 && SR(0) == 320, "player 2's scissor moved: %.2f .. %.2f", SL(0), SR(0));
    /* Mario Tennis's close-up, a view placed near the picture's left side: both its sides move; one at the edge keeps that side */
    game(384, 0, 8, 304, 232); ncap = 0; scissor(22, 104, 124, 216); CHECK(SL(0) == 54 && SR(0) == 131, "a close-up near the left side: %.2f .. %.2f", SL(0), SR(0));
    ncap = 0; scissor(0, 104, 124, 216); CHECK(SL(0) == 0 && SR(0) == 131, "a view at the left edge: %.2f .. %.2f", SL(0), SR(0));
    /* a scissor set before its image is judged again */
    game(320, 0, 0, 320, 240); cimg(64); scissor(40, 0, 60, 64); CHECK(SL(1) == 40, "a scissor off the picture moved");
    ncap = 0; cimg(320); CHECK(ncap == 2 && SL(1) == 70, "a scissor before its image: %d commands", ncap);
    /* viewports: the picture and players' parts stay, small ones move */
    game(320, 0, 0, 320, 240);
    CHECK(wide2d_inset(640, 640, &d) == 0 && wide2d_inset(320, 320, &d) == 0 && wide2d_inset(320, 960, &d) == 0, "a player's view taken for a small one");
    CHECK(wide2d_inset(90, 834, &d) == 1 && d == -49, "Ocarina's button: moved by %d (want -48.5)", d);
    CHECK(wide2d_inset(64, 64, &d) == -1, "a scratch corner taken for a view");
    CHECK(wide2d_inset(640, 1120, &d) == 1 && d == -120, "a full view set to the side: %d", d);
    CHECK(wide2d_inset(640, 680, &d) == 0, "a full view 10 pixels off the centre taken for a small one");
    CHECK(wide2d_inset(400, 500, &d) == 0, "a part of the picture that reaches its edge taken for a small view");
    scissor(0, 0, 160, 240); CHECK(wide2d_inset(640, 320, &d) == 0, "a full view cut to the left half by the scissor taken for a small one");
    scissor(0, 0, 320, 240);
    cimg(1024); CHECK(wide2d_offscreen(), "an image 1024 wide taken for the picture"); cimg(320);
    /* a view at the upper left corner that is no player's: an image drawn there to be read back (Pokemon Snap's photos), left as it is */
    wide2d_view(0, capture, 208, 156, 208, 156); ncap = 0; scissor(0, 0, 104, 78); CHECK(SL(0) == 0 && SR(0) == 104 && wide2d_offscreen(), "a thumbnail's scissor: %.2f .. %.2f", SL(0), SR(0));
    ncap = 0; scissor(0, 0, 320, 240); CHECK(!wide2d_offscreen(), "the picture's scissor after it: still scratch memory");
    ncap = 0; scissor(0, 0, 280, 210); CHECK(SR(0) != 280, "a scissor before its view stays");
    ncap = 0; wide2d_view(0, capture, 560, 420, 560, 420); CHECK(ncap == 1 && SR(0) == 280, "a scissor before a photo's view: %d commands", ncap);
    ncap = 0; wide2d_view(0, capture, 640, 480, 640, 480); CHECK(ncap == 1 && SR(0) == 250 && !wide2d_offscreen(), "the full view after it: %d commands", ncap);
    wide2d_view(0, capture, 320, 240, 320, 240); scissor(0, 0, 160, 120); CHECK(!wide2d_offscreen(), "player 1's view taken for scratch memory");
    wide2d_view(0, capture, 640, 240, 640, 240); scissor(0, 0, 320, 120); CHECK(!wide2d_offscreen(), "the upper player's view taken for scratch memory");
    wide2d_view(0, capture, 640, 480, 640, 480); scissor(0, 0, 100, 80); CHECK(!wide2d_offscreen(), "a door at the corner taken for scratch memory");
    scissor(0, 0, 320, 240);
    /* a picture smaller than its image, the view at its corner and cut on the left or at the top, is the picture (Castlevania - Legacy of Darkness, high resolution) */
    for (int e = 0; e < 2; e++) {
        const int l = e ? 0 : 24, t = e ? 16 : 48, r = e ? 448 : 472, y = e ? 352 : 330, h = e ? 898 : 994;
        memset(&g_w2s, 0, sizeof(g_w2s)); wide2d_task_begin(); cimg(640); scissor(l, t, r, y);
        wide2d_view(0, capture, h, 738, h, 738); CHECK(!wide2d_offscreen(), "a 640 image's %d..%d picture taken for scratch memory", l, r);
        wide2d_commit(); CHECK(wide2d_inset(h, h, &d) == 0, "its view taken for a small one: %d..%d", l, r);
    }
    memset(&g_w2s, 0, sizeof(g_w2s)); game(320, 0, 0, 320, 240);
    /* an orthographic batch through a small view: all of it */
    { struct f3d_mtx o; double full[4][3] = { { 0, 0, 0 }, { 320, 0, 0 }, { 0, 240, 0 }, { 320, 240, 0 } };
      ortho(&o, 0, 320, 0, 240, -10, 10, 1);
      g_w2s.vp_sx = 90; g_w2s.vp_tx = 834; g_ortho_pending = 1;
      CHECK(wide2d_batch(&o, full, 4, 0) && g_wide_vt == -49, "a small orthographic view not moved");
      g_wide_vt = 0; g_w2s.vp_sx = 640; g_w2s.vp_tx = 640; g_ortho_pending = 1; g_sq2d = 0;
      CHECK(!wide2d_batch(&o, full, 4, 0) && !g_wide_vt, "a full orthographic view moved");
      cimg(64); g_ortho_pending = 1; { double v[1][3] = { { 100, 100, 0 } }; CHECK(!wide2d_batch(&o, v, 1, 0), "an orthographic draw off the picture squeezed"); } }
    /* off: everything through as it was */
    game(384, 0, 0, 384, 224); scissor(28, 100, 156, 212);
    CHECK(wide2d_inset(768, 368, &d) == 1 && d == 100, "Mario Tennis's close-up, a third of the picture near its side: moved by %d (want 100)", d);
    game(320, 0, 0, 320, 240); g_wide_down = 1; ncap = 0;
    scissor(186, 9, 231, 54); fillrect(194, 21, 297, 28);
    CHECK(ncap == 2 && SL(0) == 186 && CL(1) == 194, "moved after standing down");
    g_wide_down = 0;
}

/* wide_shape.h: the shape a picture is shown at, on F3DEX2 lists made here */
static uint32_t ram[0x800000 / 4];
static uint32_t ram_rd(void *t, uint32_t a) { (void)t; return ram[(a & 0x7ffffc) / 4]; }
static uint32_t dlp;
static void cmd(uint32_t a, uint32_t b) { ram[dlp / 4] = a; ram[dlp / 4 + 1] = b; dlp += 8; }
static void half(uint32_t a, int v) { uint32_t *w = &ram[a / 4]; *w = a & 2 ? (*w & 0xffff0000u) | (v & 0xffff) : (*w & 0xffff) | (uint32_t)v << 16; }
static void begin(uint32_t cimg) { dlp = 0x1000; cmd(0xff100000u | 319, cimg); cmd(0xed000000u, 320u << 14 | 240u << 2); }
static int far_;                                /* the camera's corners this much further away: a small model */
static int page;                                /* the camera's four corners in one plane */
static void camera(int x, int y, int w, int h)
{
    struct f3d_mtx m; uint32_t at = 0x100000;
    persp(&m, 60, 4.0f / 3, 10, 1000, 1);
    for (int i = 0; i < 16; i++) { half(at + 2 * i, m.i[i / 4][i % 4]); half(at + 32 + 2 * i, m.f[i / 4][i % 4]); }
    half(0x100100, w * 2); half(0x100102, h * 2); half(0x100108, x * 4 + w * 2); half(0x10010a, y * 4 + h * 2);
    for (int i = 0; i < 16; i++) { half(0x100200 + 2 * i, i % 5 == 0); half(0x100220 + 2 * i, 0); }
    for (int i = 0; i < 4; i++) { half(0x100300 + 16 * i, i & 1 ? 50 : -50); half(0x100302 + 16 * i, i & 2 ? 50 : -50); half(0x100304 + 16 * i, page ? -100 : -100 - far_ - 40 * i); }
    cmd(0xdc080008u, 0x100100); cmd(0xda380007u, at); cmd(0xda380003u, 0x100200); cmd(0xd7000002u, 0); cmd(0x01004008u, 0x100300); cmd(0x05000204u, 0);
}
static void image(uint32_t at, int l, int t, int r, int b, int w)       /* a 16-bit piece at 1:1, its first texel at l, t of the picture at 'at' */
{
    cmd(0xfd100000u | (w - 1), at); cmd(0xf5000000u, 0); cmd(0xf4000000u, 0); cmd(0xf2000000u, 0);
    cmd(0xe4000000u | (uint32_t)r << 14 | b << 2, (uint32_t)l << 14 | t << 2); cmd(0xe1000000u, (uint32_t)(l * 32) << 16 | t * 32); cmd(0xf1000000u, 1024u << 16 | 1024);
}
static void fill(void) { cmd(0xf6000000u | 319u << 14 | 239u << 2, 0); }
static void paint(uint32_t at, int k) { for (int y = 0; y < 240; y++) for (int x = 0; x < 320; x++) { int v = (x * 7 / (10 + 3 * k) + y * (3 + k) / 11) & 31; half(at + 2 * (y * 320 + x), v << 11 | v << 6 | v << 1 | 1); } }
static struct ws_state ws;
static int task(void) { cmd(0xdf000000u, 0); return ws_task(&ws, ram_rd, 0, 0x1000, WS_F3DEX2, -1); }
static int jit(void) { cmd(0xdf000000u, 0); ws_scan(&ws.s, ram_rd, 0, 0x1000, WS_F3DEX2, &ws.z); return ws_jit(&ws, ram_rd, 0); }
static void shapes(void)
{
    const uint32_t A = 0x200000, B = 0x240000, C = 0x280000, P = 0x300000;
    paint(P, 1);
    begin(A); image(P, 0, 0, 320, 240, 320); CHECK(task() == 0 && ws_shown(&ws, A + 640) == 0, "a title screen is not 4:3");
    begin(B); camera(0, 0, 320, 240); CHECK(task() == 1, "a full camera is not wide");
    CHECK(ws_shown(&ws, A) == 0 && ws_shown(&ws, B) == 1, "the images do not keep their shapes");
    begin(C); fill(); CHECK(task() == 1 && ws_shown(&ws, C) == 1, "a cleared picture after a wide one changed the shape");
    begin(A); image(P, 0, 0, 320, 240, 320); camera(200, 60, 100, 100); CHECK(task() == 0 && ws_shown(&ws, A) == 0, "a small 3D view made a menu wide");
    begin(B); fill(); CHECK(task() == 0 && ws_shown(&ws, B) == 0, "a cleared picture after a 4:3 one changed the shape");
    begin(C); camera(20, 15, 280, 210); CHECK(task() == 1 && ws_shown(&ws, C) == 1, "a picture drawn smaller about its centre is not wide");
    page = 1; begin(A); camera(0, 0, 320, 240); CHECK(task() == 0 && ws_shown(&ws, A) == 0, "a page of one plane facing the camera is wide");
    begin(B); camera(0, 0, 320, 240); cmd(0x02180000u, 0); CHECK(task() == 0 && ws_shown(&ws, B) == 0, "a page's corners placed on the picture one by one: wide");
    begin(A); camera(0, 0, 320, 240); for (int i = 0; i < 4; i++) { half(0x100400 + 16 * i, i & 1 ? 20 : -20); half(0x100402 + 16 * i, i & 2 ? 20 : -20); half(0x100404 + 16 * i, -60); }
    cmd(0x01004008u, 0x100400); cmd(0x05000204u, 0); CHECK(task() == 0 && ws_shown(&ws, A) == 0, "a page in two layers is wide");
    begin(B); camera(0, 0, 320, 240); half(0x100434, -2400); cmd(0x01004008u, 0x100400); cmd(0x05000204u, 0); CHECK(task() == 0 && ws_shown(&ws, B) == 0, "a page is wide for a corner that is loaded and not used");
    begin(A); camera(0, 0, 320, 240); cmd(0x01004008u, 0x100400); cmd(0x05000206u, 0); CHECK(task() == 1 && ws_shown(&ws, A) == 1, "the same corner in use is not 3D");
    page = 0; begin(C); camera(0, 0, 320, 240); CHECK(task() == 1 && ws_shown(&ws, C) == 1, "3D after a page is not wide");
    /* two players' views, each against one side with a panel beside it (Quake): 4:3, also the first list of the next picture; one above the other, as wide as the picture: wide */
    begin(A); camera(0, 0, 240, 120); (void)task(); camera(80, 120, 240, 120); CHECK(task() == 0 && ws_shown(&ws, A) == 0, "views beside panels are wide");
    begin(B); camera(0, 0, 240, 120); CHECK(task() == 0, "the first view of the next picture is wide"); camera(80, 120, 240, 120); CHECK(task() == 0 && ws_shown(&ws, B) == 0, "the next picture is wide");
    for (int i = 0; i < 4; i++) { begin(i & 1 ? B : A); camera(0, 0, 320, 120); (void)task(); camera(0, 120, 320, 120); (void)task(); (void)ws_shown(&ws, i & 1 ? B : A); }
    CHECK(ws.last == 1, "views as wide as the picture are not wide");
    memset(&ws, 0, sizeof(ws));                         /* (Buck Bumble's, set in by a border, and a view of the whole picture after them) */
    begin(A); camera(10, 7, 200, 102); (void)task(); camera(110, 121, 200, 102); (void)task(); camera(0, 0, 320, 240); CHECK(task() == 0 && ws_shown(&ws, A) == 0, "views beside panels, a border further in, are wide");
    memset(&ws, 0, sizeof(ws)); begin(A); camera(0, 0, 320, 240); CHECK(task() == 1 && ws_shown(&ws, A) == 1, "a view of the whole picture alone is not wide");
    /* a room's scissor that begins left of the picture (12 bits: Donkey Kong 64's rooms, looked for as far as the wide picture goes) */
    memset(&ws, 0, sizeof(ws)); begin(A); cmd(0xedf60000u, 0x005a03c0u); camera(0, 0, 320, 240);
    CHECK(task() == 1 && ws.s.cam == 100 && ws_shown(&ws, A) == 1, "a room that begins left of the picture: covers %d", ws.s.cam);
    /* a part of the game that stays at 4:3 (N64_WIDE_KEEP), and the next one */
    ws.keep = 1; begin(A); camera(0, 0, 320, 240); CHECK(task() == 0 && ws_shown(&ws, A) == 0, "a part that stays at 4:3 is wide");
    begin(B); camera(0, 0, 320, 240); CHECK(task() == 0 && ws_shown(&ws, B) == 0, "its second picture is wide");
    begin(B); fill(); CHECK(task() == 0 && ws_shown(&ws, B) == 0, "a cleared picture in it is wide");
    ws.keep = 0; begin(C); camera(0, 0, 320, 240); CHECK(task() == 1 && ws_shown(&ws, C) == 1, "the part after it is not wide");
    /* each picture of a title begins with an empty list; the picture itself is no list's (Ken Griffey Jr.'s Slugfest) */
    paint(A, 4); paint(B, 4); paint(C, 5);
    for (int k = 0; k < 4; k++) {
        begin(k & 1 ? B : A); task();
        begin(k & 1 ? B : A); image(P, 60, 130, 130, 150, 320); fill(); { int v = task(); CHECK(k < 3 || v == 0, "a title after an empty list stays wide"); }
    }
    begin(C); camera(0, 0, 320, 240); CHECK(task() == 1, "the scene after that title is not wide");
    begin(A); CHECK(task() == 1, "an empty list after the scene is 4:3"); begin(A); image(P, 60, 130, 130, 150, 320); fill(); CHECK(task() == 1, "a HUD after an empty list is 4:3");
    /* a title: a full 2D page with a small model by a full camera; then play, then a painted sky with the same little 3D before it */
    memset(&ws, 0, sizeof(ws)); far_ = 400; paint(P, 4); paint(A, 2); paint(B, 3); paint(C, 5);
    begin(A); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); CHECK(task() == 0 && ws_shown(&ws, A) == 0, "a title with a small model is wide (2D %d%%, 3D %d%%)", ws.s.bgc, ws.s.geo);
    begin(B); camera(0, 0, 320, 240); CHECK(task() == 1 && ws_shown(&ws, B) == 1, "a small model without a page is not wide");
    begin(C); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); CHECK(task() == 1 && ws_shown(&ws, C) == 1, "a painted sky in play changed the shape");
    /* Chameleon Twist 2: a clear in its own task, then sky and a small amount of 3D on that same image. */
    begin(A); fill(); CHECK(task() == 1, "a clear before the sky lost the shape");
    begin(A); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240);
    half(0x100304 + 16 * 2, -800);     /* the triangle reaches back into the scene */
    CHECK(task() == 1 && ws.play && ws_shown(&ws, A) == 1, "a separate clear turned a sky into a page");
    CHECK(ws.s.deep && ws.s.geo < WS_GEO_IN && ws.s.bgc >= 70, "split sky fixture lacks depth or has too much foreground");
    begin(B); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240);
    CHECK(task() == 1 && ws_shown(&ws, B) == 1, "play was lost after a split picture");
    memset(ram + B / 4, 0xff, 320 * 240 * 2); begin(A); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); CHECK(task() == 0 && ws_shown(&ws, A) == 0, "a title after a fade to white is wide");
    paint(B, 3); far_ = -50; begin(B); camera(0, 0, 320, 240); task(); ws_shown(&ws, B); far_ = 400;
    begin(A); fill(); CHECK(task() == 1 && ws_shown(&ws, A) == 1, "the blank picture after play");
    begin(B); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); CHECK(task() == 0 && ws_shown(&ws, B) == 0, "a title after a blank picture is wide");
    far_ = -50; begin(C); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); CHECK(task() == 1 && ws_shown(&ws, C) == 1, "play before a painted sky is not wide (2D %d%%, 3D %d%%)", ws.s.bgc, ws.s.geo); far_ = 0;
    /* a planet page a ship flies past (Bomberman Hero): the background stays as it was, so it is still the page; one that moves is a scene's */
    for (int moves = 0; moves < 2; moves++) {
        int v[3] = { 0 };
        memset(&ws, 0, sizeof(ws)); paint(A, 2); paint(B, 3);
        for (int k = 0; k < 24; k++) {
            const uint32_t I = k & 1 ? B : A;
            far_ = k < 20 ? 400 : k < 23 ? -20 : -80;
            begin(I); image(P + (moves ? 2 * k : 0), 0, 0, 320, 240, 320); camera(0, 0, 320, 240); v[k < 20 ? 0 : k < 23 ? 1 : 2] = task(); ws_shown(&ws, I);
            if (k == 20) CHECK(ws.s.geo >= WS_GEO_OUT && ws.s.geo < WS_GEO_STOOD, "the ship covers %d%%", ws.s.geo);
        }
        CHECK(!v[0] && v[1] == moves && v[2], moves ? "a scene before a sky that moves: %d %d %d" : "a page something large passes over: %d %d %d", v[0], v[1], v[2]);
    }
    far_ = 0;
    /* a page in two tasks (Perfect Striker's team pages): its background and a flat box first, then the players in 3D. In play the same first task has none before it */
    memset(&ws, 0, sizeof(ws)); far_ = 300;
    for (int k = 0; k < 3; k++) {
        const uint32_t I = k & 1 ? B : A;
        page = 0; begin(I); fill(); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); CHECK(task() == 0, "a page's first task is wide");
        begin(I); camera(8, 8, 304, 224); CHECK(task() == 0 && ws_shown(&ws, I) == 0, "a page is wide for the small models its second task draws (2D %d%%, 3D %d%%)", ws.s.bgc, ws.s.geo);
    }
    begin(C); camera(8, 8, 304, 224); CHECK(task() == 1 && ws_shown(&ws, C) == 1, "the next picture is taken for the page before it");
    {   /* a microcode without a version string (SETA's): known by its first 256 bytes */
        static const uint32_t seta[64] = {
              0x28001e0u, 0x1ff0000u, 0x28001e0u, 0x1ff0000u, 0x1000000u, 0xff0000u, 0xffaf006u, 0x7fff0000u, 0x1u, 0x2ffffu, 0x40000004u, 0x6330200u, 0x7ffffff8u, 0x80040u, 0x208000u, 0x1ccccccu,
              0x20002u, 0x20002u, 0x20002u, 0x20002u, 0x10000u, 0x1u, 0x1u, 0x1u, 0x10000u, 0xffffu, 0x1u, 0xffffu, 0x0u, 0x1ffffu, 0x0u, 0x10001u,
              0x10002u, 0x1000200u, 0x4000004u, 0xffffffu, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0xffffu, 0x0u, 0xef080cffu, 0x0u,
              0x0u, 0x0u, 0x0u, 0x80000040u, 0x40004000u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u, 0x0u };
        for (int i = 0; i < 64; i++) ram[0x380000 / 4 + i] = seta[i];
        for (int i = 64; i < 512; i++) ram[0x380000 / 4 + i] = 0;
        CHECK(ws_kind_at(ram_rd, 0, 0x380000) == WS_SETA, "SETA's microcode is not known");
        ram[0x380000 / 4 + 9] ^= 1; CHECK(ws_kind_at(ram_rd, 0, 0x380000) == WS_NONE, "an unknown microcode is known");
    }
    /* a camera's few triangles, and after them a page in strips from side to side (The New Tetris); a scene with one strip over it stays wide */
    memset(&ws, 0, sizeof(ws)); far_ = 0; page = 0;
    begin(A); fill(); camera(0, 0, 320, 240); for (int y = 0; y < 240; y += 8) image(P, 0, y, 320, y + 8, 320); CHECK(task() == 0 && ws_shown(&ws, A) == 0, "a page of strips after a camera is wide");
    begin(B); fill(); camera(0, 0, 320, 240); for (int y = 0; y < 240; y += 8) image(P, 0, y, 320, y + 8, 320); CHECK(jit() == 0, "recompiler: a page of strips after a camera is wide");
    memset(&ws, 0, sizeof(ws));
    begin(C); fill(); camera(0, 0, 320, 240); image(P, 0, 200, 320, 240, 320); CHECK(task() == 1, "a status bar after a camera made it a page");
    begin(A); fill(); camera(0, 0, 320, 240); image(P, 0, 0, 320, 240, 320); CHECK(task() == 1, "one image over a scene made it a page");
    far_ = 300;
    /* the same through the recompiler's check */
    memset(&ws, 0, sizeof(ws));
    for (int k = 0; k < 3; k++) {
        const uint32_t I = k & 1 ? B : A;
        page = 0; begin(I); fill(); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); CHECK(jit() == 0, "recompiler: a page's first task is wide");
        begin(I); camera(8, 8, 304, 224); CHECK(jit() == 0, "recompiler: a page is wide for its second task (2D %d%%, 3D %d%%)", ws.s.bgc, ws.s.geo);
    }
    begin(C); camera(8, 8, 304, 224); CHECK(jit() == 1, "recompiler: the next picture is taken for the page before it");
    begin(C); image(P, 0, 0, 100, 40, 320); CHECK(jit() == 1, "recompiler: a list without a camera after the scene is 4:3");
    begin(A); fill(); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); CHECK(jit() == 0, "recompiler: a page is wide");
    begin(A); image(P, 0, 0, 100, 40, 320); CHECK(jit() == 0, "recompiler: a page's list without a camera is wide");
    begin(A); camera(8, 8, 304, 224); CHECK(jit() == 0, "recompiler: the page is lost after its list without a camera");
    page = 1; begin(B); camera(0, 0, 320, 240); CHECK(jit() == 0, "recompiler: a flat page is wide"); page = 0;
    begin(B); camera(8, 8, 304, 224); CHECK(jit() == 0, "recompiler: a flat page's second list is wide");
    begin(A); camera(8, 8, 304, 224); CHECK(jit() == 1, "recompiler: the scene after a flat page is 4:3");
    page = 1; begin(A); camera(0, 0, 320, 240); CHECK(jit() == 1, "recompiler: a scene's flat HUD is 4:3"); page = 0;
    paint(B, 3); paint(A, 3); begin(B); camera(8, 8, 304, 224); jit(); paint(P, 1); far_ = 300;
    begin(A); fill(); image(P, 0, 0, 320, 240, 320); CHECK(jit() == 0, "recompiler: a page without a camera is wide after the scene");
    begin(A); image(P, 0, 0, 100, 40, 320); CHECK(jit() == 0, "recompiler: its next list is wide");
    begin(B); camera(8, 8, 304, 224); CHECK(jit() == 1, "recompiler: the scene after it is 4:3");
    paint(B, 3); paint(P, 3); begin(A); fill(); image(P, 0, 0, 320, 240, 320); CHECK(jit() == 1, "recompiler: the scene copied behind a menu is 4:3");
    begin(B); fill(); image(P, 0, 0, 320, 240, 320); CHECK(jit() == 1, "recompiler: and in the picture after it");
    /* cleared by a list of its own, then a page in the next one; or a sky there, and the 3D in the one after */
    paint(P, 1);
    begin(C); fill(); CHECK(jit() == 1, "recompiler: a cleared picture after the scene is 4:3");
    begin(C); for (int y = 0; y < 240; y += 8) image(P, 0, y, 320, y + 8, 320); CHECK(jit() == 0, "recompiler: a page cleared by the list before it is wide");
    begin(A); camera(8, 8, 304, 224); CHECK(jit() == 1, "recompiler: the scene after that page is 4:3");
    begin(B); fill(); jit(); begin(B); image(P, 0, 0, 320, 120, 320); image(P, 0, 120, 320, 240, 320); CHECK(jit() == 1, "recompiler: a sky after a clear is a page");
    /* a title in pieces without a clear: after a picture with 3D it can be a sky, the second one is a page */
    begin(A); camera(8, 8, 304, 224); jit();
    begin(B); for (int y = 0; y < 240; y += 8) image(P, 0, y, 320, y + 8, 320); CHECK(jit() == 1, "recompiler: a sky in pieces is a page");
    begin(B); camera(8, 8, 304, 224); CHECK(jit() == 1, "recompiler: the 3D over it is 4:3");
    begin(A); for (int y = 0; y < 240; y += 8) image(P, 0, y, 320, y + 8, 320); CHECK(jit() == 1, "recompiler: the next sky in pieces is a page");
    begin(B); for (int y = 0; y < 240; y += 8) image(P, 0, y, 320, y + 8, 320); CHECK(jit() == 0, "recompiler: a title in pieces is wide");
    paint(P, 1);
    /* a scene's first picture has its background only, its 3D comes with the next: no single 4:3 picture between. Without 3D the next one is a page */
    for (int i = 0; i < 2; i++) {
        memset(&ws, 0, sizeof(ws)); begin(B); camera(0, 0, 320, 240); task(); ws_shown(&ws, B); begin(A); fill(); task(); ws_shown(&ws, A);
        far_ = 4000; begin(B); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); CHECK(task() == 1 && ws.s.geo == 0 && ws_shown(&ws, B) == 1, "a scene's first picture, 3D %d%%", ws.s.geo);
        far_ = i ? 4000 : -50; begin(A); image(P, 0, 0, 320, 240, 320); camera(0, 0, 320, 240); { int k = task(); CHECK(k == !i, "the picture after it (%d) has shape %d", i, k); } far_ = 0;
    }
    /* play painted over by an opaque rectangle, with 2D on it: a page. See-through, or not over the whole camera: play */
    for (int i = 0; i < 4; i++) {
        memset(&ws, 0, sizeof(ws)); begin(A); camera(0, 0, 320, 240); CHECK(task() == 1 && ws_shown(&ws, A) == 1, "play");
        begin(B); camera(0, 0, 320, 240); cmd(0xe3000a01u, 0); cmd(0xe200001cu, i == 1 ? 0x00504240 : i == 3 ? 0x0f0a4000 : 0x0c084000);
        cmd(0xf6000000u | (i == 2 ? 200u : 320u) << 14 | 240u << 2, 0); image(P, 0, 0, 100, 40, 320);
        { int k = task(); CHECK(k == (i == 1 || i == 2), "a picture painted over (%d) has shape %d", i, k); }
    }
    /* the 2D's task first, the camera's second: wide in both, from the second picture on before the camera is seen */
    begin(A); image(P, 0, 0, 100, 40, 320); task(); begin(A); camera(0, 0, 320, 240); CHECK(task() == 1, "the camera's own task is not wide");
    ws_shown(&ws, A);
    begin(B); image(P, 0, 0, 100, 40, 320); CHECK(task() == 1, "the 2D before the camera was drawn 4:3 again"); ws_shown(&ws, B);
    /* four quarters, a task each */
    memset(&ws, 0, sizeof(ws));
    for (int f = 0; f < 2; f++) {
        for (int i = 0, w; i < 4; i++) { begin(f ? B : A); camera(i % 2 * 160, i / 2 * 120, 160, 120); w = task(); CHECK(w == (f || i >= 1), "quarter %d of picture %d: %d", i, f, w); }
        ws_shown(&ws, f ? B : A);
    }
    /* a pause menu on the frozen scene: a copy of the last wide picture, smaller range (dimmed); then on another image */
    paint(B, 2);
    for (uint32_t i = 0; i < 320 * 240; i++) { int v = (ram[(B + 2 * i) / 4] >> (i & 1 ? 1 : 17) & 31) / 2; half(P + 2 * i, v << 11 | v << 6 | v << 1 | 1); }
    for (int i = 0; i < 3; i++) { begin(i & 1 ? A : C); image(P, 0, 0, 320, 240, 320); CHECK(task() == 1 && ws_shown(&ws, i & 1 ? A : C) == 1, "frozen scene, picture %d: 4:3", i); }
    paint(P, 6); begin(B); image(P, 0, 0, 320, 240, 320); CHECK(task() == 0, "another background after the frozen scene is wide");
    /* A game keeps a 320x240 background without the bright status bar. On
     * dark scenes a few white samples dominate the correlation. */
    {
        int16_t saved[WS_CELLS], shown[WS_CELLS];
        for (int i = 0; i < WS_CELLS; i++) {
            saved[i] = 12 + (i % 3) * 9;
            shown[i] = i < 12 ? 248 : saved[i];
        }
        CHECK(ws_like(saved, shown) < 0.85, "test HUD did not obscure the correlation");
        CHECK(ws_copy(saved, shown), "the same background without the HUD was lost");
        for (int i = 0; i < WS_CELLS / 4; i++) saved[i] = -1;
        CHECK(!ws_copy(saved, shown), "a partial page passed as a copy");
        for (int i = 0; i < WS_CELLS; i++) saved[i] = shown[i] = 0;
        saved[25] = shown[25] = 248;
        CHECK(!ws_copy(saved, shown), "a flat page with one shared mark passed as a copy");
    }
    memset(&ws, 0, sizeof(ws));
    begin(B); camera(0, 0, 320, 240); task(); ws_shown(&ws, B);
    for (uint32_t y = 0; y < 240; y++) for (uint32_t x = 0; x < 320; x++) {
        int v = 1 + x / 20 % 5;
        uint32_t at = 2 * (y * 320 + x);
        half(P + at, v << 11 | v << 6 | v << 1 | 1);
        half(B + at, y < 20 ? 0xffff : (v << 11 | v << 6 | v << 1 | 1));
    }
    for (int i = 0; i < 3; i++) {
        begin(i & 1 ? B : A); image(P, 0, 0, 320, 240, 320);
        CHECK(task() == 1 && ws_shown(&ws, i & 1 ? B : A) == 1, "missing HUD narrowed paused picture %d", i);
    }
    paint(P, 6); begin(C); image(P, 0, 0, 320, 240, 320);
    CHECK(task() == 0, "a new flat page stayed wide after a copied scene");
    /* a painted sheet a little deeper than a plane, to the sides of what the scissor shows (Star Fox 64's last page): 4:3; one short of them is a scene */
    for (int i = 0; i < 2; i++) {
        memset(&ws, 0, sizeof(ws)); begin(A); cmd(0xed000000u | 8u << 14 | 8u << 2, 312u << 14 | 232u << 2); camera(0, 0, 320, 240);
        for (int k = 0; k < 4; k++) { const int z = 100 + 5 * (k >> 1); half(0x100300 + 16 * k, (int)((k & 1 ? 1 : -1) * z * (i ? 0.85 : 0.955) * 0.7698 + (k & 1 ? 0.5 : -0.5))); half(0x100304 + 16 * k, -z); }
        { const int w = task(); CHECK(w == i, "a sheet to %s: %d (%.3f..%.3f, relief %.3f, deep %d)", i ? "85%" : "the visible sides", w, ws.s.xl, ws.s.xr, ws.s.relief, ws.s.deep); }
    }
    /* a backdrop of shading alone over the whole picture with a flat page on it (Robotron 64): wide, but 4:3 on a textured one, on the recompiler, on one with a hole, on corners alone, on one in another image and on a card */
    for (int i = 0; i < 10; i++) {
        memset(&ws, 0, sizeof(ws)); begin(A); page = 1; camera(0, 0, 320, 240); page = 0;
        for (int k = 0; k < 16; k++) { half(0x100400 + 16 * k, (int)lrint((k % 4 - 1.5) / 1.5 * 0.95 * 200 * 0.7698)); half(0x100402 + 16 * k, (int)lrint((k / 4 - 1.5) / 1.5 * 0.95 * 200 * 0.57735)); half(0x100404 + 16 * k, -200); }
        cmd(0xfcffffffu, i == 1 ? 0xfffcf87cu : 0xfffe793cu); cmd(0x01010020u, 0x100400);
        for (uint32_t k = 0; k < 9; k++) {
            const uint32_t q = 2 * (k / 3 * 4 + k % 3);
            if (i == 8) { if (!k) cmd(0x06000000u | 0u << 16 | 6u << 8 | 24u, 6u << 16 | 30u << 8 | 24u); continue; }
            if ((i == 4 && k == 4) || (i == 5 && (k % 3 == 1 || k / 3 == 1))) continue;
            cmd(0x06000000u | q << 16 | (q + 2) << 8 | (q + 8), (q + 2) << 16 | (q + 10) << 8 | (q + 8));
        }
        if (i >= 6 && i != 8) { cmd(0xff100000u | 319u, B); if (i == 9) { cmd(0x01010020u, 0x100400); cmd(0x06000208u, 0x00020a08u); } if (i != 6) cmd(0xff100000u | 319u, A); cmd(0xfcffffffu, 0xfffcf87cu); page = 1; camera(0, 0, 320, 240); page = 0; }     /* (7: and back, 9: with a piece of one there) */
        if (i == 3) { cmd(0xe3000a01u, 3u << 20); cmd(0xf6000000u | 320u << 14 | 240u << 2, 0); }     /* (filled over again: nothing of it is left) */
        { const int w = i == 2 ? jit() : task(); CHECK(w == (i == 0 || i == 7 || i == 9), "a page on a backdrop of shading (%d) has shape %d (shade %d plane %d)", i, w, ws.s.shade, ws.s.plane); }
    }
    memset(&ws, 0, sizeof(ws));
    /* a scene under water (Quake): the wide picture read back in strips of three lines, each a little further along; not one from another image */
    for (uint32_t i = 0, v = 1; i < 320 * 240; i++) { v = v * 1103515245u + 12345u; half(A + 2 * i, (int)(v >> 16 & 31) * 0x842 | 1); half(P + 2 * i, (int)(v >> 20 & 31) * 0x842 | 1); }
    for (int i = 0; i < 6; i++) {
        begin(A); camera(0, 0, 320, 240); CHECK(task() == 1, "the scene under water is 4:3");
        begin(B); for (int y = 0; y < 240; y += 3) { image(i < 3 ? A : P, 0, y, 320, y + 3, 320); ram[dlp / 4 - 3] += (uint32_t)(3 + y / 3 % 5) << 21; }
        { const int w = task(); CHECK(w == (i < 3), "%s in strips, picture %d: %d", i < 3 ? "that scene" : "another image", i, w); }
        ws_shown(&ws, B);
    }
    /* a loaded state: the shape saved with it, until a task says otherwise */
    memset(&ws, 0, sizeof(ws)); ws.last = 1; ws.hint = 1;
    CHECK(ws_shown(&ws, A) == 1, "a loaded wide picture is shown 4:3");
    begin(A); image(P, 0, 0, 320, 240, 320); CHECK(task() == 1, "the frozen scene of a loaded state is 4:3"); ws_shown(&ws, A);
    /* one camera through two doors, a scissor each: the picture is what they show together */
    for (int i = 0; i < 2; i++) {
        begin(B); cmd(0xed000000u | 10u << 14 | 10u << 2, 60u << 14 | 60u << 2); camera(0, 0, 320, 240);
        if (i) { cmd(0xed000000u | 40u << 14, 300u << 14 | 240u << 2); cmd(0x05000204u, 0); }
        memset(&ws, 0, sizeof(ws)); CHECK(task() == i, "a camera through %d door(s): %d cameras, %d%%", i + 1, ws.s.ncam, ws.s.cam);
    }
    /* four triangles in one command (F3DEXBG), and the game's own product in place of the microcode's (gSPForceMatrix) */
    begin(B); camera(0, 0, 320, 240); dlp -= 8; cmd(0x10000000u, 1u << 20 | 2u << 15); cmd(0xdf000000u, 0); memset(&ws, 0, sizeof(ws));
    CHECK(ws_task(&ws, ram_rd, 0, 0x1000, WS_F3DEXBG, -1) == 1 && ws.s.ncam == 1, "a camera's triangles, four to a command: %d cameras", ws.s.ncam);
    memset(&ws, 0, sizeof(ws)); CHECK(ws_task(&ws, ram_rd, 0, 0x1000, WS_F3DEX2, -1) == 0, "the same command is nothing in F3DEX2");
    begin(B); camera(0, 0, 320, 240); dlp = 0x1000 + 8 * 3; cmd(0xdc38000eu, 0x100000); cmd(0xdb0c0000u, 0x10000); cmd(0xd7000002u, 0); cmd(0x01004008u, 0x100300); cmd(0x05000204u, 0);
    memset(&ws, 0, sizeof(ws)); CHECK(task() == 1 && ws.s.ncam == 1, "a forced matrix with a camera: %d cameras", ws.s.ncam);
    for (int i = 0; i < 4; i++) { half(0x100006 + 8 * i, i == 3); half(0x100026 + 8 * i, 0); }
    memset(&ws, 0, sizeof(ws)); CHECK(ws_task(&ws, ram_rd, 0, 0x1000, WS_F3DEX2, -1) == 0 && ws.s.ncam == 0, "a forced flat matrix is a camera");
    CHECK(ws_kind_of("RSP Gfx ucode F3DEXBG     fifo 2.08  Yoshitaka") == WS_F3DEXBG, "Conker's microcode");
    CHECK(ws_kind_of("RSP Gfx ucode F3DEX       fifo 2.08  Yoshitaka") == WS_F3DEX2 && ws_kind_of("RSP Gfx ucode S2DEX  1.06 Yoshitaka") == WS_S2DEX1 && ws_kind_of("RSP Gfx ucode F3DEX.NoN 1.23") == WS_F3DEX && ws_kind_of("RSP SW Version: 2.0D, 04-01-96") == WS_F3D, "microcode names");
}
/* a task's RDP commands from the recompiler (wide_jit.h) */
static uint32_t fd[8192][2];
static unsigned nfd, fd_all, fd_open;                                    /* all: pairs fed; open: pairs the last command still wants */
static void jit_feed(const uint32_t *w, unsigned n)
{
    for (unsigned i = 0; i < n; i++, fd_all++) {
        if (nfd < 8192) { fd[nfd][0] = w[2 * i]; fd[nfd][1] = w[2 * i + 1]; nfd++; }
        fd_open = fd_open ? fd_open - 1 : wj_len[w[2 * i] >> 24 & 63] - 1u;
    }
    if (n >= 2048)
        CHECK(!fd_open, "a block of %u ends inside a command", n);
}
static void jit_tri(uint32_t *t, double x0, double y0, double x1, double y1, int lower)      /* half of an upright rectangle, texture step 1 texel a pixel */
{
    const int yh = (int)(y0 * 4), yl = (int)(y1 * 4);
    const double d = (x1 - x0) / (y1 - y0);
    memset(t, 0, 12 * 8);
    t[0] = 0x0a000000u | (lower ? 0u : 1u << 23) | (uint32_t)(yl & 0x3fff);
    t[1] = (uint32_t)((lower ? yh : yl) & 0x3fff) << 16 | (uint32_t)(yh & 0x3fff);
    t[2] = (uint32_t)(int32_t)(x1 * 65536); t[4] = (uint32_t)(int32_t)((lower ? x0 : x0) * 65536);
    t[5] = (uint32_t)(int32_t)((lower ? d : 0) * 65536); t[6] = (uint32_t)(int32_t)((lower ? x1 : x0) * 65536);
    t[7] = (uint32_t)(int32_t)((lower ? 0 : d) * 65536);
    t[8 + 2] = 32u << 16;                                                       /* DsDx 32.0 (S10.5) */
}
static void jit_tests(void)
{
    static uint32_t ram[1024];
    static const uint32_t head[][2] = { { 0xff10013f, 0x100000 }, { 0xed000000, 0x005003c0 }, { 0xef000cf0, 0x00504240 } };      /* 320 wide; whole picture; 1-cycle, point */
    uint32_t t[24];
    unsigned at;
    memset(&g_w2s, 0, sizeof(g_w2s)); memset(&g_wj, 0, sizeof(g_wj));
    g_wide_k = 49152; g_om_seen = g_cc_seen = g_wide2d_cur = g_sq2d = g_ortho_pending = g_om_restore = 0;
    g_wj.feed = jit_feed; g_wj.ram = (const uint8_t *)ram; nfd = 0;
    for (int i = 0; i < 3; i++) wj_add(head[i][0], head[i][1]);
    wj_add(0x24000000u | 200u << 14 | 60u << 2, 160u << 14 | 40u << 2); wj_add(0, 1024u << 16 | 1024u);                          /* a rectangle 160..200 */
    jit_tri(t, 200, 100, 240, 120, 1); for (int i = 0; i < 12; i++) wj_add(t[2 * i], t[2 * i + 1]);
    jit_tri(t, 200, 100, 240, 120, 0); for (int i = 0; i < 12; i++) wj_add(t[2 * i], t[2 * i + 1]);
    CHECK(nfd == 0, "commands went out before the end (%u)", nfd);
    wj_add(0x29000000u, 0);
    CHECK(nfd > 0 && g_wj.n == 0 && (fd[nfd - 1][0] >> 24 & 63) == 0x29, "a full sync sends what was kept (%u, %u left)", nfd, g_wj.n);
    for (at = 0; at < nfd && (fd[at][0] >> 24 & 63) != 0x24; at++) { }
    CHECK(at < nfd && (fd[at][1] >> 14 & 0x3ff) == 160 && (fd[at][0] >> 14 & 0x3ff) == 190, "rectangle 160..200 at %u..%u", fd[at][1] >> 14 & 0x3ff, fd[at][0] >> 14 & 0x3ff);
    for (at = 0; at < nfd && (fd[at][0] >> 24 & 63) != 0x0a; at++) { }
    CHECK(at < nfd && g_wj.tris == 2, "flat triangles squeezed: %lu", g_wj.tris);
    if (at < nfd) {
        const int32_t xh = (int32_t)fd[at + 2][0], xl = (int32_t)fd[at + 1][0];
        const uint32_t dx = (fd[at + 5][0] & 0xffff0000u) | fd[at + 7][0] >> 16;
        CHECK(abs(xh - 190 * 65536) < 8 && abs(xl - 220 * 65536) < 8, "triangle edges %.3f %.3f", xh / 65536.0, xl / 65536.0);
        CHECK(abs((int32_t)dx - (int32_t)(32.0 / 0.75 * 65536)) < 64, "texture step %.4f", (int32_t)dx / 65536.0);
    }
    /* from side to side: a fade stays; one with depth or perspective (the world's) too */
    nfd = 0;
    jit_tri(t, 0, 0, 320, 240, 1); for (int i = 0; i < 12; i++) wj_add(t[2 * i], t[2 * i + 1]);
    jit_tri(t, 0, 0, 320, 240, 0); for (int i = 0; i < 12; i++) wj_add(t[2 * i], t[2 * i + 1]);
    wj_add(0x29000000u, 0);
    CHECK(nfd == 25 && g_wj.tri_kept == 2 && !memcmp(fd[12], t, sizeof(t)), "a fade kept: %u out, %lu", nfd, g_wj.tri_kept);
    nfd = 0;
    wj_add(0xef080cf0, 0x00504240);
    jit_tri(t, 200, 100, 240, 120, 1); for (int i = 0; i < 12; i++) wj_add(t[2 * i], t[2 * i + 1]);
    wj_flush();
    CHECK(nfd == 13 && !memcmp(fd[1], t, sizeof(t)) && g_wj.tris == 2, "a perspective triangle stays (%u out)", nfd);
    /* a flat top, its long side upright on the right: the corner the short sides share is the far left (Ocarina's beating heart: one half moved, the other not) */
    jit_tri(t, 44, 20, 56, 31, 1); t[4] = 56u << 16; t[5] = 0; t[2] = 44u << 16; t[3] = (uint32_t)(int32_t)(12.0 / 11 * 65536); t[6] = 56u << 16; t[7] = 0;
    { const struct wide2d_piece p = wj_box(t); CHECK(p.l == 44 * 4 && abs(p.r - 56 * 4) <= 1 && p.t == 80 && p.b == 124, "a flat-topped triangle is %d..%d", p.l, p.r); }
    /* on a rectangle that was squeezed: a needle follows it, but not what a camera drew (NBA Live 99's team badges): W changes over it, along x or y */
    for (int deep = 0; deep < 5; deep++) {
        nfd = 0;
        wj_add(0x24000000u | 200u << 14 | 60u << 2, 160u << 14 | 40u << 2); wj_add(0, 1024u << 16 | 1024u);
        jit_tri(t, 170, 44, 190, 56, 1); t[8 + 1] = 0x7fff0000u;
        t[8 + 3] = deep == 1 ? 7u << 16 : deep == 2 ? 0xfff90000u : 0;
        t[8 + 11] = deep == 3 ? 7u << 16 : 0; t[8 + 7] = deep == 4 ? 16u << 16 : 0;         /* (4: a rounding's trace) */
        for (int i = 0; i < 12; i++) wj_add(t[2 * i], t[2 * i + 1]);
        wj_add(0x29000000u, 0);
        for (at = 0; at < nfd && (fd[at][0] >> 24 & 63) != 0x0a; at++) { }
        CHECK(at < nfd && !memcmp(fd[at], t, sizeof(t)) == (deep > 0 && deep < 4), "a triangle on a squeezed rectangle, W %d", deep);
    }
    /* the same with the perspective off: a flat picture is squeezed, bubbles a camera drew are not (Indiana Jones) */
    for (int deep = 0; deep < 2; deep++) {
        nfd = 0;
        wj_add(0xef000cf0, 0x00504240);
        jit_tri(t, 170, 44, 190, 56, 1); t[8 + 1] = 0x7fff0000u; t[8 + 3] = deep ? 7u << 16 : 0;
        for (int i = 0; i < 12; i++) wj_add(t[2 * i], t[2 * i + 1]);
        wj_add(0x29000000u, 0);
        for (at = 0; at < nfd && (fd[at][0] >> 24 & 63) != 0x0a; at++) { }
        CHECK(at < nfd && (!memcmp(fd[at], t, sizeof(t))) == deep, "a flat triangle, W %d", deep);
    }
    /* N64_WIDE_PANEL: with the perspective on, one drawn while the picture's flat projection is loaded is squeezed (Cruis'n Exotica's clock), the
     * world's before it isn't, nor one a camera drew; it holds over a flush, and off nothing changes */
    for (int on = 0; on < 2; on++) {
        static const uint32_t flat[16] = { 0x00000000, 0, 0x0000ffff, 0, 0, 0xffff0000, 0xffff0001, 0x00000001, 0x01990000, 0, 0x0000fddf, 0, 0, 0xfae10000, 0, 0 };
        uint32_t cam[16]; memcpy(cam, flat, sizeof(cam)); cam[5] = 0xffffffff;
        CHECK(wj_is_picture(flat) && !wj_is_picture(cam), "the picture's flat projection: %d, a camera: %d", wj_is_picture(flat), wj_is_picture(cam));
        nfd = 0; g_wide_panel = on; g_wj.on = 1; g_wj.nmk = 0; g_wj.mk0 = 0; g_wj.nsq = 0;
        wj_add(0xef080cf0, 0x00504240);
        for (int k = 0; k < 4; k++) {
            if (k == 1 || k == 3) wj_mark(k == 1);
            jit_tri(t, 170, 44 + 40 * k, 190, 56 + 40 * k, 1); t[8 + 1] = 0x7fff0000u;      /* (clear of the others: one on a squeezed piece follows it) */
            for (int i = 0; i < 12; i++) wj_add(t[2 * i], t[2 * i + 1]);
            if (k == 1) wj_flush();
        }
        wj_add(0x29000000u, 0);
        for (int k = 0, n = 0; k < (int)nfd; k++)
            if ((fd[k][0] >> 24 & 63) == 0x0a) { jit_tri(t, 170, 44 + 40 * n, 190, 56 + 40 * n, 1); t[8 + 1] = 0x7fff0000u; CHECK(!memcmp(fd[k], t, sizeof(t)) == !(on && (n == 1 || n == 2)), "panel %d, triangle %d", on, n); n++; k += 11; }
        g_wide_panel = g_wj.on = 0;
    }
    wj_add(0xef080cf0, 0x00504240); wj_flush();
    /* a rectangle drawn as an untextured triangle command right after a scissor: only a line where a line microcode runs. Elsewhere it stays 10..220,
     * and the scissor with it. The microcode can change in the middle of what is kept. */
    for (int k = 0; k < 4; k++) {                       /* 0 another microcode, 1 a line one, 2 changed to a line one before it, 3 back from one */
        static const uint32_t box[8] = { 0x08800190, 0x00640064, 0x00dc0000, 0, 0x000a0000, 0, 0x00dc0000, 0 };
        const int line = k == 1 || k == 2;
        const unsigned long was = g_wj.lines;
        nfd = 0; g_wj.on = 1; g_wj.nln = 0; g_wj.ln0 = k == 1 || k == 3; g_wj.cam = ~0u;
        wj_add(0xef000cf0, 0x00504240);
        if (k == 2) wj_text(1);
        if (k == 3) wj_text(0);
        wj_add(0xed000000, 0x005003c0);
        for (int i = 0; i < 4; i++) wj_add(box[2 * i], box[2 * i + 1]);
        wj_add(0x29000000u, 0);
        for (at = 0; at < nfd && (fd[at][0] >> 24 & 63) != 0x08; at++) { }
        CHECK(at + 4 <= nfd && !memcmp(fd[at], box, sizeof(box)) == !line && g_wj.lines - was == (unsigned)line, "an untextured rectangle, microcode %d: x %.2f..%.2f", k,
              (int32_t)fd[at + 2][0] / 65536.0, (int32_t)fd[at + 1][0] / 65536.0);
        CHECK(g_wj.ln0 == line && !g_wj.nln, "the microcode after a flush, %d: %d", k, g_wj.ln0);
        g_wj.on = 0; g_wj.ln0 = 0;
    }
    wj_add(0xef080cf0, 0x00504240); wj_flush();
    /* a task that ends inside a command: its start goes out, the rest straight on */
    nfd = 0;
    for (int i = 0; i < 5; i++) wj_add(t[2 * i], t[2 * i + 1]);
    wj_end();
    CHECK(nfd == 5 && g_wj.need == 7 && !g_wj.n, "a part of a command: %u out, %u to come", nfd, g_wj.need);
    /* a long picture: blocks of whole commands, nothing lost */
    fd_open = 0; fd_all = 0; g_wj.need = 0; nfd = 0;
    for (int k = 0; k < 4000; k++) for (int i = 0; i < 12; i++) wj_add(t[2 * i], t[2 * i + 1]);
    wj_add(0x29000000u, 0);
    CHECK(fd_all == 48001 && !fd_open, "a long picture: %u pairs of 48001", fd_all);
    /* a needle (no texture) on a dial that moved goes with it; one beside it stays */
    nfd = 0;
    for (int i = 0; i < 3; i++) wj_add(head[i][0], head[i][1]);
    wj_add(0x24000000u | 260u << 14 | 200u << 2, 200u << 14 | 140u << 2); wj_add(0, 1024u << 16 | 1024u);
    jit_tri(t, 220, 150, 240, 170, 1); t[0] = (t[0] & 0xffffffu) | 0x08000000u; for (int i = 0; i < 4; i++) wj_add(t[2 * i], t[2 * i + 1]);
    jit_tri(t, 40, 150, 60, 170, 1); t[0] = (t[0] & 0xffffffu) | 0x08000000u; for (int i = 0; i < 4; i++) wj_add(t[2 * i], t[2 * i + 1]);
    at = (unsigned)g_wj.tri_on;
    wj_add(0x29000000u, 0);
    CHECK(g_wj.tri_on == at + 1, "a needle on its dial: %lu", g_wj.tri_on - at);
    /* a shade a camera drew over the whole 4:3 picture (one colour, see-through, no depth written) stops short of the sides once squeezed: it is
     * widened back to them, its depth's step with it; one that isn't in the middle, doesn't reach the top, or writes depth stays */
    for (int k = 0; k < 4; k++) {
        const double x0 = k == 1 ? 30 : 38, x1 = k == 1 ? 274 : 282, y0 = k == 2 ? 20 : -4;
        nfd = 0;
        wj_add(head[0][0], head[0][1]); wj_add(head[1][0], head[1][1]); wj_add(0xef080cf0u, k == 3 ? 0x00504260u : 0x00504240u);
        jit_tri(t, x0, y0, x1, 244, 1); t[0] = (t[0] & 0xffffffu) | 0x0d000000u;
        for (int i = 8; i < 24; i++) t[i] = 0;
        wj_add(t[0], t[1]); wj_add(t[2], t[3]); wj_add(t[4], t[5]); wj_add(t[6], t[7]);
        for (int i = 8; i < 24; i += 2) wj_add(0, 0);
        wj_add(0x10000000u, 0x00040000u); wj_add(0, 0);
        wj_add(0x29000000u, 0);
        for (unsigned i = 0; i + 14 <= nfd; i++)
            if ((fd[i][0] >> 24 & 63) == 0x0d) {
                uint32_t v[28];
                for (int j = 0; j < 14; j++) { v[2 * j] = fd[i + j][0]; v[2 * j + 1] = fd[i + j][1]; }
                const struct wide2d_piece a = wj_box(v);
                if (!k) CHECK(a.l <= 8 && a.r >= 1272 && v[25] == 0x00030000u, "a shade: %d..%d, depth step %08x", a.l, a.r, v[25]);
                else CHECK(v[4] == t[4] && v[6] == t[6] && v[25] == 0x00040000u, "not a shade %d: %d..%d", k, a.l, a.r);
                at = 0x5ade;
            }
        CHECK(at == 0x5ade, "the shade %d went out", k); at = 0;
    }
    /* a message box cleared in fill mode, and letters in it */
    nfd = 0;
    wj_add(head[0][0], head[0][1]); wj_add(head[1][0], head[1][1]); wj_add(0xef300cf0u, 0);
    wj_add(0xf6000000u | 250u << 14 | 160u << 2, 70u << 14 | 60u << 2);
    wj_add(0xef000cf0u, 0x00504240u);
    for (unsigned k = 0; k < 5; k++) { wj_add(0x24000000u | (90 + 12 * k) << 14 | 90u << 2, (80 + 12 * k) << 14 | 80u << 2); wj_add(0, 1024u << 16 | 1024u); }
    wj_add(0x29000000u, 0);
    for (at = 0; at < nfd && (fd[at][0] >> 24 & 63) != 0x36; at++) { }
    CHECK(at < nfd && (fd[at][1] >> 14 & 0x3ff) == 93 && (fd[at][0] >> 14 & 0x3ff) == 227, "a message box 70..250 at %u..%u", fd[at][1] >> 14 & 0x3ff, fd[at][0] >> 14 & 0x3ff);
    /* a sky of two pictures side by side, each in strips (V-Rally 99), and a row of icons that doesn't reach the sides */
    for (int far_ = 0; far_ < 2; far_++) {
        const unsigned long sq = g_w2.rect_sq;
        wj_add(head[0][0], head[0][1]); wj_add(head[1][0], head[1][1]); wj_add(head[2][0], head[2][1]);
        for (unsigned c = 0; c < 2; c++) {
            wj_add(0x3f10013fu, 0x200000u);               /* (the same image, set again for each) */
            for (unsigned k = 0; k < 5; k++) {
                const unsigned l = c ? 144 : far_ ? 40 : 0, r = c ? far_ ? 280 : 327 : 143;
                wj_add(0x35000000u, 0);
                wj_add(0x24000000u | (r * 4 + 3) << 12 | (k * 13 + 12) << 2, l << 14 | (k * 13) << 2); wj_add(0, 1024u << 16 | 1024u);
            }
        }
        wj_add(0x29000000u, 0);
        CHECK(g_w2.rect_sq - sq == (far_ ? 10u : 0u), "side by side backgrounds, %d: %lu squeezed", far_, g_w2.rect_sq - sq);
    }
    memset(&g_w2s, 0, sizeof(g_w2s)); g_om_seen = g_cc_seen = 0;
}

/* a painted board of 6 x 2 tiles packed the plain way, at 0x100 of a small cartridge; then the same with addresses that lead off it */
static uint8_t *b_rom; static uint32_t b_size;
const uint8_t *joey64_cart_rom(uint32_t *size, uint32_t *ram) { *size = b_size; *ram = 0x800000; return b_rom; }
static void boards(void)
{
    enum { B = 0x100, N = 12, LEN = 8 + 0x1800 + 0x300, HEAD = 0x80, TILES = HEAD + 32 };
    static uint32_t rom[(B + TILES + N * LEN) / 4], px[0x600];
    uint32_t *ram = (uint32_t *)calloc(2, 0x400000), *q = rom + B / 4;
    struct wide_cpu *cpu = (struct wide_cpu *)malloc(sizeof(*cpu));
    b_rom = (uint8_t *)rom; b_size = sizeof(rom);
    q[0] = N + 2; q[1] = HEAD; q[2] = HEAD + 16;
    for (int i = 0; i <= N; i++) q[3 + i] = TILES + (uint32_t)i * LEN;
    q[HEAD / 4] = 64; q[HEAD / 4 + 1] = 48; q[HEAD / 4 + 2] = 6; q[HEAD / 4 + 3] = 2; q[HEAD / 4 + 4] = 0x4856512du;
    for (uint32_t i = 0; i < N; i++) {
        uint32_t *w = q + (TILES + i * LEN) / 4;
        *w++ = 3; *w++ = 0x1800;
        for (uint32_t k = 0; k < 0x600; k++) { if (!(k & 7)) *w++ = ~0u; *w++ = (i + 1) << 16 | k; }
    }
    /* the game: the painting's address at 0x1000, shown, one tile unpacked */
    putenv("N64_WIDE_BOARD=80000400/80001000/80002000/1");
    ram[0x1008 / 4] = 0x10000; ram[0x2000 / 4] = 0x10001; ram[0x2004 / 4] = 0x80003000u;
    #define SHOWN(base) (ram[0x1000 / 4] = (base), wide_board_start(), wide_board_now(ram))
    #define TILE(base, n) wb_unpack(cpu, (uint8_t *)ram, b_rom, b_size, base, 1, 0x80000400u, n, px, NULL)
    CHECK(SHOWN(B) == 1 && g_b->cols == 6 && g_b->rows == 2 && g_b->tables == 1, "a good board isn't taken");
    for (uint32_t i = 1; i <= N; i++) {
        int ok = TILE(B, i);
        for (uint32_t k = 0; ok && k < 0x600; k++) ok = px[k] == (i << 16 | k);
        CHECK(ok, "tile %u isn't right", i);
    }
    /* the painting's address */
    { const uint32_t bad[] = { 0, 4, B + 1, B + 2, b_size - 8, b_size - 4, b_size - 1, b_size, b_size + 4, 0x7ffffffcu, 0x80000000u, 0xfffffff0u, 0xfffffff8u, 0xfffffffcu, 0xffffffffu };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        CHECK(!SHOWN(bad[i]), "a board at %08x is taken", bad[i]);
        for (uint32_t n = 1; n <= N; n++) CHECK(!TILE(bad[i], n), "a board at %08x: tile %u is unpacked", bad[i], n);
        g_b = g_wbset; CHECK(!wb_painting(ram, b_rom, b_size), "a painting at %08x is taken", bad[i]);
        ram[0x1000 / 4] = B; CHECK(wb_painting(ram, b_rom, b_size), "the board isn't taken again after %08x", bad[i]);
        ram[0x1000 / 4] = bad[i]; CHECK(!wb_painting(ram, b_rom, b_size), "%08x is taken for the board before it", bad[i]);
    } }
    /* every offset of its table: past the end, and so far that 32 bits come round to the cartridge */
    for (uint32_t i = 1; i <= N + 3; i++) {
        const uint32_t was = q[i], v[] = { b_size - B + 4, 0x7fffff00u, 0xfffffff8u, 0u - B, 0u - B + 0x80 };
        for (unsigned k = 0; k < sizeof(v) / sizeof(*v); k++) {
            q[i] = v[k];
            CHECK(!SHOWN(B), "offset %u as %08x: the board is taken", i, v[k]);
            for (uint32_t n = 1; n <= N; n++) if (n + 2 == i || n + 3 == i) CHECK(!TILE(B, n), "offset %u as %08x: tile %u is unpacked", i, v[k], n);
        }
        q[i] = was;
    }
    /* a cartridge cut short: a board is taken only whole */
    for (uint32_t s = b_size; s > 0; s -= s > 999 ? 997 : s) { b_size = s; CHECK(SHOWN(B) == (s == sizeof(rom)), "a cartridge of %u bytes", s); }
    b_size = 0; CHECK(!SHOWN(0) && !SHOWN(B) && !SHOWN(0xfffffffcu), "no cartridge");
    wide_board_stop(); free(ram); free(cpu);
}

/* the rules set for a game: N64_WIDE_BAR=2 (a frame in low strips, a wipe in columns), N64_WIDE_PART (a player's part of the picture) */
/* a list for N64_WIDE_LOAD: a rectangle 160..200 drawn into the panel's image, then the panel copied over the whole width; the right side the rectangle went out with */
static int panel_right(uint32_t panel, int copied)
{
    unsigned at;
    memset(&g_w2s, 0, sizeof(g_w2s));
    g_wide2d_cur = 0; nfd = 0;
    wj_add(0xff10013fu, 0x100000); wj_add(0xed000000u, 0x005003c0u); wj_add(0xef000cf0u, 0x00504240u);
    wj_add(0xff10013fu, panel);
    wj_add(0x24000000u | 200u << 14 | 60u << 2, 160u << 14 | 40u << 2); wj_add(0, 1024u << 16 | 1024u);
    wj_add(0xff10013fu, 0x100000);
    if (copied) {
        wj_add(0xfd10013fu, panel);
        wj_add(0x24000000u | 320u << 14 | 240u << 2, 200u << 2); wj_add(0, 1024u << 16 | 1024u);
    }
    wj_add(0x29000000u, 0);
    for (at = 0; at < nfd && (fd[at][0] >> 24 & 63) != 0x24; at++) { }
    return at < nfd ? (int)(fd[at][0] >> 14 & 0x3ff) : -1;
}
/* A state is loaded whose panel is at another place: the old address says nothing, the new one counts from its first list, drawn to before it is copied. */
static void panel_loads(void)
{
    int plain, in;
    memset(&g_wj, 0, sizeof(g_wj)); g_wj.feed = jit_feed; g_wide_k = 49152; g_om_seen = g_cc_seen = g_sq2d = g_ortho_pending = g_om_restore = 0;
    g_wide_load = 1;
    plain = panel_right(0x200000, 0);
    in = panel_right(0x200000, 1);
    CHECK(in == 200 && plain == 190, "a piece of a panel ends at %d, one of an unknown image at %d", in, plain);
    CHECK(wj_panel(0x200000) && panel_right(0x200000, 0) == in, "the panel is known in the next list");
    wj_forget();
    CHECK(!wj_panel(0x200000) && !g_wj.own && !g_wj.tim && panel_right(0x200000, 0) == plain, "after a load the old panel is forgotten");
    CHECK(panel_right(0x300000, 1) == in, "after a load the new panel counts from its first list");
    CHECK(!wj_panel(0x200000) && wj_panel(0x300000), "after a load only the new panel is known");
    g_wide_load = 0; wj_forget();
    panel_right(0x200000, 1);
    CHECK(!wj_panel(0x200000), "without N64_WIDE_LOAD no panel is looked for");
    memset(&g_wj, 0, sizeof(g_wj)); g_wide2d_cur = 0;
}
static void game_rules(void)
{
    const uint32_t step = 1024u << 16 | 1024u;
    for (int on = 0; on < 2; on++) {
        memset(&g_w2s, 0, sizeof(g_w2s));
        g_wide_k = 49152; g_wide2d_cur = g_om_seen = 1; g_cc_seen = g_sq2d = g_ortho_pending = g_om_restore = 0; g_omh = 0xef000000u | 2u << 12;
        wide2d_pass(0, capture, 0xff10013fu, 0x100000); wide2d_pass(0, capture, 0xed000000u, 0x005003c0u);
        g_wide_bar = on ? 2 : 0; ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | 1280u << 12 | 100u, 0u << 12 | 64u, 0, step, 0, 0, 0);            /* 0..320 wide, 9 lines high */
        CHECK(ncap && ((cap[0][0] >> 12 & 0xfff) == 1280 && !(cap[0][1] >> 12 & 0xfff)) == !on, "a strip from side to side, rule %d: %u..%u", on, cap[0][1] >> 12 & 0xfff, cap[0][0] >> 12 & 0xfff);
        ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | 1280u << 12 | 960u, 0, 0, step, 0, 0, 0);                         /* all of the picture stays */
        CHECK(ncap && (cap[0][0] >> 12 & 0xfff) == 1280 && !(cap[0][1] >> 12 & 0xfff), "a whole picture, rule %d: %u..%u", on, cap[0][1] >> 12 & 0xfff, cap[0][0] >> 12 & 0xfff);
        ncap = 0;
        uint32_t f0 = 0xf6000000u | 608u << 12 | 960u, f1 = 576u << 12; wide2d_fill(&f0, &f1);       /* a column 144..152, clear of the sides, top to bottom */
        CHECK(((f1 >> 12 & 0xfff) == 576) == on, "a column of a wipe, rule %d: from %u", on, f1 >> 12 & 0xfff);
    }
    g_wide_bar = 0;
    for (int kind = 0; kind < 4; kind++) {              /* a shade over all a camera 287 wide shows; one with a texture; one that ends short of the view; one before the 3D */
        memset(&g_w2s, 0, sizeof(g_w2s)); g_wide2d_cur = 1;
        g_w2s.vp_sx = 574; g_w2s.vp_tx = 640; g_w2s.vp_sy = 424; g_w2s.vp_ty = 480;
        wide2d_pass(0, capture, 0xff10013fu, 0x100000); wide2d_pass(0, capture, 0xed000000u, 0x005003c0u);
        g_wide2d_cur = kind != 3; g_w2s.world = 0;
        ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | 1208u << 12 | 904u, (kind == 2 ? 120u : 72u) << 12 | 56u, 0, kind == 1 ? step : 0, 0, 0, 0);
        int at = 0;
        while (at < ncap - 1 && cap[at][0] >> 24 != 0xe4) at++;
        const int l = cap[at][1] >> 12 & 0xfff, r = cap[at][0] >> 12 & 0xfff;
        CHECK(ncap && (l == 72 && r == 1208) == !kind, "a shade as wide as the view, kind %d: %d..%d", kind, l, r);
    }
    for (int on = 0; on < 2; on++) {
        memset(&g_w2s, 0, sizeof(g_w2s)); g_wide2d_cur = 1;
        wide2d_pass(0, capture, 0xff10013fu, 0x100000); wide2d_pass(0, capture, 0xed000000u | 640u << 12, 0x005001e0u);     /* the right upper quarter */
        g_wide_part = on; ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | 1000u << 12 | 200u, 920u << 12 | 120u, 0, step, 0, 0, 0);         /* 230..250, its centre 240 is the quarter's */
        int at = 0;
        while (at < ncap - 1 && cap[at][0] >> 24 != 0xe4) at++;
        const int l = cap[at][1] >> 12 & 0xfff, r = cap[at][0] >> 12 & 0xfff;
        CHECK(ncap && (abs(l + r - 1920) <= 4) == on && abs(r - l - 60) <= 2, "in the middle of a quarter, rule %d: %d..%d", on, l, r);
    }
    g_wide_part = 0;
    for (int on = 0; on < 2; on++) {
        memset(&g_w2s, 0, sizeof(g_w2s)); g_wide2d_cur = 1;
        wide2d_pass(0, capture, 0xff10013fu, 0x100000); wide2d_pass(0, capture, 0xed000000u, 0x005003c0u);
        g_wide_tiny = on; ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | 1056u << 12 | 88u, 1044u << 12 | 64u, 0, step, 0, 0, 0);          /* a digit 261..264 */
        int at = 0;
        while (at < ncap - 1 && cap[at][0] >> 24 != 0xe4) at++;
        const int l = cap[at][1] >> 12 & 0xfff, r = cap[at][0] >> 12 & 0xfff;
        CHECK((r - l == 12 && !(l & 3) && abs(l + r - 1895) <= 4) == on, "a small digit, rule %d: %d..%d", on, l, r);
    }
    g_wide_tiny = 0;
}
/* A task run again for an in-between picture (wide_replay.h): the next real task goes by the last real one, and the replay by what the real task went by.
 * Mario Tennis shows 304 of its image's 384 columns (centre 152); a replay that rolled the history left the whole image's (192). */
static void replays(void)
{
    struct wide_replay *from = NULL, *none = NULL;
    static struct wide2d_state had;
    struct wide2d_win w, r;
    int d = 0;
    game(384, 0, 8, 304, 232);
    g_wide_on = 0;
    CHECK(!armlet_wide_replay_take(&none) && !none, "N64_WIDE off: something was made");
    g_wide_on = 49152;
    g_w2s.pn[0].pair = 5; g_w2s.pn[0].age = 1; g_wide_down = 0; g_prod = 7;
    had = g_w2s;
    g_wide_box = 0.75; g_wide_shape = 1.8; g_wide_dma16 = 1;
    CHECK(armlet_wide_replay_take(&from) && from, "nothing taken");
    g_wide_box = 1; g_wide_shape = 0; g_wide_dma16 = 0;                       /* (the letterbox has ended since) */
    /* the real task: it draws in the picture's columns and leaves its own history */
    wide2d_task_begin();
    w = wide2d_window();
    CHECK(w.l == 0 && w.r == 1216, "the real task's window %d..%d", w.l, w.r);
    cimg(384); scissor(0, 8, 304, 232); mode(0); fillrect(0, 8, 304, 232);
    {
        static struct wide2d_state real;
        real = g_w2s;
        for (int n = 0; n < 3; n++) {
            armlet_wide_replay_begin(from);
            CHECK(!memcmp(&g_w2s, &had, sizeof(had)), "replay %d doesn't start where its task did", n);
            CHECK(g_wide_box == 0.75 && g_wide_shape == 1.8 && g_wide_dma16 == 1, "replay %d judges its cameras by another letterbox than its task did", n);
            wide2d_task_begin();
            r = wide2d_window();
            CHECK(r.l == w.l && r.r == w.r && r.c == w.c, "replay %d: window %d..%d, its task's was %d..%d", n, r.l, r.r, w.l, w.r);
            cimg(384); scissor(0, 0, 384, 240); mode(0); fillrect(0, 0, 384, 240);
            g_wide_k = 0; g_wide_down = 1; g_prod = -3; g_om_restore = 1; g_mp_x[2] = 9; g_ws_cam = 3;
            armlet_wide_replay_end();
        }
        CHECK(!memcmp(&g_w2s, &real, sizeof(real)), "a replay changed the 2D history");
        CHECK(g_wide_box == 1 && !g_wide_shape && !g_wide_dma16, "a replay changed the letterbox");
        CHECK(g_wide_k == 49152 && !g_wide_down && g_prod == 7 && !g_mp_x[2] && !g_ws_cam, "a replay changed what is kept beside it");
        CHECK(g_w2s.pn[0].pair == 4 && g_w2s.pn[0].age == 2, "a replay aged the panels: %d, %d", g_w2s.pn[0].pair, g_w2s.pn[0].age);
    }
    wide2d_task_begin();
    w = wide2d_window();
    CHECK(w.l == 0 && w.r == 1216 && w.c == 608 && wide2d_inset(768, 368, &d) == 1 && d == 60, "after replays: %d..%d, centre %d, moved %d", w.l, w.r, w.c, d);
    free(from);
    memset(&g_w2s, 0, sizeof(g_w2s));
    g_prod = 0;
}
/* a camera a microcode without a native build saves and loads again: squeezed once, also where the letterbox's shape takes in the squeezed one */
static void dma_twice(void)
{
    static const double shape[] = { 0, 1.752, 1.7644, 16 / 9., 1.796407, 1.82 };
    const int32_t was = g_wide_k;
    for (int s = 0; s < 6; s++)
        for (int bal = 0; bal < 2; bal++) {
            struct f3d_mtx p; uint32_t a[16], b[16]; double as0, as1;
            persp(&p, 45, 4.f / 3, 100, 12800, 1);
            for (int i = 0; i < 16; i++) { const int16_t *h = &p.i[0][0]; const uint16_t *f = &p.f[0][0]; a[i] = i < 8 ? (uint32_t)(uint16_t)h[i * 2] << 16 | (uint16_t)h[i * 2 + 1] : (uint32_t)f[(i - 8) * 2] << 16 | f[(i - 8) * 2 + 1]; }
            memset(&g_wide_ours, 0, sizeof(g_wide_ours));
            g_wide_k = g_wide_on = 49152; g_wide_shape = shape[s]; g_wide_dma16 = 0; g_wide_dma_bal = 0; g_wide_dma_n = 0; g_ws_seen = 0;
            as0 = (int32_t)((a[0] & 0xffff0000u) | a[8] >> 16);
            armlet_wide_dma(a);
            as1 = (int32_t)((a[0] & 0xffff0000u) | a[8] >> 16);
            CHECK(fabs(as1 / as0 - 0.75) < 0.001 && g_wide_dma_n == 1 && g_wide_dma_bal == -1, "a first load under a letterbox of %g: x times %g, %lu squeezed", shape[s], as1 / as0, g_wide_dma_n);
            memcpy(b, a, 64);
            if (bal) { g_wide_dma16 = 1; g_wide_dma_bal = 8; }
            g_ws_seen = 0;
            for (int i = 0; i < 40; i++) armlet_wide_dma(b);
            CHECK(!memcmp(a, b, 64) && g_wide_dma_n == 1 && g_wide_dma_bal == (bal ? 8 : -1) && g_ws_seen == 3, "loaded again under a letterbox of %g: %s, %lu squeezed, balance %d, seen %d", shape[s], memcmp(a, b, 64) ? "changed" : "the same", g_wide_dma_n, g_wide_dma_bal, g_ws_seen);
            g_ws_seen = 0; g_wide_k = 0; armlet_wide_dma(b);    /* (in a picture drawn at 4:3: the next one is wide) */
            CHECK(!memcmp(a, b, 64) && g_wide_dma_n == 1 && g_wide_dma_bal == (bal ? 8 : -1) && g_ws_seen == 3, "loaded again in a 4:3 picture under a letterbox of %g: seen %d", shape[s], g_ws_seen);
            g_wide_k = g_wide_on;
            for (int i = 0; i < 33; i++) {              /* (others since: the last 32 are known) */
                persp(&p, 46 + i, 4.f / 3, 100, 12800, 1);
                for (int j = 0; j < 16; j++) { const int16_t *h = &p.i[0][0]; const uint16_t *f = &p.f[0][0]; b[j] = j < 8 ? (uint32_t)(uint16_t)h[j * 2] << 16 | (uint16_t)h[j * 2 + 1] : (uint32_t)f[(j - 8) * 2] << 16 | f[(j - 8) * 2 + 1]; }
                g_wide_dma16 = 0; g_wide_dma_bal = 0;
                armlet_wide_dma(b); memcpy(a, b, 64); armlet_wide_dma(b);
                CHECK(!memcmp(a, b, 64), "camera %d loaded again: changed", i);
            }
        }
    {                                                   /* a letterbox's own camera, new: squeezed */
        struct f3d_mtx p; uint32_t a[16]; int32_t x;
        persp(&p, 45, 1.765f, 100, 12800, 1);
        for (int j = 0; j < 16; j++) { const int16_t *h = &p.i[0][0]; const uint16_t *f = &p.f[0][0]; a[j] = j < 8 ? (uint32_t)(uint16_t)h[j * 2] << 16 | (uint16_t)h[j * 2 + 1] : (uint32_t)f[(j - 8) * 2] << 16 | f[(j - 8) * 2 + 1]; }
        memset(&g_wide_ours, 0, sizeof(g_wide_ours)); g_wide_shape = 1.7644; g_wide_dma16 = 0; g_wide_dma_bal = 0;
        x = (int32_t)((a[0] & 0xffff0000u) | a[8] >> 16);
        armlet_wide_dma(a);
        CHECK(fabs((double)(int32_t)((a[0] & 0xffff0000u) | a[8] >> 16) / x - 0.75) < 0.001, "a letterbox's own camera, new, is not squeezed");
        memset(a, 0, sizeof(a)); g_ws_seen = 0; armlet_wide_dma(a);
        CHECK(!g_ws_seen, "64 bytes of nothing were taken for a camera");
    }
    memset(&g_wide_ours, 0, sizeof(g_wide_ours));
    g_wide_k = was; g_wide_shape = 0; g_wide_dma16 = 0; g_wide_dma_bal = 0; g_ws_seen = 0;
}
/* the shape of a picture whose lists are not read (wide_still.h): f3d.c's armlet_wide_task and joey64_wide_shape_set around it */
static uint32_t still_ram[0x200000];
static void still_image(int w, uint32_t a)
{
    if (g_wide_k > 0) { g_w2s.cw = w; g_w2s.ca = a; }
    ws_image(0xff100000u | (uint32_t)(w - 1));
}
static int still_task(int image)                        /* the task begins, and sets an image that wide or none (0) */
{
    const int w = ws_still((uint8_t *)still_ram, g_ws_cam > 0 || g_ws_seen > 0);
    ws_age(1);
    if (w != (g_wide_k > 0)) { g_wide_k = w ? g_wide_on : 0; memset(&g_w2s, 0, sizeof(g_w2s)); }
    if (image) still_image(image, image >= 256 ? 0x100000 : 0x1000);
    return w;
}
static void still_scene(uint32_t seed) { for (int i = 0; i < 320 * 240 / 2; i++) still_ram[0x100000 / 4 + i] = ((uint32_t)i * 2654435761u + seed) & 0xfffefffe; }
static void still_wide(void)                            /* a game in play: its pictures have a camera */
{
    ws_still_load(0);
    g_wide_k = g_wide_on; memset(&g_w2s, 0, sizeof(g_w2s));
    still_scene(1);
    for (int i = 0; i < 4; i++) { g_ws_cam = 3; still_task(320); }
    g_ws_cam = 3;
}
static int still_run(int n, int image)
{
    int m = 0;
    while (n--) m = m * 2 + still_task(image);
    return m;
}
static void stills(void)
{
    const struct wide2d_state was = g_w2s;
    int m;
    still_wide();
    CHECK(still_run(7, 64) == 127 && g_ws_cam >= 2 && still_task(320), "seven small textures between two pictures: 4:3 after them");
    for (int small = 0; small <= 4; small++)            /* a 4:3 state, loaded after so many small textures; then small textures only */
        for (int full = 0; full < 2; full++) {
            still_wide();
            still_run(small, 64);
            ws_still_load(1);
            if (full) still_image(320, 0x100000);
            m = still_run(8, 64);
            CHECK(!m, "a 4:3 state after %d small textures%s: wide pictures %02x", small, full ? " and a picture" : "", m);
            CHECK(!still_run(4, 320), "its pictures after them are wide");
            g_ws_cam = 3;                               /* a camera again */
            CHECK(still_task(320), "a camera after a 4:3 state: not wide");
        }
    still_wide(); still_run(3, 64);
    ws_still_load(2);
    CHECK(still_run(8, 64) == 255, "a wide state: small textures end it");
    still_wide(); still_run(3, 64);                     /* another game starts, or this one again */
    ws_still_load(0);
    CHECK(!still_run(8, 64), "a game starts with the shape of the one before it");
    ws_still_load(0); g_wide_k = g_wide_on; memset(&g_w2s, 0, sizeof(g_w2s));
    g_ws_cam = 2;
    m = still_task(64);                                 /* one small texture, then tasks that set no image */
    m = still_run(8, 0);
    CHECK(m == 0xc0, "tasks without an image after a small texture: %02x", m);
    ws_still_load(0); g_wide_k = g_wide_on; memset(&g_w2s, 0, sizeof(g_w2s));
    g_ws_cam = 2;
    CHECK(still_run(9, 64) == 511, "small textures count as pictures");
    still_wide(); still_run(1, 64);                     /* the same with a picture before it that is still the one of its camera */
    m = still_run(8, 0);
    CHECK(!(m & 15), "tasks without an image after a picture and a small texture: %02x", m);
    ws_still_load(0); g_ws_cam = 0; g_wide_k = g_wide_on; g_w2s = was;
}
/* Compare both edges of every output rectangle with the unmodified center path. */
static void hud_case(const struct tr *q, int count, int profile, unsigned step, const int *dx)
{
    double center[24][2];
    for (int test = 0; test < 6; test++) {
        game(320, 0, 0, 320, 240);
        g_wide_hud = test == 0 ? 0 : test == 2 ? (profile == W2_HUD_MARIO ? W2_HUD_KART : W2_HUD_MARIO) : profile;
        g_w2s.vw[0] = profile == W2_HUD_SMASH ? 40 : 0;
        g_w2s.vw[2] = test == 3 ? 640 : 1280-g_w2s.vw[0];
        g_w2s.vw[3] = test == 4 ? 480 : 960;
        if (test == 5) g_wide2d_cur = 0;
        run(q, count, 0, step, 0xbf000000u);
        if (!test) memcpy(center, sent, sizeof(center));
        for (int i = 0; i < count; i++) {
            int delta = test == 1 && dx ? dx[i] : 0;
            CHECK(sent[i][0] == center[i][0]+delta && sent[i][1] == center[i][1]+delta,
                  "HUD profile %d case %d piece %d: %.2f..%.2f instead of %.2f..%.2f", profile, test, i,
                  sent[i][0], sent[i][1], center[i][0]+delta, center[i][1]+delta);
        }
    }
    g_wide_hud = 0;
}

static void hud_groups(void)
{
    const struct tr counters[] = {
        {266,205,281,220},{282,205,297,220},{22,15,37,30},{38,15,53,30},{54,15,69,30},
        {242,15,257,30},{258,15,273,30},{272,15,287,30},{284,15,299,30},{123,81,139,97}
    };
    const int positions[] = {34,34,-34,-34,-34,34,34,34,34,0};
    hud_case(counters, 10, 1, 4096, positions);
    struct tr camera[] = {{266,205,281,220},{282,205,297,220},{270,197,277,204}};
    const int camera_dx[] = {34,34,34};
    hud_case(camera, 3, W2_HUD_MARIO, 4096, camera_dx);
    camera[2] = (struct tr){270,221,277,228};
    hud_case(camera, 3, W2_HUD_MARIO, 4096, camera_dx);
    hud_case(camera+2, 1, W2_HUD_MARIO, 4096, NULL);
    hud_case(counters+2, 2, 1, 4096, NULL); /* icon and multiplier without a number */
    const struct tr timer[] = {
        {193,17,224,32},{228,17,235,32},{236,17,243,32},{244,17,251,32},{252,17,259,32},
        {260,17,267,32},{268,17,275,32},{276,17,283,32},{284,17,291,32},{67,24,98,31},{95,17,126,32}
    };
    const int clocks[] = {40,40,40,40,40,40,40,40,40,-40,-40};
    hud_case(timer, 11, 2, 4096, clocks);
    hud_case(timer, 8, 2, 4096, NULL);
    struct tr map[9] = {{239,122,303,218}};
    for (int i = 1; i <= 8; i++) map[i] = (struct tr){280-i,178-i,288-i,186-i};
    hud_case(timer+9, 2, 2, 4096, NULL); /* results retain lap and map, without the live clock */
    hud_case(map, 9, 2, 1024, NULL);
    struct tr race[20];
    memcpy(race, timer, sizeof(timer));
    memcpy(race+11, map, sizeof(map));
    const int racers[] = {40,40,40,40,40,40,40,40,40,-40,-40,16,16,16,16,16,16,16,16,16};
    hud_case(race, 20, 2, 4096, racers);
    game(320, 0, 0, 320, 240);
    g_wide_hud = 2;
    g_w2s.vw[2] = 1280; g_w2s.vw[3] = 960;
    g_w2s.vp_sx = g_w2s.vp_tx = 640;
    struct f3d_mtx mp;
    ortho(&mp, 0, 320, 240, 0, -1, 1, 1);
    const double marker[4][3] = {{277,174,0},{285,174,0},{277,182,0},{285,182,0}};
    const double icon[4][3] = {{157,114,0},{165,114,0},{157,122,0},{165,122,0}};
    run(timer, 11, 0, 4096, 0xbf000000u);
    mode(0);
    run(map, 9, 0, 1024, 0xbf000000u);
    CHECK(wide_hud_flat(&g_w2s, &mp, marker, 4) == 64, "player marker separated from map");
    CHECK(!wide_hud_flat(&g_w2s, &mp, marker, 4), "marker offset carried to following batch");
    run(map, 9, 0, 1024, 0xbf000000u);
    CHECK(!wide_hud_flat(&g_w2s, &mp, icon, 4), "unrelated quad moved");
    run(timer, 11, 0, 4096, 0xbf000000u);
    const double portrait[4][3] = {{24,19,0},{55,19,0},{55,50,0},{24,50,0}};
    const double badge[4][3] = {{23,130,0},{38,130,0},{38,145,0},{23,145,0}};
    const double place[4][3] = {{20,184,0},{83,184,0},{83,215,0},{20,215,0}};
    const double item[4][3] = {{127,23,0},{190,23,0},{190,54,0},{127,54,0}};
    CHECK(wide_hud_flat(&g_w2s, &mp, portrait, 4) == -160, "portrait detached from lap");
    const double entering[4][3] = {{-3,115,0},{28,115,0},{28,146,0},{-3,146,0}};
    CHECK(wide_hud_flat(&g_w2s, &mp, entering, 4) == -160, "entering portrait detached from lap");
    const double unrelated[4][3] = {{84,115,0},{115,115,0},{115,146,0},{84,146,0}};
    CHECK(!wide_hud_flat(&g_w2s, &mp, unrelated, 4), "unrelated row sprite moved");
    CHECK(wide_hud_flat(&g_w2s, &mp, badge, 4) == -160, "badge detached from portrait");
    CHECK(wide_hud_flat(&g_w2s, &mp, place, 4) == -160, "place number detached from lap");
    CHECK(!wide_hud_flat(&g_w2s, &mp, item, 4), "item box moved");
    wide2d_task_begin();
    CHECK(!wide_hud_flat(&g_w2s, &mp, place, 4), "place number outside a race moved");
    g_wide_hud = 0;
    hud_case(map, 8, 2, 1024, NULL);
    map[7] = (struct tr){150,82,158,90};
    hud_case(map, 9, 2, 1024, NULL);

    const struct tr panel[] = {{247,172,300,224},{22,197,51,216},{23,204,52,209},{20,194,64,224},
                               {20,70,100,172},{80,98,88,106},{107,23,169,31}};
    const int panel_dx[] = {0,-32,-32,-32,-32,-32,0}; /* timer label alone stays */
    hud_case(panel, 7, 7, 1024, panel_dx);
    hud_case(panel+1, 6, 7, 1024, NULL);
    const struct tr lap_time[] = {
        {247,172,300,224},{171,31,227,39},{228,33,248,39},{228,41,248,47},{249,33,257,39},
        {257,33,259,39},{259,33,267,39},{267,33,275,39},{275,33,277,39},{277,33,285,39},
        {285,33,293,39},{293,33,301,39}
    };
    const int time_dx[] = {0,32,32,32,32,32,32,32,32,32,32,32};
    hud_case(lap_time, 12, 7, 1024, time_dx);
    hud_case(lap_time, 11, 7, 1024, NULL);
    const struct tr match[] = {{226,21,238,39},{241,21,253,39},{267,21,279,39},
                               {282,21,294,39},{257,22,263,38},{237,185,245,195}};
    const int match_dx[] = {39,39,39,39,39,0};
    hud_case(match, 6, W2_HUD_SMASH, 1024, match_dx);
    hud_case(match, 4, W2_HUD_SMASH, 1024, NULL);
    const struct tr ammo[] = {{144,104,176,136},{259,204,264,216},{248,206,254,214},
                              {268,207,274,215},{150,206,156,214},{268,207,274,215}};
    const int ammo_dx[] = {0,40,40,40,0,0};
    hud_case(ammo, 6, 4, 1024, ammo_dx);

    wide2d_task_begin();
    g_wide_hud = W2_HUD_OCARINA;
    g_w2s.vp_sx = g_w2s.vp_tx = 640;
    const double peak[4][3] = {{112,18,0},{128,18,0},{112,34,0},{128,34,0}};
    const double first[4][3] = {{22,17.5,0},{38,17.5,0},{22,33.5,0},{38,33.5,0}};
    g_w2s.vw[0] = g_w2s.vw[1] = 0;
    g_w2s.vw[2] = 1280; g_w2s.vw[3] = 960;
    g_w2s.ti_w0 = 0xfd700000; g_oml = 0x00504240;
    CHECK(!wide_hud_flat(&g_w2s, &mp, peak, 4), "tenth heart started a row");
    CHECK(wide_hud_flat(&g_w2s, &mp, first, 4) == -156, "first heart did not start a row");
    CHECK(wide_hud_counters(&g_w2s,3,138,82,43,43) == -156, "empty heart separated");
    wide2d_task_begin();
    g_w2s.vp_sx = g_w2s.vp_tx = 640;
    mode(0);
    CHECK(!wide_hud_counters(&g_w2s,3,104,824,64,64), "rupee moved without a HUD");
    CHECK(wide_hud_counters(&g_w2s,3,98,82,43,43) == -156, "first heart");
    /* Both rows and the full pulse, including the two largest sizes. */
    for (int i = 0; i < 20; ++i) for (int size = 43; size <= 64; ++size) {
        const double x = 30 + 10*(i%10), y = 25.5 + 10*(i/10), r = size/8.0;
        const double heart[4][3] = {{x-r,y-r,0},{x+r,y-r,0},{x-r,y+r,0},{x+r,y+r,0}};
        CHECK(wide_hud_flat(&g_w2s, &mp, heart, 4) == -156, "heart %d separated at size %d", i+1, size);
    }
    const double between[4][3] = {{107,18,0},{123,18,0},{107,34,0},{123,34,0}};
    CHECK(!wide_hud_flat(&g_w2s, &mp, between, 4), "quad between heart slots moved");
    const double large[4][3] = {{111,17,0},{129,17,0},{111,35,0},{129,35,0}};
    CHECK(!wide_hud_flat(&g_w2s, &mp, large, 4), "larger unrelated quad moved");
    g_wide_hud = 0;
    CHECK(wide_hud_counters(&g_w2s,3,104,824,64,64) == -156, "rupee");
    CHECK(wide_hud_counters(&g_w2s,3,168,824,32,64) == -156, "rupee digit");
    CHECK(wide_hud_counters(&g_w2s,3,104,148,192,28) == -156, "magic fill");
    CHECK(wide_hud_counters(&g_w2s,3,640,68,116,116) == 156, "button");
    CHECK(wide_hud_counters(&g_w2s,3,912,140,32,32) == 156, "item count");
    CHECK(wide_hud_counters(&g_w2s,3,936,600,256,288) == 156, "map");
    g_w2s.hud.cover = 1;
    CHECK(!wide_hud_counters(&g_w2s,3,98,82,43,43), "pause overlay moved");
    wide2d_task_begin();
    CHECK(!wide_hud_counters(&g_w2s,3,912,140,32,32), "button latch across tasks");
    CHECK(wide_hud_counters(&g_w2s,6,416,64,96,48) == -160, "lap");
    CHECK(!wide_hud_counters(&g_w2s,6,668,88,64,64), "banana counter moved");
    CHECK(wide_hud_counters(&g_w2s,6,956,64,96,48) == 160, "time");
    CHECK(wide_hud_counters(&g_w2s,6,824,124,64,64) == 160, "time digit");
    wide2d_task_begin();
    CHECK(!wide_hud_split_view(480,480) && wide_hud_split_view(240,240) && wide_hud_split_view(-240,720),
          "split viewport detection");
    g_wide_hud = W2_HUD_DIDDY;
    scissor(0, 0, 320, 119);
    scissor(0, 0, 320, 240);
    CHECK(!wide_hud_counters(&g_w2s,6,116,64,96,120), "top player's position moved");
    wide2d_task_begin();
    scissor(0, 121, 320, 239);
    CHECK(g_w2s.hud.split, "bottom player's clip did not mark a split");
    wide2d_task_begin();
    g_wide_hud = 0;
    CHECK(wide_hud_counters(&g_w2s,6,116,64,96,120) == -160, "split leaked across tasks");
    game(320, 0, 0, 320, 240);
    g_w2s.vw[2] = 1280; g_w2s.vw[3] = 960;
    struct wide2d_win full = wide2d_window();
    for (int profile = W2_HUD_MARIO; profile <= W2_HUD_SMASH; profile++)
        CHECK(!wide_hud_shift(&g_w2s,profile,65536,1,&full,W0(0xe4,264,216),W1(259,204)),
              "4:3 shifted in profile %d", profile);
    g_w2s.vw[2] = 1168; g_w2s.vw[3] = 864;
    CHECK(wide_hud_counters(&g_w2s,W2_HUD_BANJO,286,72,52,80) == -144, "life count");
    CHECK(!wide_hud_counters(&g_w2s,W2_HUD_BANJO,286,700,52,80), "unrelated counter");
}

int main(void)
{
    hud_groups();
    /* what waits beside the 4:3 picture stays there in a game set so */
    g_wide_park = 1;
    CHECK(parked(-1.25, 0.05) && parked(1.02, 0.3), "an item beside the picture is brought in");
    CHECK(!parked(-0.7, 0.3) && !parked(0.3, 0.4), "an item in the picture isn't squeezed");
    g_wide_park = 0;
    /* words written over a squeezed product (gSPInsertMatrix), in any order: as if the game's whole product had been squeezed */
    { static const int smash[12] = { 0, 4, 8, 12, 16, 20, 32, 36, 40, 44, 48, 52 };
    uint32_t seed = 1;
    for (int run = 0; run < 4000; run++) {
        struct f3d_mtx a, b, mp, want; int32_t col[4]; int ord[16], nw = run & 1 ? 12 : 16;
        for (int m = 0; m < 2; m++) for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) { seed = seed * 1664525u + 1013904223u; wide_mtx_set(m ? &b : &a, r, c, (int32_t)seed >> (run % 3 * 6)); }
        for (int i = 0; i < nw; i++) ord[i] = nw == 12 ? smash[i] : i * 4;
        if (run & 2) for (int i = nw - 1; i > 0; i--) { seed = seed * 1664525u + 1013904223u; int j = (int)(seed >> 8) % (i + 1), x = ord[i]; ord[i] = ord[j]; ord[j] = x; }
        want = b; if (nw == 12) for (int c = 0; c < 4; c++) wide_mtx_set(&want, 3, c, wide_mtx_get(&a, 3, c));
        mp = a; wide_keep_x(&mp, col); wide_squeeze_x(&mp, 49152);
        for (int i = 0; i < nw; i++) {
            int o = ord[i], r = o / 8 % 4, c = o % 8 / 2; uint32_t w;
            if (o < 32) { w = (uint32_t)(uint16_t)b.i[r][c] << 16 | (uint16_t)b.i[r][c + 1]; mp.i[r][c] = b.i[r][c]; mp.i[r][c + 1] = b.i[r][c + 1]; }
            else { w = (uint32_t)b.f[r][c] << 16 | b.f[r][c + 1]; mp.f[r][c] = b.f[r][c]; mp.f[r][c + 1] = b.f[r][c + 1]; }
            CHECK(wide_insert_x(&mp, col, (unsigned)o, w, 49152) == (c == 0), "word at %d", o);
        }
        wide_squeeze_x(&want, 49152);
        CHECK(!memcmp(&mp, &want, sizeof mp), "inserted words, run %d", run);
    } }
    struct f3d_mtx p, q, id, mp, mp2, s;
    int32_t k = wide_factor_q16(4.0 / 3.0, 16.0 / 9.0);
    CHECK(k == 49152, "16:9 factor %d", k);
    CHECK(wide_parse_env("1") == 49152 && wide_parse_env("16:9") == 49152, "env 16:9");
    CHECK(wide_parse_env(NULL) == 0 && wide_parse_env("") == 0 && wide_parse_env("0") == 0, "env off");
    CHECK(wide_parse_env("4:3") == 0 && wide_parse_env("3:4") == 0 && wide_parse_env("x") == 0 && wide_parse_env("16:9x") == 0, "env bad");
    CHECK(wide_parse_env("20:9") == wide_factor_q16(4.0 / 3.0, 20.0 / 9.0), "env 20:9");

    /* SM64's camera: guPerspective(45, 4/3, near 100, far 12800, 1.0); its widescreen code makes the aspect 0x3FE3xxxx (~1.777) */
    persp(&p, 45, 4.f / 3.f, 100, 12800, 1);
    CHECK(wide_is_perspective(&p) && wide_matches(&p, 4.0 / 3.0), "SM64 4:3 perspective not matched (aspect %.5f)", wide_aspect(&p));
    persp(&q, 45, 1.7773438f, 100, 12800, 1);
    CHECK(wide_is_perspective(&q) && !wide_matches(&q, 4.0 / 3.0), "16:9 (widescreen code) matched: it would stack");
    persp(&q, 60, 4.f / 3.f, 10, 2000, 0.5f);
    CHECK(wide_matches(&q, 4.0 / 3.0), "scaled 4:3 perspective not matched");
    persp(&q, 45, 4.f / 3.f * 1.01f, 100, 12800, 1);
    CHECK(!wide_matches(&q, 4.0 / 3.0), "1%% off 4:3 matched");
    ortho(&q, 0, 320, 0, 240, -10, 10, 1);
    CHECK(!wide_is_perspective(&q), "ortho seen as perspective");
    memset(&q, 0, sizeof q);
    CHECK(!wide_is_perspective(&q), "zero matrix seen as perspective");

    /* MV = identity: MP = P; squeezed, a point on the 16:9 frustum's right edge lands on clip x = w */
    memset(&id, 0, sizeof id);
    for (int r = 0; r < 4; r++) id.i[r][r] = 1;
    f3d_mtx_mul_scalar(&id, &p, &mp);
    wide_squeeze_x(&mp, k);
    {
        double tan_half_v = tan(45.0 * M_PI / 360.0), z = -1000.0, x = -z * tan_half_v * 16.0 / 9.0, v[4] = { x, 0, z, 1 }, c[4];
        xform(&mp, v, c);
        CHECK(fabs(c[0] / c[3] - 1.0) < 2e-4, "16:9 edge at %.6f, not 1", c[0] / c[3]);
        v[0] = -z * tan_half_v * 4.0 / 3.0;
        xform(&mp, v, c);
        CHECK(fabs(c[0] / c[3] - 0.75) < 2e-4, "4:3 edge at %.6f, not 0.75", c[0] / c[3]);
        v[0] = 0; v[1] = -z * tan_half_v;
        xform(&mp, v, c);
        CHECK(fabs(c[1] / c[3] - 1.0) < 2e-4, "vertical edge moved: %.6f", c[1] / c[3]);
    }
    /* with a real modelview (rotation + translation), squeezing MP = MV x P equals MV x (P x diag(k,1,1,1)) to within an lsb or two per element */
    {
        float mf[4][4] = { { 0.8f, 0.0f, -0.6f, 0 }, { 0, 1, 0, 0 }, { 0.6f, 0, 0.8f, 0 }, { 120.5f, -40.25f, -900.75f, 1 } };
        int worst = 0;
        double worst_rel = 0;
        f2l(mf, &q);
        f3d_mtx_mul_scalar(&q, &p, &mp);
        wide_squeeze_x(&mp, k);
        memset(&s, 0, sizeof s);
        for (int r = 0; r < 4; r++) s.i[r][r] = 1;
        s.i[0][0] = 0; s.f[0][0] = 0xc000;
        f3d_mtx_mul_scalar(&p, &s, &mp2);       /* P' = P x S */
        f3d_mtx_mul_scalar(&q, &mp2, &mp2);     /* MV x P' */
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) {
                int32_t a = wide_mtx_get(&mp, r, c), b = wide_mtx_get(&mp2, r, c);
                int d = abs(a - b);
                double rel = d / fmax(fabs((double)b), 65536.0);
                if (d > worst) worst = d;
                if (rel > worst_rel) worst_rel = rel;
            }
        /* (the two orders round the microcode's product terms differently; the translation row's elements are ~1000, so a few tens of lsb is 1e-6 of them) */
        CHECK(worst_rel < 1e-4, "squeezed MP differs from MV x P' by %d lsb (%.2e relative)", worst, worst_rel);
        printf("MP squeeze vs MV x (P x S): worst %d lsb of 1/65536, %.2e relative\n", worst, worst_rel);
        /* columns 1-3 untouched */
        f3d_mtx_mul_scalar(&q, &p, &mp2);
        for (int r = 0; r < 4; r++)
            for (int c = 1; c < 4; c++)
                CHECK(wide_mtx_get(&mp, r, c) == wide_mtx_get(&mp2, r, c), "column %d changed", c);
    }
    /* a view (lookAt: rotation + translation, uniform scale) multiplied onto the projection stack keeps the aspect: matched at 4:3, not at 16:9 */
    {
        float yaw = 0.7f, pitch = -0.3f, cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch), sc = 0.5f;
        float mf[4][4] = { { cy * sc, sy * sp * sc, -sy * cp * sc, 0 }, { 0, cp * sc, sp * sc, 0 }, { sy * sc, -cy * sp * sc, cy * cp * sc, 0 }, { -300.f * sc, 120.f * sc, -2000.f * sc, 1 } };
        struct f3d_mtx v, vp;
        f2l(mf, &v);
        f3d_mtx_mul_scalar(&v, &p, &vp);
        CHECK(wide_matches(&vp, 4.0 / 3.0), "lookAt x 4:3 perspective not matched (aspect %.5f)", wide_aspect(&vp));
        persp(&q, 45, 1.7773438f, 100, 12800, 1);
        f3d_mtx_mul_scalar(&v, &q, &vp);
        CHECK(wide_is_perspective(&vp) && !wide_matches(&vp, 4.0 / 3.0), "lookAt x 16:9 matched (aspect %.5f)", wide_aspect(&vp));
        ortho(&q, 0, 320, 0, 240, -10, 10, 1);
        f3d_mtx_mul_scalar(&v, &q, &vp);
        CHECK(!wide_is_perspective(&vp), "lookAt x ortho seen as perspective");
        /* an off-centre frustum (guFrustum, l != -r) is left alone */
        float fr[4][4] = { { 1.2f, 0, 0, 0 }, { 0, 1.6f, 0, 0 }, { 0.3f, 0, -1.01f, -1 }, { 0, 0, -20.f, 0 } };
        f2l(fr, &q);
        CHECK(!wide_is_perspective(&q), "off-centre frustum seen as a plain perspective");
        /* one moved up or down is a camera, and its aspect doesn't change with the shift: alone, with a view, and F-Zero X's own matrices */
        for (int up = -3; up <= 3; up++) {
            float fu[4][4] = { { 1.2f, 0, 0, 0 }, { 0, 1.6f, 0, 0 }, { 0, 0.35f * up, -1.01f, -1 }, { 0, 0, -20.f, 0 } };
            double asp = 0;
            f2l(fu, &q);
            CHECK(wide_persp_aspect(&q, &asp) && fabs(asp - 4.0 / 3.0) < 1e-3, "frustum moved up %d: aspect %.5f", up, asp);
            f3d_mtx_mul_scalar(&v, &q, &vp);
            CHECK(wide_persp_aspect(&vp, &asp) && fabs(asp - 4.0 / 3.0) < 2e-3, "lookAt x frustum moved up %d: aspect %.5f", up, asp);
        }
        {
            float fz[2][4][4] = { { { -0.5535f, 0.4884f, 0.7234f, 0.7206f }, { 0, 1.7702f, -0.6075f, -0.6052f }, { 1.1783f, 0.2294f, 0.3398f, 0.3385f }, { -4521.5f, 2552.3f, 4778.5f, 4791.8f } },
                                  { { 0.0108f, -1.06f, 0.8371f, 0.8338f }, { -0.7132f, -0.005f, 0.0267f, 0.0266f }, { 0.018f, 0.4394f, 0.5536f, 0.5514f }, { 55.95f, 11143.4f, 1398.1f, 1424.6f } } };
            for (int z = 0; z < 2; z++) {
                double asp = 0;
                f2l(fz[z], &q);
                CHECK(wide_persp_aspect(&q, &asp) && wide_classify(asp, 640, 480) == WIDE_NORMAL && fabs(asp - 4.0 / 3.0) < 2e-3, "F-Zero X, race %d: aspect %.5f", z, asp);
            }
        }
    }
    {   /* a matrix as the RSP's memory holds it, squeezed in place: the same as wide_squeeze_x, nothing else touched */
        struct f3d_mtx m, r;
        uint32_t w[16], o[16];
        static const struct { float asp; int want; } c[] = { { 1.3333f, 1 }, { 1.381f, 1 }, { 1.4545f, 1 }, { 1.7778f, 2 }, { 1.0f, 0 }, { 1.6f, 0 }, { 2.6667f, 0 } };
        for (unsigned t = 0; t < sizeof(c) / sizeof(c[0]) + 2; t++) {
            int want = t < sizeof(c) / sizeof(c[0]) ? c[t].want : 0;
            if (t < sizeof(c) / sizeof(c[0]))
                persp(&m, 45, c[t].asp, 100, 12800, 1);
            else if (t == sizeof(c) / sizeof(c[0]))
                ortho(&m, 0, 320, 0, 240, -10, 10, 1);
            else {
                float mv[4][4] = { { 0.6f, 0, 0.8f, 0 }, { 0, 1, 0, 0 }, { -0.8f, 0, 0.6f, 0 }, { 100, -20, 5, 1 } };
                f2l(mv, &m);
            }
            for (int i = 0; i < 8; i++) {
                w[i] = (uint32_t)(uint16_t)m.i[i / 2][i % 2 * 2] << 16 | (uint16_t)m.i[i / 2][i % 2 * 2 + 1];
                w[8 + i] = (uint32_t)m.f[i / 2][i % 2 * 2] << 16 | m.f[i / 2][i % 2 * 2 + 1];
            }
            memcpy(o, w, sizeof(w));
            int got = wide_words_squeeze(w, 49152);
            CHECK(got == want, "matrix copy %u: %d, expected %d", t, got, want);
            if (got != 1) {
                CHECK(!memcmp(o, w, sizeof(w)), "matrix copy %u changed", t);
                continue;
            }
            r = m;
            wide_squeeze_x(&r, 49152);
            for (int i = 0; i < 8; i++) {
                CHECK(w[i] == ((uint32_t)(uint16_t)r.i[i / 2][i % 2 * 2] << 16 | (uint16_t)r.i[i / 2][i % 2 * 2 + 1]), "matrix copy %u, word %d", t, i);
                CHECK(w[8 + i] == ((uint32_t)r.f[i / 2][i % 2 * 2] << 16 | r.f[i / 2][i % 2 * 2 + 1]), "matrix copy %u, word %d", t, 8 + i);
            }
            CHECK(memcmp(o, w, sizeof(w)), "matrix copy %u not changed", t);
        }
    }
    {   /* wide_classify: cameras and viewports as measured in save states (aspect, width, height) */
        static const struct { const char *what; double a, w, h; enum wide_kind k; } c[] = {
            { "Super Mario 64", 1.3333, 320, 240, WIDE_NORMAL }, { "Super Mario 64, code", 1.7734, 320, 240, WIDE_ALREADY },
            { "Banjo-Kazooie", 1.3519, 292, 216, WIDE_NORMAL }, { "Banjo-Kazooie, code", 1.7971, 292, 216, WIDE_ALREADY },
            { "Super Smash Bros.", 1.3636, 300, 220, WIDE_NORMAL }, { "Super Smash Bros., 4:3 stage", 1.3333, 300, 220, WIDE_NORMAL },
            { "Donkey Kong 64", 1.3653, 299, 219, WIDE_NORMAL }, { "GoldenEye 007", 1.4545, 320, 220, WIDE_NORMAL },
            { "Mario Tennis, code", 1.7845, 384, 224, WIDE_ALREADY },
            { "GoldenEye 007, code", 1.7734, 320, 220, WIDE_ALREADY }, { "GoldenEye 007, letterbox", 1.7778, 320, 180, WIDE_NORMAL },
            { "Cruis'n USA", 1.2788, 320, 240, WIDE_NORMAL }, { "Paper Mario", 1.48, 296, 200, WIDE_NORMAL },
            { "Paper Mario, code", 1.7792, 320, 240, WIDE_ALREADY }, { "Mario Tennis", 1.3393, 384, 224, WIDE_NORMAL },
            { "Mario Tennis, close-up", 1.7143, 384, 224, WIDE_NORMAL }, { "Mario Kart 64, 2 players", 2.6667, 320, 120, WIDE_NORMAL },
            { "Mario Kart 64, 4 players", 1.3333, 160, 120, WIDE_NORMAL }, { "Mario Kart 64, code", 1.7778, 320, 240, WIDE_ALREADY },
            { "Mario Kart 64, 2 players, code", 3.5555, 320, 120, WIDE_ALREADY }, { "Turok 3, 2 players", 2.5936, 284, 109.5, WIDE_NORMAL },
            { "FIFA 98, 512 wide", 1.3333, 512, 240, WIDE_NORMAL }, { "World Cup 98", 2.1333, 512, 240, WIDE_NORMAL },
            { "Hexen", 1.6296, 320, 240, WIDE_NORMAL }, { "Mario Kart 64 PAL", 1.6, 320, 240, WIDE_NORMAL }, { "Mario Kart 64 PAL, 2 players", 3.2, 320, 120, WIDE_NORMAL }, { "Pilotwings 64 PAL", 1.694, 310, 224, WIDE_NORMAL },
            { "Mortal Kombat 4 PAL", 1.5, 352, 300, WIDE_NORMAL }, { "Body Harvest PAL", 1.69, 320, 240, WIDE_NORMAL }, { "GoldenEye, its own 16:9", 1.773, 320, 220, WIDE_ALREADY },
            { "a 16:9 code in 320x240", 1.7778, 320, 240, WIDE_ALREADY }, { "a 16:9 code, Banjo", 1.803, 292, 216, WIDE_ALREADY }, { "much wider", 2.0, 320, 240, WIDE_OTHER }, { "no viewport yet", 1.48, 0, 0, WIDE_OTHER },
            { "Shadowgate 64", 1.0, 320, 240, WIDE_NORMAL }, { "WCW Mayhem", 1.0, 512, 240, WIDE_NORMAL }, { "Top Gear Overdrive, 2 players", 2.6667, 580, 120, WIDE_NORMAL },
            { "Star Wars Racer", 1.3571, 612, 228, WIDE_NORMAL }, { "Star Wars Racer, 480 lines", 1.3572, 308, 452, WIDE_NORMAL }, { "World Cup 98, a 16:9 code", 1.7778, 512, 240, WIDE_ALREADY },
            { "640x240, a 16:9 code", 1.7778, 640, 240, WIDE_ALREADY }, { "320x480, a 16:9 code", 1.7778, 320, 480, WIDE_ALREADY }, { "a texture in a tall viewport", 2.1111, 308, 452, WIDE_OTHER },
            { "too narrow", 0.9, 320, 240, WIDE_OTHER },
        };
        for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
            enum wide_kind k2 = wide_classify(c[i].a, (int)(c[i].w * 2), (int)(c[i].h * 2));
            CHECK(k2 == c[i].k, "%s: %d, expected %d", c[i].what, k2, c[i].k);
            CHECK(wide_classify(c[i].a, (int)(c[i].w * 2), -(int)(c[i].h * 2)) == c[i].k, "%s: a negative scale", c[i].what);
        }
    }
    {   /* a letterbox the VI makes (wide_vi_box): VI_V_START, VI_Y_SCALE and VI_V_SYNC as in save states */
        static const struct { const char *what; uint32_t v, y, s; double box; } b[] = {
            { "Jet Force Gemini, a cutscene", 97 << 16 | 451, 1365, 525, 0.75 }, { "Jet Force Gemini, play", 37 << 16 | 511, 1024, 525, 1 },
            { "Banjo-Tooie (Europe)", 64 << 16 | 600, 1024, 625, 1 }, { "Turok 2, 480 lines", 37 << 16 | 511, 2048, 525, 1 },
            { "FIFA 99 (USA), 360 lines", 37 << 16 | 511, 1536, 525, 1 }, { "PAL, 240 lines in 263", 47 << 16 | 573, 934, 625, 1 }, { "nothing shown", 0, 1365, 525, 1 },
        };
        for (unsigned i = 0; i < sizeof(b) / sizeof(b[0]); i++)
            CHECK(fabs(wide_vi_box(b[i].v, b[i].y, b[i].s) - b[i].box) < 2e-3, "%s: %.4f", b[i].what, wide_vi_box(b[i].v, b[i].y, b[i].s));
        CHECK(wide_task_width(0, 320, 320) == 320 && wide_task_width(320, 640, 640) == 640, "the picture the task drew");
        CHECK(wide_task_width(320, 512, 320) == 320 && wide_task_width(1280, 512, 640) == 1280, "the CPU's picture right behind the last task");
        CHECK(wide_task_width(320, 512, 0) == 512 && wide_task_width(400, 512, 320) == 512, "the task's width not known, or never shown");
        CHECK(wide_classify_box(1.7734, 640, 480, 0.75) == WIDE_NORMAL, "a 16:9 camera in the VI's 16:9 letterbox");
        CHECK(wide_classify_box(1.7734, 640, 480, 1) == WIDE_ALREADY, "a 16:9 camera on all the lines");
        CHECK(wide_classify_box(2.3645, 640, 480, 0.75) == WIDE_ALREADY || wide_classify_box(2.3645, 640, 480, 0.75) == WIDE_OTHER, "a widescreen code's camera in the letterbox");
        CHECK(wide_classify_box(1.3333, 640, 480, 0.75) == WIDE_NORMAL, "a 4:3 camera in it");
        {   /* a state in the letterbox loaded over a full picture: its own registers tell, the picture before says nothing */
            const double q = wide_vi_box(100u << 16 | 454, 1365, 525);
            CHECK(fabs(q - 0.750183) < 1e-5 && wide_classify_box(16.0 / 9, 640, 480, q) == WIDE_NORMAL && wide_classify_box(16.0 / 9, 640, 480, 1) == WIDE_ALREADY, "the letterbox of a loaded state: %.6f", q);
        }
        {   /* the shape of a letterbox that isn't scaled down (wide_vi_shape), and the cameras loaded for it on the recompiler */
            const double s = wide_vi_shape(108u << 16 | 748, 110u << 16 | 444, 525), g = wide_vi_shape(128u << 16 | 728, 110u << 16 | 444, 525);
            CHECK(s > 1.89 && s < 1.93, "167 of 240 lines: %.4f", s);
            CHECK(g > 1.765 / 1.025 && g < 1.765 / 0.975, "600 wide, a camera of 1.765: %.4f", g);
            CHECK(wide_vi_shape(108u << 16 | 748, 37u << 16 | 511, 525) == 0, "all the lines are no letterbox");
            CHECK(wide_vi_shape(108u << 16 | 748, 64u << 16 | 600, 625) == 0, "PAL, 268 of 288 lines");
            CHECK(wide_vi_on(130u << 16 | 730, 105u << 16 | 439) && !wide_vi_on(0, 105u << 16 | 439) && !wide_vi_on(130u << 16 | 730, 0), "a blank screen");
            CHECK(wide_vi_shape(0, 0, 525) == 0 && wide_vi_shape(108u << 16 | 428, 110u << 16 | 444, 525) == 0, "nothing shown, or half the width");
        }
    }
    {   /* the name in a microcode's data (ws_line_text) */
        static const struct { const char *what, *name; uint32_t at; int line; } u[] = {
            { "L3DEX 2.05", "RSP Gfx ucode L3DEX       fifo 2.05  Yoshitaka Yasumoto 1998 Nintendo.", 0x138, 1 },
            { "L3DEX 1.00", "RSP Gfx ucode L3DEX         1.00 Yoshitaka Yasumoto Nintendo.", 0x2b0, 1 },
            { "F3DEX 2.05", "RSP Gfx ucode F3DEX       fifo 2.05  Yoshitaka Yasumoto 1998 Nintendo.", 0x138, 0 },
            { "S2DEX 1.07", "RSP Gfx ucode S2DEX  1.07 Yoshitaka Yasumoto Nintendo.", 0x139, 0 },
            { "Fast3D", "RSP SW Version: 2.0H, 02-12-97", 0x270, 0 }, { "no name", "", 0x138, -1 },
        };
        for (unsigned i = 0; i < sizeof(u) / sizeof(u[0]); i++) {
            memset((char *)ram + 0x380000, 0, 0x1000);
            for (unsigned k = 0; u[i].name[k]; k++) {
                const uint32_t a = 0x380000 + u[i].at + k;
                ram[a / 4] |= (uint32_t)(uint8_t)u[i].name[k] << (24 - 8 * (a & 3));
            }
            CHECK(ws_line_text(ram_rd, 0, 0x380000, 0x800) == u[i].line, "%s: %d", u[i].what, ws_line_text(ram_rd, 0, 0x380000, 0x800));
        }
        CHECK(ws_line_text(ram_rd, 0, 0x380000, 0x40) == -1, "a short copy has no name in it");
    }
    {   /* wide2d.h (CX-1220-069): the shared F3DEX / F3DEX2 2D rules */
        struct f3d_mtx o;
        double hud[4][3] = { { 20, 20, 0 }, { 100, 20, 0 }, { 20, 40, 0 }, { 100, 40, 0 } };
        double full[4][3] = { { 0, 0, 0 }, { 320, 0, 0 }, { 0, 240, 0 }, { 320, 240, 0 } };
        double past[2][3] = { { -40, 0, 0 }, { 100, 0, 0 } };
        ortho(&o, 0, 320, 0, 240, -10, 10, 1);
        g_wide2d_cur = 1;
        g_ortho_pending = 0;
        CHECK(!wide2d_batch(&o, hud, 4, 0), "batch decided without a pending orthographic recompute");
        wide2d_recompute(&o);
        CHECK(g_ortho_pending, "orthographic recompute not pending");
        CHECK(wide2d_batch(&o, hud, 4, 0) && g_sq2d, "a HUD batch not squeezed");
        CHECK(!g_ortho_pending, "pending after the batch");
        wide2d_recompute(&o);
        CHECK(!g_sq2d && g_om_restore, "a new recompute did not end the squeezed state");
        g_om_restore = 0;
        CHECK(!wide2d_batch(&o, full, 4, 0) && !g_sq2d, "a full-screen batch squeezed");
        wide2d_recompute(&o);
        CHECK(!wide2d_batch(&o, past, 2, 0), "a batch past the edge squeezed");
        g_wide2d_cur = 0;                               /* (a screen a save state brought up: no camera seen in this run) */
        wide2d_recompute(&o);
        CHECK(wide2d_batch(&o, hud, 4, 0) && g_sq2d, "a screen before the first camera left stretched");
        wide2d_recompute(&o);
        g_om_restore = 0;
        g_wide2d_cur = 1;
        g_wide_down = 1;
        wide2d_recompute(&o);
        CHECK(!wide2d_batch(&o, hud, 4, 0) && !wide2d_on(), "squeezed after standing down (a widescreen code)");
        g_wide_down = 0;
        persp(&o, 45, 4.0f / 3, 100, 12800, 1);
        wide2d_recompute(&o);
        CHECK(!g_ortho_pending, "a perspective left pending");
        /* rectangles: 1-cycle bilinear, x 20 .. 60 at 320 wide -> about the centre by 0.75, the step 1/0.75 */
        g_om_seen = 1; g_omh = 0xef000000u | (0u << 20) | (2u << 12); g_oml = 0x00504240u; g_sq2d = 0;
        ncap = 0;
        CHECK(!wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, (80u << 12) | 40u, 0, (1024u << 16) | 1024u, 0, 0, 0), "rect emit failed");
        CHECK(ncap == 2, "bilinear rect: %d commands", ncap);
        CHECK(((cap[0][1] >> 12) & 0xfff) == 220 && ((cap[0][0] >> 12) & 0xfff) == 340, "rect x %u .. %u (want 220 .. 340)", (cap[0][1] >> 12) & 0xfff, (cap[0][0] >> 12) & 0xfff);
        CHECK((cap[1][1] >> 16) == 1365, "rect step %u (want 1365)", cap[1][1] >> 16);
        /* the game's own bilinear: the last pixel stays inside the piece's own texels (Mario Kart 64's portraits, two halves of 32) */
        for (uint32_t l = 364; l < 368; l++) {
            uint32_t n; double s;
            ncap = 0;
            wide2d_rect(0, capture, 0xe4000000u | ((l + 128) << 12) | 200u, (l << 12) | 72u, 0x04000000u, (1024u << 16) | 1024u, 0, 0, 0);
            n = (((cap[0][0] >> 12) & 0xfff) - ((cap[0][1] >> 12) & 0xfff)) / 4; s = (cap[1][0] >> 16) / 32.0;
            CHECK(ncap == 2 && s >= 32 && s + (n - 1) * (double)(cap[1][1] >> 16) / 1024 <= 63.05, "bilinear half at %.2f: S %.2f, %u pixels", l / 4.0, s, n);
        }
        /* point-sampled at 1x: drawn bilinear, the mode put back */
        g_omh = 0xef000000u; ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, (80u << 12) | 40u, 0, (1024u << 16) | 1024u, 0, 0, 0);
        CHECK(ncap == 6 && ((cap[1][0] >> 12) & 3) == 2 && cap[5][0] == g_omh, "point rect: %d commands", ncap);
        /* a palette with a see-through marker colour: point sampling stays at 1x; one with a plain see-through entry is drawn bilinear as before */
        for (int key = 0; key < 2; key++) {
            struct wide2d_src src = { 0, 0x7000, 1, 0, dl_rd, dl_seg, 0, 0, 0, 0, { 0 } };
            memset(dl, 0, sizeof(dl));
            dl[0x4000 / 4] = 0x84218421u; dl[0x4004 / 4] = key ? 0x8421f83eu : 0x8421a528u;
            wide2d_pass(0, capture, 0xfd100000u, 0x4000); wide2d_pass(0, capture, 0xf0000000u, 0x07000000u | 15u << 14);
            g_omh = 0xef008000u; ncap = 0;
            wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, (80u << 12) | 40u, 0, (1024u << 16) | 1024u, 0, 0, &src);
            CHECK(ncap == (key ? 2 : 6), "palette, marker colour %d: %d commands", key, ncap);
            g_omh = 0xef00a000u; ncap = 0;                /* the game's own bilinear: off for the marker colour, put back after */
            wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, (80u << 12) | 40u, 0, (1024u << 16) | 1024u, 0, 0, &src);
            CHECK(ncap == (key ? 6 : 2) && (!key || (((cap[1][0] >> 12) & 3) == 0 && cap[5][0] == g_omh)), "bilinear, marker colour %d: %d commands", key, ncap);
        }
        /* copy mode: through 1-cycle and back, combiner restored */
        g_omh = 0xef000000u | (2u << 20); g_cc_seen = 1; g_cc0 = 0xfc121824u; g_cc1 = 0xff33ffffu; ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, (80u << 12) | 40u, 0, (4096u << 16) | 1024u, 0, 0, 0);
        CHECK(ncap == 8 && cap[7][0] == g_cc0 && cap[7][1] == g_cc1 && (cap[4][1] >> 16) == 1365, "copy rect: %d commands, step %u", ncap, cap[4][1] >> 16);
        for (int k = 0, n = 0; k < ncap; k++)           /* (its colour key and YUV conversion are off in 1-cycle) */
            if (cap[k][0] >> 24 == 0xef && !n++)
                CHECK(!(cap[k][0] & 0x100) && (cap[k][0] >> 9 & 7) == 6, "copy rect: the othermode %08x", cap[k][0]);
        /* left as they are: flipped, marked, nearly full width */
        g_omh = 0xef000000u | (2u << 12); ncap = 0;
        wide2d_rect(0, capture, 0xe5000000u | (240u << 12) | 80u, (80u << 12) | 40u, 1, 2, 0, 0, 0);
        wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, 0x80000000u | (80u << 12) | 40u, 1, 2, 0, 0, 0);
        wide2d_rect(0, capture, 0xe4000000u | (1280u << 12) | 80u, (4u << 12) | 40u, 1, 2, 0, 0, 0);
        CHECK(ncap == 6 && cap[0][0] >> 24 == 0xe5 && ((cap[2][1] >> 12) & 0xfff) == 80 && ((cap[4][1] >> 12) & 0xfff) == 4, "kept rects: %d commands", ncap);
        /* as wide, but well inside the left side and past the right one: text in a wide texture is squeezed */
        ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | (1580u << 12) | 80u, (160u << 12) | 40u, 0, (1024u << 16) | 1024u, 0, 0, 0);
        CHECK(((cap[0][0] >> 24) != 0xe4 || ((cap[0][0] >> 12) & 0xfff) != 1580), "wide text past the right side kept: %d commands", ncap);
        /* othermode tracking: point sampling shown bilinear only while squeezed */
        g_sq2d = 1;
        CHECK(((wide2d_om(0xef000000u, 0) >> 12) & 3) == 2, "point sampling under a squeezed matrix not bilinear");
        g_sq2d = 0;
        CHECK(((wide2d_om(0xef000000u, 0) >> 12) & 3) == 0, "point sampling changed without a squeeze");
        CHECK(!wide2d_pass(0, capture, 0xff100000u | 639u, 0) && g_w2s.cw == 640, "colour image width not tracked");
    }
    layout();
    shapes();
    jit_tests();
    boards();
    game_rules();
    panel_loads();
    replays();
    dma_twice();
    stills();
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
