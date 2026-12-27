#ifndef WIDE_STILL_H
#define WIDE_STILL_H
/* Joey64 - automatic widescreen (N64_WIDE): the shape of a picture whose microcode's lists are not read (Rare's). Included by f3d.c, which has
 * g_ws_cam and g_ws_seen (the tasks for which a camera still counts), and by tools/wide/test_wide.c, after wide2d.h and wide_shape.h. */
#ifndef WIDE_STILL_IMAGE_ONLY
/* A microcode whose lists are not read goes by its cameras. The last picture had none: does it still show the wide one before it (the scene behind
 * Indiana Jones' inventory, copied in tiles while its page is made)? cam: whether the last three tasks had a camera; sees 192 points of the picture. */
static int g_ws_ok;                             /* the last picture without a camera still showed the wide one */
static int ws_still(uint8_t *ram, int cam)
{
    static int16_t sig[WS_CELLS], prev[2][WS_CELLS];    /* the last picture with a camera, and the two before this */
    int16_t pic[WS_CELLS];
    struct wide2d_win w;
    int box[4];
#ifdef WIDE_TRACE
    static int n;
    if (n++ < 900) armlet_log(M64MSG_INFO, "still: cam %d %d seen %d k %d cw %d ca %06x off %d ok %d", cam, g_ws_cam, g_ws_seen, g_wide_k, g_w2s.cw, g_w2s.ca, wide2d_offscreen(), g_ws_ok);
#endif
    if (g_wide_k <= 0) {
        if (!cam) g_ws_ok = 0;
        return cam;
    }
    /* (its last task drew into an image of its own, or a small texture: that says nothing) */
    if (!g_w2s.cw || !g_w2s.ca || wide2d_offscreen() || (g_w2s.cw < W2_FW_MIN && !g_ws_img_new))
        return cam || g_ws_ok;
    if (cam && g_ws_cam < 3 && g_ws_seen < 3)
        return cam;
    w = wide2d_window();
    box[0] = w.l / 4; box[1] = w.t / 4; box[2] = w.r / 4; box[3] = w.b / 4;
    ws_picture(g_w2s.ca & 0x7fffff, g_w2s.cw, box, ws_rdram, ram, pic);
    if (cam) {
        memcpy(sig, pic, sizeof(sig));
        memcpy(prev[0], pic, sizeof(pic));
        memcpy(prev[1], pic, sizeof(pic));
        return g_ws_ok = 1;
    }
    /* (Mickey's Speedway USA blurs the race behind its pause menu a little more with each picture, in two images that take turns: always 0.9 like
     * one of the two before, less and less like the first. Another screen comes at once and is like none.) */
    if (g_ws_ok) {
        const double a = ws_like(pic, prev[0]), b = ws_like(pic, prev[1]), l = a > b ? a : b, f = ws_like(pic, sig);
        g_ws_ok = f >= 0.6 || l >= 0.88 || (l >= 0.75 && f >= 0.4);
    }
    memcpy(prev[1], prev[0], sizeof(pic));
    memcpy(prev[0], pic, sizeof(pic));
    return g_ws_ok;
}
#endif
/* A colour image is set. A picture's shape goes by the tasks that draw one, so the widest of a task's images counts. */
static inline void ws_image(uint32_t w0)
{
    const int w = (int)(w0 & 0xfff) + 1;
    if (g_ws_img_new || w > g_ws_img)
        g_ws_img = w;
    g_ws_img_new = 0;
}
#ifndef WIDE_STILL_IMAGE_ONLY
/* A task begins, the one before it is done: its camera counts for one task less. Not after one that drew small textures only: Jet Force Gemini
 * draws seven, a task each, between two pictures. One that set no image is as any other (g_ws_img is an earlier task's then). */
static void ws_age(int own)
{
    const int small = own && !g_ws_img_new && g_ws_img && g_ws_img < W2_FW_MIN;
    g_ws_img_new = 1;
    if (g_ws_cam > 0 && !small)
        g_ws_cam--;
    if (g_ws_seen > 0 && !small)
        g_ws_seen--;
}
/* A state is loaded that has its picture's shape with it (1 4:3, 2 wide), or a game starts (0). Cameras seen before say nothing; the state's last
 * picture had one, or none. After a 4:3 one no picture before it is still shown. */
static void ws_still_load(int shape)
{
    g_ws_seen = shape == 2 ? 2 : 0;
    g_ws_cam = g_ws_img = g_ws_img_new = 0;
    if (shape != 2)
        g_ws_ok = 0;
}
#endif
#endif
