/* N64_WIDE_BOARD=<unpack>/<base>/<slots>/<n>[/<base>/<slots>/<n>] (hex, set for a game): Mario Party's painted boards. A board is a painting of 64x48 tiles, each packed by itself
 * on the cartridge; the game unpacks and draws those the 4:3 picture shows. Here the tiles the wide picture shows are drawn instead, unstretched: the game's own
 * where it has them, the others unpacked by the game's own routine (wide_cpu.h, on private pages) into memory above 4 MB, which the game never uses.
 * Where the painting ends its last column of tiles goes on mirrored. Mario Party 3 keeps two paintings, each with its own slots.
 *   unpack: the routine (source, 64x48 16-bit destination, 64, work memory); base: where the game keeps the painting's cartridge address (a table of offsets:
 *   the header, then the tiles from the bottom row up); slots: the game's unpacked tiles, n of 20 bytes: in use, number (16 bits each), pixels, packed data still waiting, ..
 * In Mario Party 2 and 3 the painting's first tile is the tables all others need (the game sets them up as it loads the painting), and a tile starts with "HVQS",
 * or with 3 and its size: packed without them (wb_plain). */
#ifndef WIDE_BOARD_H
#define WIDE_BOARD_H
#include "wide_cpu.h"
extern const uint8_t *joey64_cart_rom(uint32_t *size, uint32_t *ram) __attribute__((weak));     /* mupen64plus-core main.c: words in host order */
#define WB_OWN 48                               /* the tiles kept here */
#define WB_MEM 0x500000u                        /* each: 16 bytes (magic, base, number, 0), then the pixels */
#define WB_STEP 0x1810u
#define WB_MAGIC 0x57424f31u
static struct { uint32_t fn, sets; int asked; } g_wb;
static struct { uint32_t tasks, use[WB_OWN]; } g_wbs;
static struct wb_set { uint32_t basep, slots, n;        /* a painting's place in the game */
    uint32_t base, cols, rows, tables, first; int have_first; } g_wbset[2], *g_b = g_wbset;     /* the one in it; g_b: the set looked at */
static uint32_t wb_ram32(const void *ram, uint32_t a) { return *(const uint32_t *)((const uint8_t *)ram + (a & 0x7ffffc)); }
static uint32_t wb_rom32(const uint8_t *rom, uint32_t size, uint32_t a) { return a + 4 <= size && !(a & 3) ? *(const uint32_t *)(rom + a) : 0; }

static int wb_on(void)
{
    if (!g_wb.asked) {
        const char *e = getenv("N64_WIDE_BOARD");
        struct wb_set *a = g_wbset;
        int got = 0;
        g_wb.asked = 1;
        if (!e || (got = sscanf(e, "%x/%x/%x/%x/%x/%x/%x", &g_wb.fn, &a->basep, &a->slots, &a->n, &a[1].basep, &a[1].slots, &a[1].n)) < 4
            || a->n > 64 || a[1].n > 64)
            g_wb.fn = 0;
        g_wb.sets = got == 7 ? 2 : 1;
        if (g_wb.fn)
            armlet_log(M64MSG_INFO, "wide: N64_WIDE_BOARD, the painted board drawn on at the sides");
    }
    return g_wb.fn != 0;
}
/* the painting in use: its grid; 0 when there is none */
static int wb_painting(const void *ram, const uint8_t *rom, uint32_t size)
{
    const uint32_t base = wb_ram32(ram, g_b->basep);
    if (base != g_b->base || !g_b->cols) {
        const uint32_t h = base + wb_rom32(rom, size, base + 4), c = wb_rom32(rom, size, h + 8), r = wb_rom32(rom, size, h + 12);
        g_b->base = base; g_b->cols = 0;
        if (!base || wb_rom32(rom, size, h) != 64 || wb_rom32(rom, size, h + 4) != 48 || !c || !r || c > 32 || r > 32 || wb_rom32(rom, size, base) < c * r + 2)
            return 0;
        g_b->cols = c; g_b->rows = r;
        g_b->tables = wb_rom32(rom, size, base + wb_rom32(rom, size, base + 8)) == 0x4856512du;      /* "HVQ-" */
    }
    return 1;
}
/* before a task: a board (a painting larger than the picture) is shown, with tiles unpacked. A painting of one picture has nothing beyond its sides and stays at 4:3.
 * The word after the painting's address: flags (1 shown) */
