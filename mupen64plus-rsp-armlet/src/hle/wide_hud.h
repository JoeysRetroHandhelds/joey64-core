/* Place a complete HUD group after the normal widescreen sampling calculations.
 * Coordinates in the profiles are original 320x240 pixels, including the last
 * pixel in copy mode. The displacement is in output pixels before upscaling. */
struct wide_hud_part { int x, y, w, h; };
struct wide_hud_group {
    int profile, dx, required, count;
    struct wide_hud_part part[11];
};

/* Split views can switch back to a full viewport before drawing the HUD.
 * Remember the off-centre half-height views for the rest of this task. */
static inline int wide_hud_split_view(int sy, int ty)
{
    return abs(abs(sy)-240) <= 32 && abs(abs(ty-480)-240) <= 32;
}

/* Coordinates in quarter pixels for groups with fractional origins or
 * elements separated by matrix changes instead of adjacent rectangles. */
static inline int wide_hud_counters(struct wide2d_state *s, int profile, int x, int y, int w, int h)
{
    if (profile == W2_HUD_BANJO)
        return s->vw[2] == 1168 && s->vw[3] == 864 && x == 286 && y == 72 && w == 52 && h == 80 ? -144 : 0;
    if (profile == W2_HUD_DIDDY) {
        if (s->hud.split) return 0;
        /* Position grows when changing place. The lap and time groups
         * straddle the banana counter, which stays in the middle. */
        if (y == 64 && x >= 48 && x <= 116 && w >= 96 && w <= 160 && abs(4*h-5*w) <= 4) return -160;
        if (x == 416 && y == 64 && w == 96 && h == 48) s->hud.left = -160;
        if (!s->hud.left) return 0;
        if ((x == 416 && y == 64 && w == 96 && h == 48) ||
            (x == 216 && y == 72 && w == 128 && h == 76) ||
            (w == 64 && h == 64 && (((x == 372 || x == 456) && y == 124) ||
                                    (x == 416 && y == 128)))) return s->hud.left;
        if (x == 956 && y == 64 && w == 96 && h == 48) s->hud.map = 160;
        if ((x == 956 && y == 64 && w == 96 && h == 48) ||
            (x >= 824 && x <= 1116 && (y == 124 || y == 132) && w == 64 && h == 64)) return s->hud.map;
        return 0;
    }
    if (profile == W2_HUD_GOLDENEYE) {
        if (x == 1036 && y == 816 && w == 20 && h == 48) s->hud.ammo = 160;
        else if (w != 24 || h != 32 || y < 824 || y > 832 ||
                 !((x >= 908 && x <= 1000) || (x >= 1068 && x <= 1160))) s->hud.ammo = 0;
        return s->hud.ammo;
    }
    if (s->hud.cover) return 0;
    if (x == 98 && y == 82 && w == 43 && h == 43) s->hud.hearts = -156;
    if (!s->hud.hearts) return 0;
    if ((w == 43 && h == 43 && (y == 82 || y == 122) && x >= 98 && x <= 458 && (x-98)%40 == 0) ||
        (y == 824 && h == 64 && ((x == 104 && w == 64) ||
          (w == 32 && (x == 168 || x == 200 || x == 232)))) ||
        (y == 136 && h == 64 && ((w == 32 && (x == 72 || x == 296 || x == 488)) ||
          (x == 104 && (w == 192 || w == 384)))) ||
        (x == 104 && y == 148 && h == 28 && w <= 384)) return s->hud.hearts;
    if (x == 936 && y == 600 && w == 256 && h == 288) return s->hud.map = 156;
    if (x == 640 && y == 68 && w == 116 && h == 116) s->hud.buttons = 156;
    if ((x == 640 && y == 68 && w == h && (w == 116 || w == 120)) ||
        (w == h && (w == 108 || w == 96) && (((x == 908 || x == 1084) && y == 72) || (x == 996 && y == 136))) ||
        (w == 32 && h == 32 && ((y == 140 && (x == 912 || x == 936 || x == 1088 || x == 1112)) ||
                                (y == 204 && (x == 1000 || x == 1024))))) return s->hud.buttons;
    return 0;
}

