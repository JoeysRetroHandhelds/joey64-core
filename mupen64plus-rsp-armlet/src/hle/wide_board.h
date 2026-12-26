/* N64_WIDE_BOARD=<unpack>/<base>/<slots>/<n>[/<base>/<slots>/<n>] (hex, set for a game): Mario Party's painted boards. A board is a painting of 64x48 tiles, each packed by itself
 * on the cartridge; the game unpacks and draws those the 4:3 picture shows. Here the tiles the wide picture shows are drawn instead, unstretched: the game's own
 * where it has them, the others unpacked by the game's own routine (wide_cpu.h, on private pages) into memory above 4 MB, which the game never uses.
 * The game shows a board nearer or farther (its rectangles' step says how much): these tiles too.
 * Where the painting ends its last column of tiles goes on mirrored. Mario Party 3 keeps two paintings, each with its own slots.
 *   unpack: the routine (source, 64x48 16-bit destination, 64, work memory); base: where the game keeps the painting's cartridge address (a table of offsets:
 *   the header, then the tiles from the bottom row up); slots: the game's unpacked tiles, n of 20 bytes: in use, number (16 bits each), pixels, packed data still waiting, ..
 * In Mario Party 2 and 3 the painting's first tile is the tables all others need (the game sets them up as it loads the painting), and a tile starts with "HVQS",
 * or with 3 and its size: packed without them (wb_plain). */
#ifndef WIDE_BOARD_H
#define WIDE_BOARD_H
#include "wide_cpu.h"
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#endif
extern const uint8_t *joey64_cart_rom(uint32_t *size, uint32_t *ram) __attribute__((weak));     /* mupen64plus-core main.c: words in host order */
#define WB_OWN 160                              /* the tiles kept here */
#define WB_MEM 0x500000u                        /* each: 16 bytes (magic, base, number, 0), then the pixels */
#define WB_STEP 0x1810u
#define WB_MAGIC 0x57424f31u
static struct { uint32_t fn, sets; int asked; } g_wb;
#define WB_TILES 1024                           /* a painting's most (32 x 32) */
static struct { uint32_t tasks, use[WB_OWN]; } g_wbs;
/* All of a painting's tiles, unpacked by a thread of its own as soon as the painting is first drawn, the ones nearest the view first; kept outside the game's memory.
 * Its CPU works on a copy of the game's first 4 MB, taken as it starts. One for each of the game's paintings. */
static struct wb_job {
    int on;                                             /* 1 ready to start, 2 its thread was started */
    pthread_t th; atomic_int stop, view;        /* view: the number of the tile in the middle of the picture */
    uint32_t base, n, cols, tables, fn, size; const uint8_t *rom;
    uint8_t *ram; struct wide_cpu *c;
    uint32_t (*px)[0x600];                              /* n + 1 tiles, by number (1..) */
    atomic_uchar st[WB_TILES + 1];                      /* 0 not yet, 1 being unpacked, 2 there, 3 it can't be */
    uint8_t own[2][WB_TILES + 1];                       /* where it was last among the tiles kept in the game's memory (+ 1), and its mirror */
} g_wbj[2];
static struct wb_set { uint32_t basep, slots, n;        /* a painting's place in the game */
    uint32_t base, cols, rows, tables, first; int have_first, looked; } g_wbset[2], *g_b = g_wbset;     /* the one in it; g_b: the set looked at */
/* An in-between picture's replay (interp_gen.c) runs on a copy of what the real task read, after other real tasks may have run. It changes nothing here: it takes
 * the tiles the real task had, and is given up when it can't. */
#ifdef JOEY64_INTERP_TRACE
#define WB_REPLAY(t) (itp_shadow_dx && (void *)(t)->dx == itp_shadow_dx)
#define WB_COPIED(a) itp_shadow_has(a)
#else
#define WB_REPLAY(t) 0
#define WB_COPIED(a) 0
#endif
static uint32_t wb_ram32(const void *ram, uint32_t a) { return *(const uint32_t *)((const uint8_t *)ram + (a & 0x7ffffc)); }
/* The cartridge. Where a painting lies on it comes from the game's memory, which can hold anything (a state just loaded, a cheat): addresses are added up in 64 bits,
 * so none comes round into the cartridge again, and each is checked before it is read. */