int wide_board_now(const void *ram)
{
    const uint8_t *rom;
    uint32_t size = 0, dram = 0;
    if (!wb_on() || !joey64_cart_rom || !(rom = joey64_cart_rom(&size, &dram)) || dram < 0x800000)
        return 0;
    for (g_b = g_wbset; g_b < g_wbset + g_wb.sets; g_b++) {
        if (!(wb_ram32(ram, g_b->basep + 8) >> 16 & 1) || !wb_painting(ram, rom, size) || g_b->cols * 64 <= 320)
            continue;
        for (uint32_t i = 0; i < g_b->n; i++)
            if (wb_ram32(ram, g_b->slots + 20 * i) >> 16 && wb_ram32(ram, g_b->slots + 20 * i + 4))
                return 1;
    }
    return 0;
}
/* a tile packed the plain way, len bytes at rom + o: 32 flags at a time, the highest first; 1 a byte as it is, 0 a piece from before: 4 bits its length - 2
 * (0: the next byte + 18), 12 bits how far back - 1. 1: done */
static int wb_plain(uint32_t *px, const uint8_t *rom, uint32_t o, uint32_t len)
{
    uint8_t *out = (uint8_t *)px;
    const uint32_t end = o + len;
    uint32_t at = 0, flags = 0;
    int left = 0;
    #define WB_NEXT() (o < end ? rom[o++ ^ 3] : (o = end + 1, 0u))
    while (at < 0x1800) {
        if (!left--) {
            flags = WB_NEXT() << 24; flags |= WB_NEXT() << 16; flags |= WB_NEXT() << 8; flags |= WB_NEXT();
            left = 31;
        }
        if (flags >> 31)
            out[at++ ^ 3] = (uint8_t)WB_NEXT();
        else {
            const uint32_t h = WB_NEXT(), v = h << 8 | WB_NEXT(), back = (v & 0xfff) + 1;
            uint32_t k = v >> 12 ? (v >> 12) + 2 : WB_NEXT() + 18;
            if (back > at)
                return 0;
            for (; k && at < 0x1800; k--, at++) out[at ^ 3] = out[(at - back) ^ 3];
        }
        flags <<= 1;
        if (o > end)
            return 0;
    }
    #undef WB_NEXT
    return 1;
}
/* the unpacked tile's address, 0 when it can't be had */
static uint32_t wb_tile(struct hle_task *t, const uint8_t *rom, uint32_t size, uint32_t idx, int peek)
{
    static struct wide_cpu *c;
    static uint32_t px[4 + 0x600];
    uint32_t best = 0, a, o, len, src = 0x80700000u;
    int plain;
    for (uint32_t i = 0; i < g_b->n; i++) {
        const uint32_t e = g_b->slots + 20 * i, w = hle_rd32(t, e);
        if ((w & 0xffff) == idx && w >> 16 && !hle_rd32(t, e + 8) && hle_rd32(t, e + 4))
            return hle_rd32(t, e + 4) & 0xffffff;
    }
    for (uint32_t i = 0; i < WB_OWN; i++) {
        a = WB_MEM + i * WB_STEP;
        if (hle_rd32(t, a) == WB_MAGIC && hle_rd32(t, a + 4) == g_b->base && hle_rd32(t, a + 8) == idx) {
            g_wbs.use[i] = g_wbs.tasks;
            return a + 16;
        }
        if (g_wbs.use[i] < g_wbs.use[best]) best = i;
    }
    if (peek)
        return 0;
    o = wb_rom32(rom, size, g_b->base + 4 + 4 * (idx + g_b->tables));
    len = wb_rom32(rom, size, g_b->base + 8 + 4 * (idx + g_b->tables)) - o;
    o += g_b->base;
    if (len < 0x20 || len > 0x4000 || o + len > size || (!c && !(c = (struct wide_cpu *)malloc(sizeof(*c)))))
        return 0;
    plain = g_b->tables && wb_rom32(rom, size, o) == 3;
    if (!plain) wcpu_reset(c, t->rdram, 0x800000);
    for (uint32_t i = 0; i < len && !plain; i++)
        wcpu_s8(c, src + i, rom[(o + i) ^ 3]);
    if (plain ? !wb_plain(px + 4, rom, o + 8, len - 8) : wcpu_call(c, g_wb.fn, src + 4 * g_b->tables, 0x80710000u, 64, 0x80720000u, 0x807f0000u, 4000000)) {
        static int said;
        if (!said++) armlet_log(M64MSG_WARNING, "wide: N64_WIDE_BOARD: tile %u of the painting at %x can't be unpacked", idx, g_b->base);
        return 0;
    }
    px[0] = WB_MAGIC; px[1] = g_b->base; px[2] = idx; px[3] = 0;
    for (uint32_t i = 0; i < 0x600 && !plain; i++) px[4 + i] = wcpu_l32(c, 0x80710000u + 4 * i);
    g_wbs.use[best] = g_wbs.tasks;
    hle_rdram_write(t, WB_MEM + best * WB_STEP, px, sizeof(px));
    return WB_MEM + best * WB_STEP + 16;
}
/* the same tile the other way round */
static uint32_t wb_mirror(struct hle_task *t, const uint8_t *rom, uint32_t size, uint32_t idx)
{
    static uint32_t px[4 + 0x600];
    const uint32_t from = wb_tile(t, rom, size, idx, 0), id = idx | 0x10000;
    uint32_t best = 0, a;
    if (!from)
        return 0;
    for (uint32_t i = 0; i < WB_OWN; i++) {
        a = WB_MEM + i * WB_STEP;
        if (hle_rd32(t, a) == WB_MAGIC && hle_rd32(t, a + 4) == g_b->base && hle_rd32(t, a + 8) == id) {
            g_wbs.use[i] = g_wbs.tasks;
            return a + 16;
        }
        if (g_wbs.use[i] < g_wbs.use[best]) best = i;
    }
    px[0] = WB_MAGIC; px[1] = g_b->base; px[2] = id; px[3] = 0;
    for (uint32_t i = 0; i < 0x600; i++) {
        const uint32_t v = hle_rd32(t, from + 4 * ((i & ~31u) + 31 - (i & 31)));
        px[4 + i] = v << 16 | v >> 16;
    }
    g_wbs.use[best] = g_wbs.tasks;
    hle_rdram_write(t, WB_MEM + best * WB_STEP, px, sizeof(px));
    return WB_MEM + best * WB_STEP + 16;
}
/* one half tile (64x24) at sx, sy in the 4:3 picture's pixels */
static int wb_half(void *ctx, wide_emit_fn emit, uint32_t img, int sx, int sy, int c)
{
    const int soft = wide_soften();
    int64_t nxl = c + ((int64_t)(sx * 4 - c) * g_wide_k >> 16), nxh = c + ((int64_t)(sx * 4 + 256 - c) * g_wide_k >> 16), nd = (1024ll << 16) / g_wide_k;
    int32_t tt = 0;
    int yl = sy * 4, yh = yl + 96;
    uint32_t h1;
    if (yl < 0) { tt = -yl * 8; yl = 0; }
    if (nxh <= nxl || yh <= yl)
        return 0;
    h1 = (uint16_t)tt;
    if (soft) h1 = wide2d_whole_px(h1, &nxl, nxh, nd, 256 * 1024);
    else h1 = wide2d_fine_px(h1, &nxl, nxh, nd, 256 * 1024, joey64_rdp_upscaling() >= 4 ? 1 : 2);
    if (nxl < 0) {                                      /* cut at the picture's edge, by whole pixels: it stays in line with the tiles beside it */
        const int n = (int)((-nxl + 3) >> 2);
        nxl += n * 4;
        h1 = wide2d_shift_s(h1, (int32_t)(n * nd / 32));
    }
    if (nxh <= nxl)
        return 0;
    { const int64_t q = soft ? 4 : joey64_rdp_upscaling() < 4 ? 2 : 1; nxh = (nxh + q - 1) & ~(q - 1); }
    return wide2d_pass(ctx, emit, 0xfd100000u, img) || wide2d_pass(ctx, emit, 0xf5100000u, 0x07080200u) || emit(ctx, 0xe6000000u, 0)
        || wide2d_pass(ctx, emit, 0xf3000000u, 0x075ff080u) || emit(ctx, 0xe7000000u, 0) || wide2d_pass(ctx, emit, 0xf5102000u, 0x00080200u)
        || wide2d_pass(ctx, emit, 0xf2000000u, 0x000fc05cu)
        || emit(ctx, 0xe4000000u | (uint32_t)nxh << 12 | (uint32_t)yh, (uint32_t)nxl << 12 | (uint32_t)yl | (soft ? 0 : WIDE2D_FINE)) || emit(ctx, h1, (uint32_t)nd << 16 | 0x400);
}
static int wb_rect(struct hle_task *t, void *ctx, wide_emit_fn emit, uint32_t w0, uint32_t w1)
{
    const uint8_t *rom;
    const uint32_t img = g_w2s.ti_w1 & 0xffffff;
    uint32_t size = 0, ram = 0, idx = 0, half = 0;
    int x, y, c, err = 0;
    int top;                                            /* the game draws a tile in two pieces: 24 and 24 lines, or in Mario Party 2 and 3 32 and 16 */
    if (wide2d_offscreen() || !(rom = joey64_cart_rom(&size, &ram)) || ram < 0x800000 || !wb_painting(t->rdram, rom, size))
        return -1;
    top = g_b->tables ? 32 : 24;
    for (uint32_t i = 0; i < g_b->n && !idx; i++) {
        const uint32_t e = g_b->slots + 20 * i, p = hle_rd32(t, e + 4) & 0xffffff;
        if (p && (img == p || img == p + 128 * (uint32_t)top) && (hle_rd32(t, e) & 0xffff) != 0xffff) { idx = hle_rd32(t, e) & 0xffff; half = img != p; }
    }
    if (!idx || idx > g_b->cols * g_b->rows)
        return -1;
    if (!(w0 >> 14 & 0x3ff) || !(w0 >> 2 & 0x3ff))
        return 0;                                       /* wholly off the picture: its corner is not where the tile lies */
    if (g_b->have_first && g_b->first != (idx << 1 | half))
        return 0;                                       /* drawn with the first one */
    g_b->have_first = 1; g_b->first = idx << 1 | half; g_wbs.tasks++;
    x = (int)(w0 >> 14 & 0x3ff) - 64; y = (int)(w0 >> 2 & 0x3ff) - (half ? 48 : top);
    (void)w1;
    {
        const struct wide2d_win w = wide2d_window();
        const int col = (int)((idx - 1) % g_b->cols), row = (int)(g_b->rows - 1 - (idx - 1) / g_b->cols);
        const int l = (int)(w.c - ((int64_t)(w.c - w.l) << 16) / g_wide_k) / 4 - 1, r = (int)(w.c + ((int64_t)(w.r - w.c) << 16) / g_wide_k) / 4 + 1;
        const int soft = wide_soften() && (g_omh >> 12 & 3) != 2;
        int ahead = 0;
        c = w.c;
        wide2d_commit();
        if (soft && (emit(ctx, 0xe7000000u, 0) || emit(ctx, (g_omh & ~(3u << 12)) | 2u << 12, g_oml)))
            return 1;
        for (int ro = 0; ro < (int)g_b->rows && !err; ro++) {
            const int sy = y + (ro - row) * 48;
            if (sy <= -48 || sy * 4 >= w.b)
                continue;
            for (int co = -1; co <= (int)g_b->cols && !err; co++) {
                const int sx = x + (co - col) * 64;
                const uint32_t n = (g_b->rows - 1 - (uint32_t)ro) * g_b->cols + (uint32_t)(co < 0 ? 0 : co < (int)g_b->cols ? co : co - 1) + 1;
                const int past = co < 0 || co >= (int)g_b->cols;
                uint32_t a;
                if (sx + 64 <= l || sx >= r) {          /* (one tile a picture is made ready beside it, before the view gets there) */
                    if (!past && !ahead && sx + 128 > l && sx - 64 < r && !wb_tile(t, rom, size, n, 1)) { wb_tile(t, rom, size, n, 0); ahead = 1; }
                    continue;
                }
                a = past ? wb_mirror(t, rom, size, n) : wb_tile(t, rom, size, n, 0);
                if (a) err = wb_half(ctx, emit, a, sx, sy, c) || wb_half(ctx, emit, a + 0xc00, sx, sy + 24, c);
            }
        }
        if (!err && soft)
            err = emit(ctx, 0xe7000000u, 0) || emit(ctx, om_h_eff(), g_oml);
        g_w2.rect_sq++;
    }
    return err;
}
/* a texture rectangle: -1 it is no tile of a painting; else it is dealt with (0, or 1: the emitter's error) */
static int wide_board_rect(struct hle_task *t, void *ctx, wide_emit_fn emit, uint32_t w0, uint32_t w1)
{
    int r = -1;
    if (!wb_on() || !joey64_cart_rom || (g_w2s.ti_w0 >> 19 & 0x1f) != 2)     /* (16-bit colours) */
        return -1;
    for (g_b = g_wbset; r < 0 && g_b < g_wbset + g_wb.sets; g_b++)
        r = wb_rect(t, ctx, emit, w0, w1);
    return r;
}
static void wide_board_task(void) { g_wbset[0].have_first = g_wbset[1].have_first = 0; }
#endif