static inline int wide_hud_shift(struct wide2d_state *s, int profile, int scale, int world,
                                 const struct wide2d_win *w, uint32_t w0, uint32_t w1)
{
    static const struct wide_hud_group groups[] = {
        /* Lives, stars and camera. The last digit of each counter is optional. */
        {W2_HUD_MARIO, -34, 3, 4, {{22,15,16,16},{38,15,16,16},{54,15,16,16},{66,15,16,16}}},
        {W2_HUD_MARIO,  34, 3, 4, {{242,15,16,16},{258,15,16,16},{272,15,16,16},{284,15,16,16}}},
        /* Camera with the up arrow, then the pair with an optional down arrow. */
        {W2_HUD_MARIO,  34, 3, 3, {{266,205,16,16},{282,205,16,16},{270,197,8,8}}},
        {W2_HUD_MARIO,  34, 2, 3, {{266,205,16,16},{282,205,16,16},{270,221,8,8}}},
        /* Lap and timer. */
        {W2_HUD_KART, -40, 2, 2, {{67,24,32,8},{95,17,32,16}}},
        {W2_HUD_KART,  40, 9, 9, {{193,17,32,16},{228,17,8,16},{236,17,8,16},{244,17,8,16},
                         {252,17,8,16},{260,17,8,16},{268,17,8,16},{276,17,8,16},{284,17,8,16}}},
        /* Course outline followed by the racers. A negative x means a marker
         * inside the first piece, including a half-marker around the border. */
        {W2_HUD_KART, 16, 9, 9, {{239,122,64,96},{-1,0,8,8},{-1,0,8,8},{-1,0,8,8},{-1,0,8,8},
                        {-1,0,8,8},{-1,0,8,8},{-1,0,8,8},{-1,0,8,8}}},
        /* Lap panel, course with position marker, total and lap timers. */
        {W2_HUD_AEROGAUGE,-32,3,3,{{22,197,29,19},{23,204,29,5},{20,194,44,30}}},
        {W2_HUD_AEROGAUGE,-32,2,2,{{20,70,80,102},{-1,0,8,8}}},
        {W2_HUD_AEROGAUGE,32,9,9,{{170,16,20,15},{190,16,6,15},{196,16,20,15},{216,16,20,15},
                    {236,16,6,15},{242,16,20,15},{262,16,20,15},{282,16,20,15},{107,23,62,8}}},
        {W2_HUD_AEROGAUGE,32,11,11,{{171,31,56,8},{228,33,20,6},{228,41,20,6},{249,33,8,6},
                      {257,33,2,6},{259,33,8,6},{267,33,8,6},{275,33,2,6},{277,33,8,6},
                      {285,33,8,6},{293,33,8,6}}},
        /* Match clock, separate from the panels along the bottom. */
        {W2_HUD_SMASH,39,5,5,{{226,21,12,18},{241,21,12,18},{267,21,12,18},{282,21,12,18},{257,22,6,16}}}
    };
    const struct wide2d_run *q = &s->rr;
    int id = q->i - 1;
    if (!s->hud.n) s->hud.marker = 0;
    if (profile == W2_HUD_OCARINA || profile == W2_HUD_GOLDENEYE ||
        profile == W2_HUD_BANJO || profile == W2_HUD_DIDDY) {
        if (!world || scale != 49152 || w->l || w->r != (profile == W2_HUD_BANJO ? 1168 : 1280) ||
            w->b-w->t < 800 || (w0 >> 24) != 0xe4) return 0;
        if ((profile == W2_HUD_OCARINA || profile == W2_HUD_GOLDENEYE) &&
            (s->vw[0] || s->vw[2] != 1280 || s->vw[3]-s->vw[1] < 800)) return 0;
        const int x = (w1>>12)&4095, y = w1&4095;
        return wide_hud_counters(s, profile, x, y, (int)((w0>>12)&4095)-x, (int)(w0&4095)-y);
    }
    const int inset = profile == W2_HUD_SMASH ? 40 : 0;
    /* Allow the inset race frame to be one pixel wider on one side. */
    const int border = profile == W2_HUD_AEROGAUGE ? 64 : inset;
    if (!world || scale != 49152 || w->l < 0 || w->l > border ||
        abs(w->r + w->l - 1280) > (profile == W2_HUD_AEROGAUGE ? 4 : 0) || w->b - w->t < 800 ||
        s->vw[0] != inset || s->vw[2] != 1280-inset || s->vw[3] - s->vw[1] < 800 ||
        (w0 >> 24) != 0xe4) {
        s->hud.n = 0;
        return 0;
    }
    /* The speedometer is a separate run, before both timed panels. */
    if (profile == W2_HUD_AEROGAUGE && !s->hud.anchor) {
        if (((w1>>12)&4095) == 988 && (w1&4095) == 688 &&
            ((w0>>12)&4095) == 1200 && (w0&4095) == 896) s->hud.anchor = 1;
        return 0;
    }
    if (id < 0 || id >= q->n || q->np != q->n) {
        s->hud.n = 0;
        return 0;
    }
    const struct wide2d_piece *p = q->p + id;
    if (p->l != (int)(w1 >> 12 & 4095) || p->t != (int)(w1 & 4095)) {
        s->hud.n = 0;
        return 0;
    }
    /* Lookahead assumes the first rectangle's cycle type. An inclusive copy
     * endpoint may become exclusive later in the run, restarting the lookahead.
     * Keep the matched positions across that boundary. */
    if (s->hud.n) {
        const struct wide2d_piece *next = s->hud.next + --s->hud.n;
        if (next->l == p->l && next->t == p->t && abs(next->r-p->r) <= 4 && abs(next->b-p->b) <= 4)
            return s->hud.dx;
        s->hud.n = s->hud.marker = 0;
    }
    for (unsigned j = 0; j < sizeof(groups)/sizeof(groups[0]); j++) {
        const struct wide_hud_group *g = &groups[j];
        if (profile != g->profile || q->n - id < g->required || p->l != g->part[0].x*4 || p->t != g->part[0].y*4)
            continue;
        int n = 0;
        for (; n < g->count && id+n < q->n; n++) {
            const struct wide_hud_part *a = &g->part[n];
            const struct wide2d_piece *r = p+n;
            if (a->x < 0) {
                if (r->l < p->l-16 || r->l > p->r-16 || r->t < p->t-16 || r->t > p->b-16) break;
            } else if (r->l != a->x*4 || r->t != a->y*4) break;
            if (abs(r->r-r->l-a->w*4) > 4 || abs(r->b-r->t-a->h*4) > 4) break;
        }
        if (n < g->required) continue;
        if (profile == W2_HUD_KART) {
            /* The results page repeats the lap and map below a list of
             * split times. Only the live race starts with the single clock. */
            if (g->part[0].x == 193) s->hud.anchor = 1;
            if (!s->hud.anchor) continue;
            if (g->dx < 0) s->hud.left = g->dx*4;
        }
        s->hud.marker = profile == W2_HUD_KART && g->part[1].x < 0;
        s->hud.bounds = *p;
        s->hud.n = n-1;
        for (int k = 1; k < n; k++) s->hud.next[n-1-k] = p[k];
        return s->hud.dx = g->dx*4;
    }
    return 0;
}

