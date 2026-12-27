/* Joey64: automatic widescreen for microcodes without a native build: their camera matrices, squeezed as they are loaded.
 * Included by f3d.c and by tools/wide/test_wide.c. */
/* a camera as it is loaded, the game's own aspect (N64_WIDE_OWN) too */
static int wide_dma_squeeze(uint32_t *w, int32_t k)
{
    int r = g_wide_own > 0 ? wide_words_squeeze_in(w, k, 0.99 * g_wide_own, 1.01 * g_wide_own) : 0;
    if (r != 1 && g_wide_shape > 1.5)                   /* (no viewport is known here: one of the letterbox's shape is the game's own) */
        r = wide_words_squeeze_in(w, k, 0.975 * g_wide_shape, 1.025 * g_wide_shape);
    return r == 1 ? 1 : wide_words_squeeze(w, k);
}

/* the recompiler's 64-byte copies from RDRAM to DMEM, with N64_WIDE on (rsp_wide_dma, parallel-RSP's cp0.cpp): microcodes without a native
 * build. Their 2D isn't corrected. Once a 16:9 camera was seen here the picture is a widescreen code's, and nothing more is squeezed. */
static unsigned long g_wide_dma_n;
static struct { uint32_t w[32][16]; unsigned n; } g_wide_ours;   /* the last matrices squeezed here: a microcode that changes to another one saves and loads them again */
/* A widescreen code's cameras are 16:9 and never squeezed again. One such matrix is only left alone itself (Dark Rift, Ken Griffey Jr.'s Slugfest);
 * with 8 more of them than of the game's own the rest are left alone too, until those lead by 8. */
static int wide_dma_vote(int r)
{
    g_wide_dma_bal += r == 2 ? g_wide_dma_bal < 32 : r == 1 ? -(g_wide_dma_bal > -32) : 0;
    if (g_wide_dma_bal >= 8) g_wide_dma16 = 1;
    if (g_wide_dma_bal <= -8) g_wide_dma16 = 0;
    return g_wide_dma16;
}
static int wide_dma_ours(const uint32_t *w)
{
    for (unsigned i = 0; i < 32 && i < g_wide_ours.n; i++)
        if (!memcmp(g_wide_ours.w[i], w, sizeof(g_wide_ours.w[i])))
            return 1;
    return 0;
}
void armlet_wide_dma(uint32_t *w)
{
    int r;
    if (g_wide_on <= 0 || g_wide_paused || g_wide_down)
        return;
    if (wide_dma_ours(w)) {                             /* (before its shape is asked: squeezed, it can be a letterbox's; it was counted when it was squeezed) */
        g_ws_seen = 3;                                  /* (in a picture drawn at 4:3 too: the next one is wide) */
        if (g_wide_k <= 0)
            return;
        if (g_wj.on && g_wj.cam == ~0u)
            g_wj.cam = g_wj.n;
        if (g_wide_panel)
            wj_mark(0);
        return;
    }
    if (g_wide_dma16) {                                 /* (a flyover's 16:9 cameras are over: this one's own come back) */
        uint32_t m[16];
        memcpy(m, w, sizeof(m));
        if (wide_dma_vote(wide_dma_squeeze(m, g_wide_on)))
            return;
    }
    if (g_wide_k <= 0) {                                /* a picture drawn at 4:3: the next one is wide if this has a camera */
        uint32_t m[16];
        memcpy(m, w, sizeof(m));
        if (g_ws_seen < 3 && wide_dma_squeeze(m, g_wide_on) == 1)
            g_ws_seen = 3;
        return;
    }
    r = wide_dma_squeeze(w, g_wide_k);
    if (r && g_wj.on && g_wj.cam == ~0u)
        g_wj.cam = g_wj.n;
    if (g_wide_panel && (r || wj_is_picture(w)))
        wj_mark(!r);
    if (r == 2) {
        if (wide_dma_vote(2))
            armlet_log(M64MSG_INFO, "wide: a microcode without a native build loads a widescreen camera: its matrices are left alone while most are");
    } else if (r == 1) {
        memcpy(g_wide_ours.w[g_wide_ours.n & 31], w, sizeof(g_wide_ours.w[0]));
        g_wide_ours.n = g_wide_ours.n < 63 ? g_wide_ours.n + 1 : 32;       /* (stays past 32 once all are filled) */
        wide_dma_vote(1);
        g_ws_seen = 3;
        g_wide2d_cur = 1;
        if (g_wide_dma_n++ % 4096 == 0)
            armlet_log(M64MSG_INFO, "wide: a microcode without a native build: camera matrix %lu squeezed as it was loaded", g_wide_dma_n);
    }
}
