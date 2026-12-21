/* Joey64 - tests for src/hle/wide.h (automatic geometry widescreen, dev prototype). Build on the PC:
 *   cc -O1 -I src/hle -o /tmp/test_wide tools/wide/test_wide.c src/hle/f3d_vtx_fx.c -lm && /tmp/test_wide
 * Matrices are made as libultra makes them (guPerspectiveF / guOrthoF, then guMtxF2L's s15.16 split). */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "wide.h"
#include "wide2d.h"

/* wide2d.h's state (f3d.c's in the core) */
int32_t g_wide_k = 49152;
int g_wide2d_cur, g_wide2d_prev, g_ortho_pending, g_cc_seen, g_om_seen, g_sq2d, g_om_restore, g_wide_down;
uint32_t g_cc0, g_cc1, g_omh, g_oml;
struct wide2d_counts g_w2;
static uint32_t cap[32][2];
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

int main(void)
{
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
    }
    {   /* wide_classify: cameras and viewports as measured in save states (aspect, width, height) */
        static const struct { const char *what; double a, w, h; enum wide_kind k; } c[] = {
            { "Super Mario 64", 1.3333, 320, 240, WIDE_NORMAL }, { "Super Mario 64, code", 1.7734, 320, 240, WIDE_ALREADY },
            { "Banjo-Kazooie", 1.3519, 292, 216, WIDE_NORMAL }, { "Banjo-Kazooie, code", 1.7971, 292, 216, WIDE_ALREADY },
            { "Super Smash Bros.", 1.3636, 300, 220, WIDE_NORMAL }, { "Super Smash Bros., 4:3 stage", 1.3333, 300, 220, WIDE_NORMAL },
            { "Donkey Kong 64", 1.3653, 299, 219, WIDE_NORMAL }, { "GoldenEye 007", 1.4545, 320, 220, WIDE_NORMAL },
            { "GoldenEye 007, code", 1.7734, 320, 220, WIDE_ALREADY }, { "GoldenEye 007, letterbox", 1.7778, 320, 180, WIDE_NORMAL },
            { "Cruis'n USA", 1.2788, 320, 240, WIDE_NORMAL }, { "Paper Mario", 1.48, 296, 200, WIDE_NORMAL },
            { "Paper Mario, code", 1.7792, 320, 240, WIDE_ALREADY }, { "Mario Tennis", 1.3393, 384, 224, WIDE_NORMAL },
            { "Mario Tennis, close-up", 1.7143, 384, 224, WIDE_NORMAL }, { "Mario Kart 64, 2 players", 2.6667, 320, 120, WIDE_NORMAL },
            { "Mario Kart 64, 4 players", 1.3333, 160, 120, WIDE_NORMAL }, { "Mario Kart 64, code", 1.7778, 320, 240, WIDE_ALREADY },
            { "Mario Kart 64, 2 players, code", 3.5555, 320, 120, WIDE_ALREADY }, { "Turok 3, 2 players", 2.5936, 284, 109.5, WIDE_NORMAL },
            { "FIFA 98, 512 wide", 1.3333, 512, 240, WIDE_NORMAL }, { "World Cup 98", 2.1333, 512, 240, WIDE_NORMAL },
            { "Hexen (its own camera)", 1.6296, 320, 240, WIDE_OTHER }, { "no viewport yet", 1.48, 0, 0, WIDE_OTHER },
        };
        for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
            enum wide_kind k2 = wide_classify(c[i].a, (int)(c[i].w * 2), (int)(c[i].h * 2));
            CHECK(k2 == c[i].k, "%s: %d, expected %d", c[i].what, k2, c[i].k);
            CHECK(wide_classify(c[i].a, (int)(c[i].w * 2), -(int)(c[i].h * 2)) == c[i].k, "%s: a negative scale", c[i].what);
        }
    }
    {   /* wide2d.h (CX-1220-069): the shared F3DEX / F3DEX2 2D rules */
        struct f3d_mtx o;
        double hud[4][3] = { { 20, 20, 0 }, { 100, 20, 0 }, { 20, 40, 0 }, { 100, 40, 0 } };
        double full[4][3] = { { 0, 0, 0 }, { 320, 0, 0 }, { 0, 240, 0 }, { 320, 240, 0 } };
        double past[2][3] = { { -40, 0, 0 }, { 100, 0, 0 } };
        ortho(&o, 0, 320, 0, 240, -10, 10, 1);
        g_wide2d_cur = 1;
        g_ortho_pending = 0;
        CHECK(!wide2d_batch(&o, hud, 4), "batch decided without a pending orthographic recompute");
        wide2d_recompute(&o);
        CHECK(g_ortho_pending, "orthographic recompute not pending");
        CHECK(wide2d_batch(&o, hud, 4) && g_sq2d, "a HUD batch not squeezed");
        CHECK(!g_ortho_pending, "pending after the batch");
        wide2d_recompute(&o);
        CHECK(!g_sq2d && g_om_restore, "a new recompute did not end the squeezed state");
        g_om_restore = 0;
        CHECK(!wide2d_batch(&o, full, 4) && !g_sq2d, "a full-screen batch squeezed");
        wide2d_recompute(&o);
        CHECK(!wide2d_batch(&o, past, 2), "a batch past the edge squeezed");
        g_wide2d_cur = g_wide2d_prev = 0;
        wide2d_recompute(&o);
        CHECK(!wide2d_batch(&o, hud, 4), "squeezed with nothing widened");
        g_wide2d_cur = 1;
        g_wide_down = 1;
        wide2d_recompute(&o);
        CHECK(!wide2d_batch(&o, hud, 4) && !wide2d_on(), "squeezed after standing down (a widescreen code)");
        g_wide_down = 0;
        persp(&o, 45, 4.0f / 3, 100, 12800, 1);
        wide2d_recompute(&o);
        CHECK(!g_ortho_pending, "a perspective left pending");
        /* rectangles: 1-cycle bilinear, x 20 .. 60 at 320 wide -> about the centre by 0.75, the step 1/0.75 */
        g_om_seen = 1; g_omh = 0xef000000u | (0u << 20) | (2u << 12); g_oml = 0x00504240u; g_sq2d = 0;
        ncap = 0;
        CHECK(!wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, (80u << 12) | 40u, 0, (1024u << 16) | 1024u, 0, 0), "rect emit failed");
        CHECK(ncap == 2, "bilinear rect: %d commands", ncap);
        CHECK(((cap[0][1] >> 12) & 0xfff) == 220 && ((cap[0][0] >> 12) & 0xfff) == 340, "rect x %u .. %u (want 220 .. 340)", (cap[0][1] >> 12) & 0xfff, (cap[0][0] >> 12) & 0xfff);
        CHECK((cap[1][1] >> 16) == 1365, "rect step %u (want 1365)", cap[1][1] >> 16);
        /* point-sampled at 1x: drawn bilinear, the mode put back */
        g_omh = 0xef000000u; ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, (80u << 12) | 40u, 0, (1024u << 16) | 1024u, 0, 0);
        CHECK(ncap == 6 && ((cap[1][0] >> 12) & 3) == 2 && cap[5][0] == g_omh, "point rect: %d commands", ncap);
        /* copy mode: through 1-cycle and back, combiner restored */
        g_omh = 0xef000000u | (2u << 20); g_cc_seen = 1; g_cc0 = 0xfc121824u; g_cc1 = 0xff33ffffu; ncap = 0;
        wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, (80u << 12) | 40u, 0, (4096u << 16) | 1024u, 0, 0);
        CHECK(ncap == 8 && cap[7][0] == g_cc0 && cap[7][1] == g_cc1 && (cap[4][1] >> 16) == 1365, "copy rect: %d commands, step %u", ncap, cap[4][1] >> 16);
        /* left as they are: flipped, marked, nearly full width */
        g_omh = 0xef000000u | (2u << 12); ncap = 0;
        wide2d_rect(0, capture, 0xe5000000u | (240u << 12) | 80u, (80u << 12) | 40u, 1, 2, 0, 0);
        wide2d_rect(0, capture, 0xe4000000u | (240u << 12) | 80u, 0x80000000u | (80u << 12) | 40u, 1, 2, 0, 0);
        wide2d_rect(0, capture, 0xe4000000u | (1280u << 12) | 80u, (4u << 12) | 40u, 1, 2, 0, 0);
        CHECK(ncap == 6 && cap[0][0] >> 24 == 0xe5 && ((cap[2][1] >> 12) & 0xfff) == 80 && ((cap[4][1] >> 12) & 0xfff) == 4, "kept rects: %d commands", ncap);
        /* othermode tracking: point sampling shown bilinear only while squeezed */
        g_sq2d = 1;
        CHECK(((wide2d_om(0xef000000u, 0) >> 12) & 3) == 2, "point sampling under a squeezed matrix not bilinear");
        g_sq2d = 0;
        CHECK(((wide2d_om(0xef000000u, 0) >> 12) & 3) == 0, "point sampling changed without a squeeze");
        CHECK(wide2d_rdp(0xff100000u | 639u, 0) && w2_cw == 640, "colour image width not tracked");
    }
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
