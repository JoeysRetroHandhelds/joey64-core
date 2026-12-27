/* N64_WIDE and a task run again for an in-between picture (interp_gen.c). The 2D rules go by what the tasks before drew (wide2d.h's state, the stand down and the
 * counts of cameras in f3d.c). A replay starts from what the real task started from, so it decides as that one did, and leaves everything as it found it: the next
 * real task's history is the last real task's. Included by f3d.c after that state. All of it under the front-end lock. */
#ifndef WIDE_REPLAY_H
#define WIDE_REPLAY_H
#include <stdlib.h>
struct wide_replay {
    struct wide2d_state s;
    int32_t k;
    uint32_t cc0, cc1, omh, oml;
    int32_t mp_x[4];
    int cur, pend, cc, om, sq, restore, down, vt, bd;
    int seen, norm, turns, prod, recheck, kind, cam, dma16, bal;
    double box, shape;
};
#define WIDE_REPLAY_EACH(X) \
    X(s, g_w2s) X(k, g_wide_k) X(cc0, g_cc0) X(cc1, g_cc1) X(omh, g_omh) X(oml, g_oml) X(cur, g_wide2d_cur) X(pend, g_ortho_pending) X(cc, g_cc_seen) \
    X(om, g_om_seen) X(sq, g_sq2d) X(restore, g_om_restore) X(down, g_wide_down) X(vt, g_wide_vt) X(bd, g_wide_bd) X(seen, g_wide_seen) X(norm, g_wide_norm) \
    X(turns, g_wide_turns) X(prod, g_prod) X(recheck, g_wide_recheck) X(kind, g_ws_kind) X(cam, g_ws_cam) \
    X(dma16, g_wide_dma16) X(bal, g_wide_dma_bal) X(box, g_wide_box) X(shape, g_wide_shape)
static void wide_replay_get(struct wide_replay *r)
{
#define X(f, g) r->f = g;
    WIDE_REPLAY_EACH(X)
#undef X
    memcpy(r->mp_x, g_mp_x, sizeof(r->mp_x));
}
static void wide_replay_put(const struct wide_replay *r)
{
#define X(f, g) g = r->f;
    WIDE_REPLAY_EACH(X)
#undef X
    memcpy(g_mp_x, r->mp_x, sizeof(g_mp_x));
}
/* a real task is about to run: what it starts from. *to is made the first time; 0: N64_WIDE is off (nothing is made), or no memory */
int armlet_wide_replay_take(struct wide_replay **to)
{
    if (g_wide_on <= 0 || (!*to && !(*to = (struct wide_replay *)malloc(sizeof(**to)))))
        return 0;
    wide_replay_get(*to);
    return 1;
}
/* around a replay. from: that task's (NULL: from here on, as it is) */
static struct wide_replay g_wide_real;
static int g_wide_replays;
void armlet_wide_replay_begin(const struct wide_replay *from)
{
    g_wide_replays = g_wide_on > 0;
    if (!g_wide_replays)
        return;
    wide_replay_get(&g_wide_real);
    if (from)
        wide_replay_put(from);
}
void armlet_wide_replay_end(void)
{
    if (g_wide_replays)
        wide_replay_put(&g_wide_real);
    g_wide_replays = 0;
}
#endif
