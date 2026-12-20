/* Joey64 - tests for src/hle/wide.h (automatic geometry widescreen, dev prototype). Build on the PC:
 *   cc -O1 -I src/hle -o /tmp/test_wide tools/wide/test_wide.c src/hle/f3d_vtx_fx.c -lm && /tmp/test_wide
 * Matrices are made as libultra makes them (guPerspectiveF / guOrthoF, then guMtxF2L's s15.16 split). */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "wide.h"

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
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