/* The moving player icon is a rotated quad, after the fixed map symbols.
 * Only translate this batch's local viewport, never the following drawing. */
static inline int wide_hud_flat(struct wide2d_state *s, const struct f3d_mtx *mp,
                                  const double (*v)[3], unsigned n)
{
    const int marker = s->hud.marker;
    const int row = g_wide_hud == W2_HUD_BANJO && s->vp_sx == 584 && s->vp_tx == 584;
    const int dot = g_wide_hud == W2_HUD_DIDDY && s->hud.map && n == 1;
    /* With one heart or less remaining the pulse precedes every fixed heart.
     * Require the same texture format, draw mode and full view before it can start a row. */
    const int first = g_wide_hud == W2_HUD_OCARINA && !s->hud.hearts && !s->hud.cover && n == 4 &&
                      s->ti_w0 == 0xfd700000 && g_oml == 0x00504240 &&
                      !s->vw[0] && s->vw[2] == 1280 && s->vw[3]-s->vw[1] >= 800;
    if (!marker && !s->hud.left && !s->hud.hearts && !row && !first) return 0;
    s->hud.marker = 0;
    if (row) {
        if (n != 4 && n != 8) return 0;
    } else if (s->hud.n || (n != 4 && !(s->hud.map && n == 3) && !dot) ||
               s->vp_sx != 640 || s->vp_tx != 640) return 0;
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    for (unsigned i = 0; i < n; i++) {
        double x = 0, y = 0, w = 0;
        for (int k = 0; k < 4; k++) {
            double f = k == 3 ? 1.0 : v[i][k];
            x += f * wide_mtx_get(mp,k,0);
            y += f * wide_mtx_get(mp,k,1);
            w += f * wide_mtx_get(mp,k,3);
        }
        if (dot ? fabs(w-160.0*65536) > 3276 : w != 65536) return 0;
        x = 640 + (row ? 640/0.75 : 640)*x/w;
        y = 480 - 480*y/w;
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
    }
    if (row) {
        if (n == 8 && fabs(x0-32) <= 5 && fabs(y0-24) <= 5 && fabs(x1-312) <= 5 && fabs(y1-192) <= 5)
            return -144;
        if (n == 4 && x0 >= 334 && x1 <= 1080 && y0 >= 28 && y1 <= 208 &&
            fabs(x1-x0-96) <= 5 && fabs(y1-y0-80) <= 5) return -144;
        return 0;
    }
    if (dot) return x0 >= 864 && x0 <= 1260 && y0 >= 540 && y0 <= 920 ? s->hud.map : 0;
    if (s->hud.hearts || first) {
        if (n == 3 && x0 >= 904 && x1 <= 1224 && y0 >= 568 && y1 <= 920 &&
            x1-x0 <= 44 && y1-y0 <= 44) return s->hud.map;
        /* The beating heart reaches 16 pixels. Allow one quarter pixel
         * for matrix rounding and keep the quad on a heart slot. */
        if (n == 4 && x0 >= 84 && x1 <= 516 && y0 >= 64 && y1 <= 180 &&
            x1-x0 >= 36 && x1-x0 <= 65 && y1-y0 >= 36 && y1-y0 <= 65) {
            const double x = (x0+x1)*0.5, y = (y0+y1)*0.5;
            if (first)
                return fabs(x-120) <= 4 && fabs(y-102) <= 4 ? (s->hud.hearts = -156) : 0;
            if (fabs(x - 40*round(x/40)) <= 4 && (fabs(y-102) <= 4 || fabs(y-142) <= 4))
                return s->hud.hearts;
        }
        return 0;
    }
    if (s->hud.left) {
        /* The left counter and these flat sprites are one column. Match
         * the portraits, their badges and the place number in source pixels. */
        static const struct { int x,y,w,h,rows; } column[] = {
            {24,19,31,31,4}, {23,34,15,15,4}, {20,184,63,31,1}
        };
        for (unsigned i = 0; i < sizeof(column)/sizeof(column[0]); i++) {
            /* Each row slides in from the left at a different time. */
            if (x0 < -4*column[i].w || x0 > 4*column[i].x+3 || fabs(x1-x0-4*column[i].w) > 4 ||
                fabs(y1-y0-4*column[i].h) > 4) continue;
            for (int r = 0; r < column[i].rows; r++)
                if (fabs(y0-4*(column[i].y + r*32)) <= 3) return s->hud.left;
        }
    }
    if (!marker) return 0;
    const struct wide2d_piece *b = &s->hud.bounds;
    if (x1-x0 < 24 || x1-x0 > 44 || y1-y0 < 24 || y1-y0 > 44 ||
        x0+x1 < 2*b->l || x0+x1 > 2*b->r || y0+y1 < 2*b->t || y0+y1 > 2*b->b) return 0;
    return s->hud.dx;
}