static const uint8_t *wb_cart(uint32_t *size, uint32_t *ram)
{
    const uint8_t *rom = joey64_cart_rom ? joey64_cart_rom(size, ram) : NULL;
    *size &= ~3u;                                       /* (read by whole words) */
    return rom;
}
static int wb_has(uint32_t size, uint64_t a, uint32_t n) { return a <= size && size - a >= n; }
static uint32_t wb_rom32(const uint8_t *rom, uint32_t size, uint64_t a) { return !(a & 3) && wb_has(size, a, 4) ? *(const uint32_t *)(rom + a) : 0; }
/* piece i of a painting: len bytes at o; 0: it isn't on the cartridge */
static int wb_where(const uint8_t *rom, uint32_t size, uint32_t base, uint32_t i, uint32_t *o, uint32_t *len)
{
    const uint64_t at = (uint64_t)base + 4 + 4 * (uint64_t)i;
    uint32_t from, to;
    if (at & 3 || !wb_has(size, at, 8))
        return 0;
    from = wb_rom32(rom, size, at); to = wb_rom32(rom, size, at + 4);
    if (to < from || !wb_has(size, (uint64_t)base + from, to - from))
        return 0;
    *o = base + from; *len = to - from;
    return 1;
}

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
/* the painting in use: its grid; 0 when there is none, or a piece of it isn't on the cartridge (looked at once: the cartridge stays the same) */
static int wb_painting(const void *ram, const uint8_t *rom, uint32_t size)
{
    const uint32_t base = wb_ram32(ram, g_b->basep);
    if (base != g_b->base || !g_b->looked) {
        uint32_t h, o, len, c, r;
        g_b->base = base; g_b->cols = 0; g_b->looked = 1;
        if (!base || !wb_where(rom, size, base, 0, &h, &len) || len < 16 || wb_rom32(rom, size, h) != 64 || wb_rom32(rom, size, (uint64_t)h + 4) != 48)
            return 0;
        c = wb_rom32(rom, size, (uint64_t)h + 8); r = wb_rom32(rom, size, (uint64_t)h + 12);
        if (!c || !r || c > 32 || r > 32 || wb_rom32(rom, size, base) < c * r + 2 || !wb_where(rom, size, base, 1, &o, &len))
            return 0;
        g_b->tables = wb_rom32(rom, size, o) == 0x4856512du;      /* "HVQ-" */
        for (uint32_t i = 1; i <= c * r; i++)
            if (!wb_where(rom, size, base, i + g_b->tables, &o, &len))
                return 0;
        g_b->cols = c; g_b->rows = r;
    }
    return g_b->cols != 0;
}
/* before a task: a board (a painting larger than the picture) is shown, with tiles unpacked. A painting of one picture has nothing beyond its sides and stays at 4:3.
 * The word after the painting's address: flags (1 shown) */
static int wb_shown(const void *ram)
{
    const uint8_t *rom;
    uint32_t size = 0, dram = 0;
    if (!wb_on() || !(rom = wb_cart(&size, &dram)) || dram < 0x800000)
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
/* The game puts all tiles away on the black screen between two turns and unpacks others, in the same painting: for a few tasks it is still shown */
static struct { int left; uint32_t base; } g_wbn;
int wide_board_now(const void *ram)
{
    if (wb_shown(ram)) {
        g_wbn.left = 4; g_wbn.base = g_b->base;
        return 1;
    }
    if (g_wbn.left > 0) {
        g_wbn.left--;
        for (g_b = g_wbset; g_b < g_wbset + g_wb.sets; g_b++)
            if (g_wbn.base && wb_ram32(ram, g_b->basep) == g_wbn.base && wb_ram32(ram, g_b->basep + 8) >> 16 & 1)
                return 1;
        g_wbn.left = 0;
    }
    return 0;
}
static void wb_stop(struct wb_job *j)
{
    if (j->on == 2) {
        atomic_store(&j->stop, 1);
        pthread_join(j->th, NULL);
    }
    free(j->ram); free(j->c); free(j->px);
    memset(j, 0, sizeof(*j));
}
/* the game is closed (its ROM goes), or another starts */
void wide_board_stop(void) { wb_stop(&g_wbj[0]); wb_stop(&g_wbj[1]); }
/* a game starts or is reset: N64_WIDE_BOARD is read again (the process can have run another game) */
void wide_board_start(void)
{
    memset(&g_wb, 0, sizeof(g_wb));
    memset(&g_wbs, 0, sizeof(g_wbs));
    wide_board_stop();
    memset(g_wbset, 0, sizeof(g_wbset));
    memset(&g_wbn, 0, sizeof(g_wbn));
    g_b = g_wbset;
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
/* a tile unpacked from the cartridge into px. stop: looked at now and then, may be NULL. 1: done */
static int wb_unpack(struct wide_cpu *c, const uint8_t *ram, const uint8_t *rom, uint32_t size, uint32_t base, uint32_t tables, uint32_t fn, uint32_t idx, uint32_t *px, atomic_int *stop)
{
    const uint32_t src = 0x80700000u;
    uint32_t o, len;
    int r = 1;
    if (!wb_where(rom, size, base, idx + tables, &o, &len) || len < 0x20 || len > 0x4000)
        return 0;
    if (tables && wb_rom32(rom, size, o) == 3)
        return wb_plain(px, rom, o + 8, len - 8);
    wcpu_reset(c, ram, 0x800000);
    for (uint32_t i = 0; i < len; i++)
        wcpu_s8(c, src + i, rom[(o + i) ^ 3]);
    wcpu_start(c, fn, src + 4 * tables, 0x80710000u, 64, 0x80720000u, 0x807f0000u);
    while (r > 0 && c->steps < 4000000 && !(stop && atomic_load_explicit(stop, memory_order_relaxed)))
        r = wcpu_run(c, 50000);
    for (uint32_t i = 0; i < 0x600 && !r; i++) px[i] = wcpu_l32(c, 0x80710000u + 4 * i);
    return !r;
}
static void *wb_main(void *arg)
{
    struct wb_job *j = (struct wb_job *)arg;
#if defined(__linux__)
    /* any core: the thread that made this one may be bound to the core it runs on */
    { unsigned long all[2] = { ~0ul, ~0ul }; (void)syscall(SYS_sched_setaffinity, 0, sizeof(all), all); }
    (void)setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);     /* (Linux: per thread) */
#endif
    while (!atomic_load(&j->stop)) {
        const int v = atomic_load_explicit(&j->view, memory_order_relaxed) - 1, vx = v % (int)j->cols, vy = v / (int)j->cols;
        uint32_t best = 0;
        int bd = 1 << 30, ok;
        unsigned char none = 0;
        for (uint32_t i = 1; i <= j->n; i++) {
            const int dx = abs((int)(i - 1) % (int)j->cols - vx) * 4, dy = abs((int)(i - 1) / (int)j->cols - vy) * 5, d = dx > dy ? dx : dy;
            if (d < bd && !atomic_load_explicit(&j->st[i], memory_order_relaxed)) { bd = d; best = i; }
        }
        if (!best)
            break;
        if (!atomic_compare_exchange_strong(&j->st[best], &none, 1))
            continue;
        ok = wb_unpack(j->c, j->ram, j->rom, j->size, j->base, j->tables, j->fn, best, j->px[best], &j->stop);
        atomic_store_explicit(&j->st[best], ok ? 2 : 3, memory_order_release);
    }
    free(j->ram); free(j->c);                           /* (nothing else looks at them before it is joined) */
    j->ram = NULL; j->c = NULL;
    return NULL;
}
/* the painting looked at (g_b) has its thread */
static struct wb_job *wb_job(struct hle_task *t, const uint8_t *rom, uint32_t size)
{
    struct wb_job *j = &g_wbj[g_b - g_wbset];
    if (j->base == g_b->base)
        return j;
    if (WB_REPLAY(t))
        return NULL;
    wb_stop(j);
    j->base = g_b->base; j->n = g_b->cols * g_b->rows; j->cols = g_b->cols; j->tables = g_b->tables; j->fn = g_wb.fn; j->rom = rom; j->size = size;
    j->c = (struct wide_cpu *)malloc(sizeof(*j->c)); j->px = malloc((j->n + 1) * sizeof(*j->px)); j->ram = (uint8_t *)calloc(2, 0x400000);
    atomic_store(&j->view, 1);
    if (j->c && j->px && j->ram) {
        memcpy(j->ram, t->rdram, 0x400000);
        j->on = 1;
    }
    return j;
}
static void wb_go(struct wb_job *j)     /* once the view is known */
{
    if (j->on == 1)
        j->on = pthread_create(&j->th, NULL, wb_main, j) ? 0 : 2;
}
/* a tile's pixels, by its thread or here and now; NULL: it can't be unpacked */
static const uint32_t *wb_pixels(struct hle_task *t, struct wb_job *j, uint32_t idx)
{
    static struct wide_cpu *c;
    unsigned char st = 0;
    if (!j->px || idx > j->n)
        return NULL;
    if (atomic_compare_exchange_strong(&j->st[idx], &st, 1)) {
        const int ok = (c || (c = (struct wide_cpu *)malloc(sizeof(*c)))) && wb_unpack(c, t->rdram, j->rom, j->size, j->base, j->tables, j->fn, idx, j->px[idx], NULL);
        atomic_store_explicit(&j->st[idx], st = ok ? 2 : 3, memory_order_release);
        if (!ok) {
            static int said;
            if (!said++) armlet_log(M64MSG_WARNING, "wide: N64_WIDE_BOARD: tile %u of the painting at %x can't be unpacked", idx, j->base);
        }
    }
    while ((st = atomic_load_explicit(&j->st[idx], memory_order_acquire)) == 1)         /* (its thread has just that one in hand) */
        usleep(100);
    return st == 2 ? j->px[idx] : NULL;
}
/* where the tile, or its mirror (the same the other way round), is in the game's memory; 0 when it can't be had */
static uint32_t wb_own(struct hle_task *t, struct wb_job *j, uint32_t idx, int mirror)
{
    static uint32_t px[4 + 0x600];
    const uint32_t id = idx | (mirror ? 0x10000u : 0), *from;
    const uint32_t at = j->own[mirror][idx];
    uint32_t best = 0, a;
    if (WB_REPLAY(t)) {
        for (uint32_t i = 0; i < WB_OWN; i++)
            if (WB_COPIED(a = WB_MEM + i * WB_STEP) && hle_rd32(t, a) == WB_MAGIC && hle_rd32(t, a + 4) == j->base && hle_rd32(t, a + 8) == id)
                return a + 16;
        return 0;
    }
    for (uint32_t k = at ? 0 : 1; k <= WB_OWN; k++) {
        const uint32_t i = k ? k - 1 : at - 1;
        a = WB_MEM + i * WB_STEP;
        if (wb_ram32(t->rdram, a) == WB_MAGIC && wb_ram32(t->rdram, a + 4) == j->base && wb_ram32(t->rdram, a + 8) == id) {
            HLE_SEEN(t, a, 16);                         /* (only this one: the others' places aren't the replay's) */
            g_wbs.use[i] = g_wbs.tasks; j->own[mirror][idx] = (uint8_t)(i + 1);
            return a + 16;
        }
        if (g_wbs.use[i] < g_wbs.use[best]) best = i;
    }
    if (!(from = wb_pixels(t, j, idx)))
        return 0;
    px[0] = WB_MAGIC; px[1] = j->base; px[2] = id; px[3] = 0;
    if (!mirror) memcpy(px + 4, from, 0x1800);
    else for (uint32_t i = 0; i < 0x600; i++) {
        const uint32_t v = from[(i & ~31u) + 31 - (i & 31)];
        px[4 + i] = v << 16 | v >> 16;
    }
    g_wbs.use[best] = g_wbs.tasks; j->own[mirror][idx] = (uint8_t)(best + 1);
    hle_rdram_write(t, WB_MEM + best * WB_STEP, px, sizeof(px));
    HLE_SEEN(t, WB_MEM + best * WB_STEP, 16);
    return WB_MEM + best * WB_STEP + 16;
}
/* the unpacked tile's address: the game's own where it has it */
static uint32_t wb_tile(struct hle_task *t, struct wb_job *j, uint32_t idx)
{
    for (uint32_t i = 0; i < g_b->n; i++) {
        const uint32_t e = g_b->slots + 20 * i, w = hle_rd32(t, e);
        if ((w & 0xffff) == idx && w >> 16 && !hle_rd32(t, e + 8) && hle_rd32(t, e + 4))
            return hle_rd32(t, e + 4) & 0xffffff;
    }
    return wb_own(t, j, idx, 0);
}
/* a tile's side of n texels at the game's step (5.10 texels a pixel), in 1/256 of a quarter pixel; the step the game sends is cut short */
static int64_t wb_side(int n, int step) { return ((int64_t)n * 4 * 1024 * 512) / (2 * step + (step != 1024)); }
/* one piece of a tile, 64 texels by rows, at xl..xh, yl..yh in the 4:3 picture (quarter pixels) */
static int wb_piece(void *ctx, wide_emit_fn emit, uint32_t img, int xl, int xh, int yl, int yh, int rows, int step, int c)
{
    const int soft = wide_soften();
    int64_t nxl = c + ((int64_t)(xl - c) * g_wide_k >> 16), nxh = c + ((int64_t)(xh - c) * g_wide_k >> 16), nd = ((int64_t)step << 16) / g_wide_k;
    int32_t tt = 0;
    uint32_t h1;
    if (yl < 0) { tt = -yl * step / 128; yl = 0; }
    if (nxh <= nxl || yh <= yl)
        return 0;
    h1 = (uint16_t)tt;
    if (soft) h1 = wide2d_whole_px(h1, &nxl, nxh, nd, 256 * 1024);
    else h1 = wide2d_fine_px(h1, &nxl, nxh, &nd, 256 * 1024, wide2d_up());
    if (nxl < 0) {                                      /* cut at the picture's edge, by whole pixels: it stays in line with the tiles beside it */
        const int n = (int)((-nxl + 3) >> 2);
        nxl += n * 4;
        h1 = wide2d_shift_s(h1, (int32_t)(n * nd / 32));
    }
    if (nxh <= nxl)
        return 0;
    { const int64_t q = soft ? 4 : wide2d_unit(wide2d_up()); nxh = (nxh + q - 1) & ~(q - 1); }
    return wide2d_pass(ctx, emit, 0xfd100000u, img) || wide2d_pass(ctx, emit, 0xf5100000u, 0x07080200u) || emit(ctx, 0xe6000000u, 0)
        || wide2d_pass(ctx, emit, 0xf3000000u, 0x07000080u | (uint32_t)(rows * 64 - 1) << 12) || emit(ctx, 0xe7000000u, 0) || wide2d_pass(ctx, emit, 0xf5102000u, 0x00080200u)
        || wide2d_pass(ctx, emit, 0xf2000000u, 0x000fc000u | (uint32_t)(rows - 1) << 2)
        || emit(ctx, 0xe4000000u | (uint32_t)nxh << 12 | (uint32_t)yh, (uint32_t)nxl << 12 | (uint32_t)yl | (soft ? 0 : WIDE2D_FINE)) || emit(ctx, h1, (uint32_t)nd << 16 | (uint32_t)step);
}
static int wb_rect(struct hle_task *t, void *ctx, wide_emit_fn emit, uint32_t w0, uint32_t dd)
{
    const uint8_t *rom;
    const uint32_t img = g_w2s.ti_w1 & 0xffffff;
    uint32_t size = 0, ram = 0, idx = 0, half = 0;
    const int step = (int)(dd & 0xffff);
    int64_t tw, th;                                     /* a tile as shown */
    int x, y, c, err = 0;
    int top;                                            /* the game draws a tile in two pieces: 24 and 24 lines, or in Mario Party 2 and 3 32 and 16 */
    if (wide2d_offscreen() || !(rom = wb_cart(&size, &ram)) || ram < 0x800000 || !wb_painting(t->rdram, rom, size))
        return -1;
    HLE_SEEN(t, g_b->basep & 0x7ffffc, 4);
    top = g_b->tables ? 32 : 24;
    for (uint32_t i = 0; i < g_b->n && !idx; i++) {
        const uint32_t e = g_b->slots + 20 * i, p = hle_rd32(t, e + 4) & 0xffffff;
        if (p && (img == p || img == p + 128 * (uint32_t)top) && (hle_rd32(t, e) & 0xffff) != 0xffff) { idx = hle_rd32(t, e) & 0xffff; half = img != p; }
    }
    if (!idx || idx > g_b->cols * g_b->rows || step != (int)(dd >> 16) || step < 256 || step > 4096)
        return -1;
    if (!(w0 >> 14 & 0x3ff) || !(w0 >> 2 & 0x3ff))
        return 0;                                       /* wholly off the picture: its corner is not where the tile lies */
    if (g_b->have_first && g_b->first != (idx << 1 | half))
        return 0;                                       /* drawn with the first one */
    g_b->have_first = 1; g_b->first = idx << 1 | half;
    if (!WB_REPLAY(t)) g_wbs.tasks++;
    tw = wb_side(64, step); th = wb_side(48, step);
    x = (int)(w0 >> 12 & 0xfff); y = (int)(w0 & 0xfff);  /* where this tile ends: its other end may be cut at the picture's edge */
    {
        const struct wide2d_win w = wide2d_window();
        const int col = (int)((idx - 1) % g_b->cols), row = (int)(g_b->rows - 1 - (idx - 1) / g_b->cols);
        const int l = (int)(w.c - ((int64_t)(w.c - w.l) << 16) / g_wide_k) - 4, r = (int)(w.c + ((int64_t)(w.r - w.c) << 16) / g_wide_k) + 4;
        const int soft = wide_soften() && (g_omh >> 12 & 3) != 2;
        struct wb_job *j = wb_job(t, rom, size);
        if (!j)
            return 1;                                   /* (a replay, and the game has gone on to another painting) */
        if (!WB_REPLAY(t)) {   /* the tile in the middle of the picture */
            const int co = col + (int)((((int64_t)w.c << 8) - ((int64_t)x << 8) + tw - 1) / tw), ro = row + (int)((((int64_t)(w.b / 2) - y) << 8) / th);
            const int cc = co < 0 ? 0 : co >= (int)g_b->cols ? (int)g_b->cols - 1 : co, rr = ro < 0 ? 0 : ro >= (int)g_b->rows ? (int)g_b->rows - 1 : ro;
            atomic_store_explicit(&j->view, ((int)g_b->rows - 1 - rr) * (int)g_b->cols + cc + 1, memory_order_relaxed);
            wb_go(j);
        }
        c = w.c;
        wide2d_commit();
        if (soft && (emit(ctx, 0xe7000000u, 0) || emit(ctx, (g_omh & ~(3u << 12)) | 2u << 12, g_oml)))
            return 1;
        for (int ro = 0; ro < (int)g_b->rows && !err; ro++) {
            const int64_t ye = ((int64_t)y << 8) + (ro - row) * th + (half ? 0 : wb_side(48 - top, step));
            const int y0 = (int)((ye - th + 128) >> 8), y1 = (int)((ye - wb_side(48 - top, step) + 128) >> 8), y2 = (int)((ye + 128) >> 8);
            if (y2 <= 0 || y0 >= w.b)
                continue;
            for (int co = -1; co <= (int)g_b->cols && !err; co++) {
                const int64_t xe = ((int64_t)x << 8) + (co - col) * tw;
                const int x0 = (int)((xe - tw + 128) >> 8), x1 = (int)((xe + 128) >> 8);
                const uint32_t n = (g_b->rows - 1 - (uint32_t)ro) * g_b->cols + (uint32_t)(co < 0 ? 0 : co < (int)g_b->cols ? co : co - 1) + 1;
                const int past = co < 0 || co >= (int)g_b->cols;
                uint32_t a;
                if (x1 <= l || x0 >= r)
                    continue;
                a = past ? wb_own(t, j, n, 1) : wb_tile(t, j, n);
                if (a) err = wb_piece(ctx, emit, a, x0, x1, y0, y1, top, step, c)
                    || wb_piece(ctx, emit, a + 128 * (uint32_t)top, x0, x1, y1, y2, 48 - top, step, c);
                else if (WB_REPLAY(t)) err = 1;         /* (a tile the game's own picture had no use for: no in-between picture rather than one with a hole) */
            }
        }
        if (!err && soft)
            err = emit(ctx, 0xe7000000u, 0) || emit(ctx, om_h_eff(), g_oml);
        g_w2.rect_sq++;
    }
    return err;
}
/* a texture rectangle (its corner, its steps): -1 it is no tile of a painting; else it is dealt with (0, or 1: the emitter's error) */
static int wide_board_rect(struct hle_task *t, void *ctx, wide_emit_fn emit, uint32_t w0, uint32_t dd)
{
    int r = -1;
    if (!wb_on() || !joey64_cart_rom || (g_w2s.ti_w0 >> 19 & 0x1f) != 2)     /* (16-bit colours) */
        return -1;
    for (g_b = g_wbset; r < 0 && g_b < g_wbset + g_wb.sets; g_b++)
        r = wb_rect(t, ctx, emit, w0, dd);
    return r;
}
static void wide_board_task(void) { g_wbset[0].have_first = g_wbset[1].have_first = 0; }
#endif
