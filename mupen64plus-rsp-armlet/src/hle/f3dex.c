/*
 * arMLEt - f3dex.c: the F3DEX 1.x / F3DLX family (F3DEX 1.21, 1.23, 0.95, F3DEX.NoN 1.22, F3DLX 1.23, 0.95) on the task-level native path: a display-list interpreter in C
 *
 * A whole fresh task is run natively: the boot code and the microcode's initialisation (OS code, no vector unit worth replacing) on the RSP interpreter up to the command loop, then the display
 * list by C code over the struct-level functions of f3dex_fx.h, then the end of the task. The microcode's memory layout is kept (DMEM-resident state, docs/ucode-f3dex.md section 3), so what the
 * CPU and the RDP can observe, and DMEM outside the build's dead ranges, equals what the microcode leaves. Anything the code does not implement declines the task (the JIT runs it).
 *
 * The semantics are docs/ucode-f3dex/ (dl, rdp, state, mtx, light, clip) (dl.md: the loop and the task start, rdp.md: the flush, state.md, mtx.md, light.md, clip.md); the numbers of the sections in the comments refer to those.
 * A build is data (struct f3dex1_build, f3dex_bld.h): the reject mask, the NoN and LX variants, the DMEM layout and the handler pcs; the commands are dispatched through the build's own handler
 * tables in DMEM, so no code here tests which build it runs. The registered builds (ucode ids as gfx_ucode.c computes them) are at the end; dbuild.c makes one from a derived record.
 *
 * Copyright (C) 2026 arMLEt contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "armlet.h"
#include "gfx_ucode.h"
#include "hle.h"
#include "latch.h"
#include "probe.h"
#include "f3dex_fx.h"
#include "f3dex_dmem.h"
#include "wide.h"
#include "wide2d.h"
#include "f3dex_bld.h"

/* test builds only (scripts/build.sh native --tools --hmut=N, tools/hle/mutcheck_fuzz.sh): a deliberate error N, to show that the tests catch it (docs/testing.md) */
#ifdef ARMLET_HLE_MUTATE
#define MUT(n, ok, bad) (ARMLET_HLE_MUTATE == (n) ? (bad) : (ok))
#else
#define MUT(n, ok, bad) (ok)
#endif
#include "rej1_dmem.h"

#ifdef ARMLET_NATIVE

#include <time.h>
#include <unistd.h>

/* ---- timing of the struct-level functions (F3DEX_PROF=1) and the scalar forms (F3DEX_SCALAR=1), for tools/f3dex/bench ------------------------------------------------------------------ */
static struct {
    int prof, scalar;
    uint64_t vcalls, verts, vns, tcalls[5], tns[5], mcalls, mns, ccalls, cns, rcalls, rns, ovh, tasks, ns_init, ns_flush, nflush, ns_task, ncmds, nsync, ns_sync, ndma, ns_dma, ns_end, nend, bytes_dma;
} P;
#define DT(t0) ({ uint64_t d_ = now_ns() - (t0); d_ > P.ovh ? d_ - P.ovh : 0; })
static inline uint64_t now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static void prof_init(void)
{
    uint64_t a, b, i;
    P.prof = getenv("F3DEX_PROF") != NULL;
    P.scalar = getenv("F3DEX_SCALAR") != NULL;
    if (P.prof) {                                         /* the cost of a timing pair */
        a = now_ns();
        for (i = 0; i < 1000; i++) b = now_ns();
        P.ovh = (b - a) / 1000;
    }
}
static void prof_report(void)
{
    int i;
    if (!P.prof) return;
    fprintf(stderr, "F3DEXP pid=%d scalar=%d vcalls=%llu verts=%llu vns=%llu", (int)getpid(), P.scalar, (unsigned long long)P.vcalls, (unsigned long long)P.verts, (unsigned long long)P.vns);
    for (i = 0; i < 5; i++)
        fprintf(stderr, " tc%d=%llu tn%d=%llu", i, (unsigned long long)P.tcalls[i], i, (unsigned long long)P.tns[i]);
    fprintf(stderr, " mc=%llu mn=%llu rc=%llu rn=%llu cc=%llu cn=%llu tasks=%llu init=%llu emitn=%llu emitc=%llu task=%llu cmds=%llu syncn=%llu syncc=%llu dman=%llu dmac=%llu dmab=%llu endn=%llu endc=%llu\n",
            (unsigned long long)P.mcalls, (unsigned long long)P.mns, (unsigned long long)P.rcalls, (unsigned long long)P.rns, (unsigned long long)P.ccalls, (unsigned long long)P.cns,
            (unsigned long long)P.tasks, (unsigned long long)P.ns_init, (unsigned long long)P.ns_flush, (unsigned long long)P.nflush, (unsigned long long)P.ns_task, (unsigned long long)P.ncmds,
            (unsigned long long)P.ns_sync, (unsigned long long)P.nsync, (unsigned long long)P.ns_dma, (unsigned long long)P.ndma, (unsigned long long)P.bytes_dma, (unsigned long long)P.ns_end, (unsigned long long)P.nend);
}
static int fx_vtx(const struct f3dex_vctx *c, const struct f3dex_vin *in, unsigned n, struct f3dex_vtx *out)
{
    uint64_t t0 = P.prof ? now_ns() : 0;
    int r = P.scalar ? f3dex_vtx_xform_scalar(c, in, n, out) : f3dex_vtx_xform(c, in, n, out);
    if (P.prof) { P.vns += DT(t0); P.vcalls++; P.verts += n; }
    return r;
}
static int fx_tri(const struct f3dex_tri_in *in, uint8_t *cmd, unsigned *len)
{
    uint64_t t0 = P.prof ? now_ns() : 0;
    int r = P.scalar ? f3dex_tri_setup_scalar(in, cmd, len) : f3dex_tri_setup(in, cmd, len);
    if (P.prof) { P.tns[r] += DT(t0); P.tcalls[r]++; }
    return r;
}
static int fx_tri_noclip(const struct f3dex_tri_in *in, uint8_t *cmd, unsigned *len)
{
    uint64_t t0 = P.prof ? now_ns() : 0;
    int r = P.scalar ? f3dex_tri_setup_noclip_scalar(in, cmd, len) : f3dex_tri_setup_noclip(in, cmd, len);
    if (P.prof) { P.tns[r] += DT(t0); P.tcalls[r]++; }
    return r;
}
static void fx_mtx_mul(const struct f3dex_mtx *a, const struct f3dex_mtx *b, struct f3dex_mtx *o)
{
    uint64_t t0 = P.prof ? now_ns() : 0;
    if (P.scalar) f3dex_mtx_mul_scalar(a, b, o); else f3dex_mtx_mul(a, b, o);
    if (P.prof) { P.mns += DT(t0); P.mcalls++; }
}
static void fx_relight(const struct f3dex_mtx *mv, const int8_t raw[][3], unsigned nrec, int8_t out[][4])
{
    uint64_t t0 = P.prof ? now_ns() : 0;
    if (P.scalar) f3dex_relight_scalar(mv, raw, nrec, out); else f3dex_relight(mv, raw, nrec, out);
    if (P.prof) { P.rns += DT(t0); P.rcalls++; }
}
static void fx_clip(const struct f3dex_vctx *c, const struct f3dex_vtx *const v[3], struct f3dex_clip_out *o)
{
    uint64_t t0 = P.prof ? now_ns() : 0;
    if (P.scalar) f3dex_clip_tri_scalar(c, v, o); else f3dex_clip_tri(c, v, o);
    if (P.prof) { P.cns += DT(t0); P.ccalls++; }
}

/* ---- the builds ------------------------------------------------------------------------------------------------------------------------------------------------------------------ */
enum { OV_TEXT = 0, OV_CLIP = 1, OV_LIGHT = 2 };   /* what is in the overlay window: the text image (stubs that load the others), the clipper, the lighting code */

#define STAGE_MAX 4096                  /* bytes staged before a sync */

/* the command kinds: what a handler pc of the build's tables is (classify) */
enum { K1_BAD = 0, K1_NOP0, K1_NOP, K1_MTX, K1_MOVEMEM, K1_VTX, K1_DL, K1_LOADUC, K1_BRANCHZ, K1_TRI2, K1_MODVTX, K1_HALF2, K1_HALF1, K1_PERSP, K1_QUAD, K1_CLRGEOM, K1_SETGEOM, K1_ENDDL,
       K1_OML, K1_OMH, K1_TEXTURE, K1_MOVEWORD, K1_POPMTX, K1_CULLDL, K1_TRI1 };

struct f3dex_task {
    struct hle_task *t;
    const struct f3dex1_build *b;
    const struct f3dex_layout *L;
    uint8_t kind[256];
    uint32_t k0;                        /* RDRAM address of the next command */
    uint8_t l3v;                        /* (L3DEX) v8 .. v15 as the JIT has them: 0 the real ones (task start, the interpreter), 1 G_VTX's load of l3mvp_img, 2 a host build's G_VTX (not modelled) */
    uint8_t l3mvp_img[64];              /* (L3DEX) the MVP rows in DMEM when the last G_VTX loaded them */
    uint32_t dc0, dc1;                  /* (L3DEX) SP_MEM_ADDR / SP_DRAM_ADDR as the microcode's last DMA leaves them: the lean mode issues none of the window, operand and output DMAs, and no overlay load ends the task */
    int gp;                             /* bytes left in the command window */
    int ov;
    unsigned ncmds;
    int trace;
    uint32_t wp, fstart, fend;           /* the RDRAM write pointer (DMEM 0x128) and the FIFO bounds, kept here */
    const char *bad;                    /* a reason to decline found where the function could not return one (checked at the head of the loop) */
    uint32_t stage[STAGE_MAX / 4];        /* the staged output as host words holding the big-endian words (the layout of hle_rdram_write) */
    uint32_t pend_ptr, pend_n, vend;      /* the output not yet written (staged in stage[]), and the DPC_END the microcode would have written last */
    int vend_dirty;
    uint32_t junk;                      /* bit k: slot k was loaded by an F3DLX G_VTX with G_CLIPPING off: the microcode's clip flags there are junk, ours are 0 */
    uint32_t uc;                        /* the RDRAM address of the text the microcode runs (OSTask.ucode, DMEM 0xfd0, which G_LOAD_UCODE rewrites) */
    uint32_t p_uc, p_data;              /* the task's own text and data pointers (the key of the tasks that decline at a load, load_known) */
    unsigned nloads;
    int exact;                          /* issue the DMA reads of the microcode (window, operand buffer): DMEM as the microcode leaves it, the SP register write events */
    const struct f3dex_build *fx;
    const struct hle_ucode *nu;         /* the hle_ucode of the build a G_LOAD_UCODE switches to (its gate: hle_bind) */
    const struct s2d1_build *s2;        /* S2DEX 1.x: the loop runs the 2D commands (hle_s2dex1.h); NULL for F3DEX 1.x */
    unsigned s7;                        /* S2DEX 1.x: the microcode's output pointer, DMEM 0x588 .. (the commands are assembled in DMEM and staged when it is above the threshold) */
    int s2ov;                           /* S2DEX 1.x: the overlay in IMEM 0x238 .. (1: sprites and rectangles, 2: backgrounds) */
};

static inline int f1_vidx_bad(uint32_t w) { return ((w & 0xfff) > 0x3e) | (w & 1); }       /* (the vertex pointer table has 32 entries of 2 bytes) */
static inline void st32u(struct hle_task *t, unsigned a, uint32_t v)       /* unaligned big-endian word, wrapping at 4 KiB */
{
    hle_st8(t, a, (uint8_t)(v >> 24)); hle_st8(t, a + 1, (uint8_t)(v >> 16)); hle_st8(t, a + 2, (uint8_t)(v >> 8)); hle_st8(t, a + 3, (uint8_t)v);
}
static inline uint32_t ld32u(const struct hle_task *t, unsigned a)  /* (the return stack of the 1.x Rej builds is at 0x336: the microcode's LW / SW are unaligned) */
{
    return (uint32_t)hle_dm8(t, a) << 24 | (uint32_t)hle_dm8(t, a + 1) << 16 | (uint32_t)hle_dm8(t, a + 2) << 8 | hle_dm8(t, a + 3);
}
static inline uint32_t seg(const struct f3dex_task *f, uint32_t x) { return hle_dm32(f->t, f->L->segs + 4 * ((x >> 24) & 0xf)) + (x & 0xffffff); }

/* ---- the RDP FIFO: the microcode's flush of the output buffer (rdp.md 5, F3DLX: 9) ----------------------------------------------------------------------------------------------- */
/* The output side. The microcode DMAs every command to the FIFO at once and writes DPC_END; only the result is observable (the bytes in RDRAM, the stream the RDP sees, the final DPC and
 * DMEM words), not the chunking, so consecutive chunks that are contiguous in RDRAM are staged in DMEM 0x9a0.. (free in the non-exact mode) and sent by one DMA and one DPC_END write at the
 * next "sync": a FIFO wrap, a full stage, the end of the task. The wrap decision is made per chunk exactly as the microcode does (it depends on the chunk sizes). DPC_END is the value the
 * microcode would have written last (F3DEX: after every chunk; F3DLX: at the publishes W1 / W2 / W3 of rdp.md section 9, so it can lag the write pointer). */

/* the register values an SP DMA of len (the length register: bytes - 1) between mem and dram leaves (hle_dma_read / hle_dma_write) */
static inline void dma_note(struct f3dex_task *f, unsigned mem, uint32_t dram, uint32_t len)
{
    uint32_t length = ((len & 0xfff) + 1 + 7) & ~7u, cache = mem & 0x1ffc;
    if ((cache & 0xfff) + length > 0x1000)
        length = 0x1000 - (cache & 0xfff);
    f->dc0 = cache + length;
    f->dc1 = ((dram & 0xffffff) & ~7u) + MUT(650, length, 0);
}

static int sync_out_(struct f3dex_task *f);
static int sync_out(struct f3dex_task *f)
{
    uint64_t t0 = P.prof ? now_ns() : 0;
    int r = sync_out_(f);
    if (P.prof) { P.ns_sync += DT(t0); P.nsync++; }
    return r;
}
static int sync_out_(struct f3dex_task *f)
{
    struct hle_task *t = f->t;
    if (f->pend_n) {
        if (f->trace) fprintf(stderr, "F3DEX sync dma %08x n %u (end %08x dirty %d)\n", f->pend_ptr, f->pend_n, f->vend, f->vend_dirty);
        uint64_t d0 = P.prof ? now_ns() : 0;
        hle_rdram_write(t, f->pend_ptr, f->stage, f->pend_n);
        hle_st32(t, f->L->rdp_wp, f->pend_ptr + f->pend_n);
        if (P.prof) { P.ns_dma += DT(d0); P.ndma++; P.bytes_dma += f->pend_n; }
        f->pend_n = 0;
    }
    if (f->vend_dirty) {
        uint64_t e0 = P.prof ? now_ns() : 0;
        hle_mtc0(t, 9, f->vend);
        if (P.prof) { P.ns_end += DT(e0); P.nend++; }
        f->vend_dirty = 0;
    }
    return HLE_OK;
}

/* F3DLX: DPC_END := the DRAM write pointer (the callers' W1 / W2 / W3) */
static inline void dlx_publish(struct f3dex_task *f)
{
    if (f->fx->dlx) {
        f->vend = f->wp;
        f->vend_dirty = 1;
    }
}

/* the space for a chunk of n bytes (a multiple of 8) of RDP commands: the flush of the microcode's wrap decision. Returns the index of the first stage word, or -1 (declined) */
static int out_reserve(struct f3dex_task *f, unsigned n)
{
    struct hle_task *t = f->t;
    uint32_t ptr = f->wp;
    if ((int32_t)(f->fend - (ptr + n)) < 0) {               /* would run past the FIFO end: back to the start */
        sync_out(f);
        if (*t->cr[11] & 0x400)
            return hle_decline(t, "DPC start valid while wrapping the FIFO"), -1;
        if (*t->cr[10] == f->fstart)
            return hle_decline(t, "RDP at the start of the FIFO while wrapping"), -1;
        hle_mtc0(t, 8, f->fstart);
        ptr = f->fstart;
    } else {
        uint32_t cur = *t->cr[10];
        if (!((int32_t)(ptr - cur) >= 0) && !((int32_t)((ptr + n) - cur) < 0))
            return hle_decline(t, "FIFO full (the RDP would have to catch up)"), -1;
    }
    if (f->pend_n + n > STAGE_MAX)
        sync_out(f);
    if (!f->pend_n)
        f->pend_ptr = ptr;
    f->wp = ptr + n;
    dma_note(f, f->L->outbuf, ptr, n - 1);
    if (f->b->rej)                                          /* (the 1.x Rej builds alternate between two output buffers) */
        hle_st16(t, f->b->rej->bufsel, (uint16_t)(hle_dm16(t, f->b->rej->bufsel) ^ MUT(618, f->b->rej->buftog, 0)));
    if (!f->fx->dlx) {                                      /* F3DEX: the flush writes DPC_END */
        f->vend = f->wp;
        f->vend_dirty = 1;
    }
    {
        int i = (int)(f->pend_n >> 2);
        f->pend_n += n;
        return i;
    }
}
static int out_chunk(struct f3dex_task *f, const uint8_t *cmd, unsigned n)
{
    unsigned i;
    int w = out_reserve(f, n);
    if (w < 0)
        return HLE_DECLINE;
    for (i = 0; i < n; i += 4) {
        uint32_t x;
        memcpy(&x, cmd + i, 4);
        f->stage[w + (i >> 2)] = __builtin_bswap32(x);       /* (little-endian hosts: the command bytes are big-endian) */
    }
    return HLE_OK;
}

/* the output buffer the next command is assembled in (the 1.x Rej builds: the one DMEM16[bufsel] selects) */
static inline unsigned outbuf_of(const struct f3dex_task *f) { return f->b->rej ? hle_dm16(f->t, f->b->rej->bufsel) : f->L->outbuf; }


/* the microcode's flush of the output buffer at 0xce0 (exact mode: the DMA and DPC_END at once, as the microcode does) */
static int flush_(struct f3dex_task *f, unsigned n)
{
    struct hle_task *t = f->t;
    uint32_t ptr = hle_dm32(t, f->L->rdp_wp), fend = f->fend, fstart = f->fstart;
    if (n == 0)
        return HLE_OK;
    if ((int32_t)(fend - (ptr + n)) < 0) {
        if (*t->cr[11] & 0x400)
            return hle_decline(t, "DPC start valid while wrapping the FIFO");
        if (*t->cr[10] == fstart)
            return hle_decline(t, "RDP at the start of the FIFO while wrapping");
        hle_mtc0(t, 8, fstart);
        ptr = fstart;
    }
    {
        uint32_t cur = *t->cr[10];
        if (!((int32_t)(ptr - cur) >= 0) && !((int32_t)((ptr + n) - cur) < 0))
            return hle_decline(t, "FIFO full (the RDP would have to catch up)");
    }
    hle_dma_write(t, outbuf_of(f), ptr, n - 1);
    hle_st32(t, f->L->rdp_wp, ptr + n);
    if (f->b->rej)
        hle_st16(t, f->b->rej->bufsel, (uint16_t)(hle_dm16(t, f->b->rej->bufsel) ^ f->b->rej->buftog));
    if (!f->fx->dlx)
        hle_mtc0(t, 9, ptr + n);
    return HLE_OK;
}
static int flush(struct f3dex_task *f, unsigned n)
{
    uint64_t t0 = P.prof ? now_ns() : 0;
    int r = flush_(f, n);
    if (P.prof) { P.ns_flush += DT(t0); P.nflush++; }
    return r;
}

/* the bytes of an RDP command, with the F3DLX publishes around it (pass-through: W1 and W2; triangles: W3 before, nothing after) */
static int emit_bytes(struct f3dex_task *f, const uint8_t *cmd, unsigned len, int tri)
{
    unsigned i;
    int r;
    uint64_t t0 = P.prof ? now_ns() : 0;
    if (f->trace) { fprintf(stderr, "F3DEX emit %u:", len); for (i = 0; i < len && i < 16; i++) fprintf(stderr, " %02x", cmd[i]); fprintf(stderr, "\n"); }
    if (f->exact) {
        if (f->fx->dlx) { hle_mtc0(f->t, 9, hle_dm32(f->t, f->L->rdp_wp)); }
        for (i = 0; i < len; i += 4)
            hle_st32(f->t, outbuf_of(f) + i, (uint32_t)cmd[i] << 24 | (uint32_t)cmd[i + 1] << 16 | (uint32_t)cmd[i + 2] << 8 | cmd[i + 3]);
        r = flush(f, len);
        if (r == HLE_OK && !tri && f->fx->dlx)
            hle_mtc0(f->t, 9, hle_dm32(f->t, f->L->rdp_wp));
        return r == HLE_OK ? HLE_OK : HLE_DECLINE;
    }
    dlx_publish(f);                                         /* W1 / W3 */
    r = out_chunk(f, cmd, len);
    if (r != HLE_OK)
        return HLE_DECLINE;
    if (!tri)
        dlx_publish(f);                                     /* W2 */
    if (P.prof) { P.ns_flush += DT(t0); P.nflush++; }
    return HLE_OK;
}
static int emit8(struct f3dex_task *f, uint32_t w0, uint32_t w1)
{
    if (!f->exact && !f->trace) {                           /* the common case: two words straight into the stage */
        int w;
        dlx_publish(f);
        w = out_reserve(f, 8);
        if (w < 0)
            return HLE_DECLINE;
        f->stage[w] = w0;
        f->stage[w + 1] = w1;
        dlx_publish(f);
        return HLE_OK;
    }
    {
        uint8_t b[8] = { (uint8_t)(w0 >> 24), (uint8_t)(w0 >> 16), (uint8_t)(w0 >> 8), (uint8_t)w0, (uint8_t)(w1 >> 24), (uint8_t)(w1 >> 16), (uint8_t)(w1 >> 8), (uint8_t)w1 };
        return emit_bytes(f, b, 8, 0);
    }
}

/* N64_WIDE 2D (wide2d.h): the emitter, and a G_TEXRECT held until its RDPHALF_2 */
static int w2e(void *c, uint32_t w0, uint32_t w1) { return emit8((struct f3dex_task *)c, w0, w1) != HLE_OK; }
static uint32_t w2_rd(void *c, uint32_t a) { return hle_rd32(((struct f3dex_task *)c)->t, a); }
static uint32_t w2_seg(void *c, uint32_t a) { return seg((struct f3dex_task *)c, a); }
static struct wide2d_src w2_src(struct f3dex_task *f, uint32_t pc)
{
    struct wide2d_src s = { f, pc, 1, 0, w2_rd, w2_seg, NULL, NULL, hle_dm32(f->t, f->L->mtx_sp) & 0xffffff, (int8_t)hle_dm8(f->t, f->L->depth) / 4, { 0 } };
    for (int i = 0; i < s.depth && i < 18; i++) s.ret[i] = ld32u(f->t, f->L->retstack + 4 * (unsigned)i);
    return s;
}
static int w2_held;
static uint32_t w2_hw0, w2_hw1;
#define W2_SQUEEZE(mp) do { _Static_assert(sizeof(*(mp)) == sizeof(struct f3d_mtx), "matrix layout"); wide_squeeze_x((struct f3d_mtx *)(void *)(mp), g_w2s.bk); } while (0)

/* ---- overlays ------------------------------------------------------------------------------------------------------------------------------------------------------------------- */
static void load_overlay(struct f3dex_task *f, int k)           /* the DMA table entry at DMEM 8 + 8k: dram word, length-1 halfword, memory address halfword */
{
    struct hle_task *t = f->t;
    unsigned d = 8 + 8 * k;
    hle_dma_read(t, hle_dm16(t, d + 6), hle_dm32(t, d), hle_dm16(t, d + 4));
}

/* ---- the operand of a class-0 command: the microcode's DMA into 0xae0, or (not exact) the RDRAM itself ----------------------------------------------------------------------- */
struct src { const uint32_t *img; unsigned base; int ram; };
/* The RDP output ring is written by the task's own flushes and the compare treats the bytes the RDP ignores (second words of syncs, slack) as don't care: a display list, vertices, a matrix or a light
 * read from inside it would read those bytes. Not a game's: decline (docs/design.md). */
static inline int ring_hit(const struct f3dex_task *f, uint32_t a, uint32_t n)
{
    a &= 0x7ffff8;
    return a < (f->fend & 0xffffff) && a + n > (f->fstart & 0x7fffff);
}
static struct src fetch(struct f3dex_task *f, uint32_t dram, uint32_t lenreg)
{
    struct src s;
    /* N64_WIDE: only the bytes the command uses count, not what the DMA or the 40-command window reads past them (Charlie Blast's Territory's matrix, Forsaken's list: they end where the ring starts) */
    if (MUT(243, ring_hit(f, dram, g_wide_k > 0 ? ((lenreg & 0x3ff) + 7) & ~7u : ((lenreg & 0x3ff) | 7) + 1), 0))
        f->bad = "a read from inside the RDP output ring";
    if (f->exact) {
        hle_dma_read(f->t, f->L->operand, dram, lenreg);
        s.img = f->t->dmem; s.base = f->L->operand; s.ram = 0;
    } else {
        s.img = (const uint32_t *)f->t->rdram; s.base = dram & 0x7ffff8; s.ram = 1;
        HLE_SEEN(f->t, s.base, ((lenreg & 0x3ff) | 7) + 9);
    }
    return s;
}
static inline unsigned dma_bytes(uint32_t w0) { return ((w0 & 0x3ff) | 7) + 1; }

/* ---- matrices (mtx.md) -------------------------------------------------------------------------------------------------------------------------------------------------------- */
static int wide_forced;                                 /* N64_WIDE: the game put the combined matrix there itself (gSPForceMatrix) */
static void mvp_recompute(const struct f3dex_task *f)
{
    struct f3dex_mtx mv, pj, mp;
    f3dex_load_mtx(&mv, f->t->dmem, f->L->mv, 0);
    f3dex_load_mtx(&pj, f->t->dmem, f->L->proj, 0);
    fx_mtx_mul(&mv, &pj, &mp);
    wide_forced = 0;
    wide_mvp_any(&pj, &mp, (int16_t)hle_dm16(f->t, f->L->viewport), (int16_t)hle_dm16(f->t, f->L->viewport + 2), (int16_t)hle_dm16(f->t, f->L->viewport + 8), (int16_t)hle_dm16(f->t, f->L->viewport + 10));     /* (N64_WIDE, off by default: wide.h) */
    wide2d_recompute(&pj);
    f3dex_store_mtx(&mp, f->t->dmem, f->L->mvp);
}

static int cmd_mtx(struct f3dex_task *f, uint32_t w0, uint32_t w1)
{
    struct hle_task *t = f->t;
    unsigned fl = (w0 >> 16) & 0xff;
    struct src s;
    struct f3dex_mtx N, T, R;
    unsigned cur = (fl & 1) ? f->L->proj : f->L->mv;
    if (dma_bytes(w0) < 64)
        return hle_decline(t, "G_MTX operand shorter than a matrix");
    s = fetch(f, seg(f, w1), w0 & 0x3ff);
    f3dex_load_mtx(&N, s.img, s.base, s.ram);
    hle_st8(t, f->L->lights, 0xff);
    if (!(fl & 1) && (fl & 4)) {
        uint32_t ptr = hle_dm32(t, f->L->mtx_sp), lim = hle_dm32(t, f->L->mtx_lim);
        if (ptr != lim) {
            if (MUT(244, ring_hit(f, ptr, dma_bytes(w0)), 0))       /* (the output is staged and written later: a write into the ring now would be ordered differently from the microcode's) */
                return hle_decline(t, "matrix push into the RDP output ring");
            hle_st32(t, f->L->mtx_sp, ptr + 64);
            hle_dma_write(t, f->L->mv, ptr, w0 & 0x3ff);
        }
    }
    if (fl & 2) {
        R = N;
    } else {
        f3dex_load_mtx(&T, t->dmem, cur, 0);
        fx_mtx_mul(&N, &T, &R);
    }
    f3dex_store_mtx(&R, t->dmem, cur);
    mvp_recompute(f);
    return HLE_OK;
}

static int cmd_popmtx(struct f3dex_task *f)
{
    struct hle_task *t = f->t;
    uint32_t ptr = hle_dm32(t, f->L->mtx_sp), base = hle_dm32(t, 0xfe0);      /* (OSTask.dram_stack) */
    hle_st8(t, f->L->lights, 0xff);
    if ((int32_t)(base - ptr) >= 0)
        return HLE_OK;
    ptr -= 64;
    hle_dma_read(t, f->L->mv, ptr, 63);
    hle_st32(t, f->L->mtx_sp, ptr);
    mvp_recompute(f);
    return HLE_OK;
}

static int cmd_movemem(struct f3dex_task *f, uint32_t w0, uint32_t w1)
{
    struct hle_task *t = f->t;
    unsigned idx = (w0 >> 16) & 0xff, dest, n, i;
    struct src s = fetch(f, seg(f, w1), w0 & 0x3ff);
    if (idx < 0x80 || idx > 0x9e || (idx & 1))
        return hle_decline(t, "G_MOVEMEM index outside the table");
    dest = hle_dm16(t, f->L->mm_tab + idx);
    n = 16 - (dest & 15);                               /* LQV + SQV: up to the next 16-byte boundary */
    if (n > dma_bytes(w0))
        return hle_decline(t, "G_MOVEMEM length shorter than the bytes stored");
    uint32_t vp = hle_dm32(t, f->L->viewport), vt = hle_dm32(t, f->L->viewport + 8);
    for (i = 0; i < n; i++) {
        unsigned a = s.base + i;
        hle_st8(t, dest + i, s.ram ? ((const uint8_t *)s.img)[(a & 0x7fffff) ^ 3] : hle_dm8(t, a));
    }
    if (dest >= f->L->mvp && dest < f->L->mvp + 64u)
        wide_forced = 2, g_wide_vt = 0;                 /* (2: until its G_MOVEWORD) */
    if (g_wide_k > 0 && dest == f->L->viewport && wide2d_view(f, w2e, (int16_t)hle_dm16(t, dest), (int16_t)hle_dm16(t, dest + 2), (int16_t)hle_dm16(t, dest + 8), (int16_t)hle_dm16(t, dest + 10)))
        return HLE_DECLINE;
    if (g_wide_k > 0 && !wide_forced && dest == f->L->viewport && (hle_dm32(t, dest) != vp || hle_dm32(t, dest + 8) != vt))
        mvp_recompute(f);                               /* (N64_WIDE: the camera is judged against its viewport) */
    if (g_wide_k <= 0 && g_wide_on > 0 && dest == f->L->viewport)
        wide2d_plain_view((int16_t)hle_dm16(t, dest), (int16_t)hle_dm16(t, dest + 2), (int16_t)hle_dm16(t, dest + 8), (int16_t)hle_dm16(t, dest + 10));
    return HLE_OK;
}

/* ---- vertices (light.md) ------------------------------------------------------------------------------------------------------------------------------------------------------ */
/* the 1.x Rej builds (docs/ucode-rej.md section 11): 20-byte records, no clipping, the F3DEX 1.x lighting overlay */
static int cmd_vtx_rej1(struct f3dex_task *f, uint32_t w0, uint32_t w1)
{
    struct hle_task *t = f->t;
    unsigned n = (w0 >> 10) & 0x3f;
    struct src s;
    const char *why;
    int marked = 0;
    if (dma_bytes(w0) < 16 * (n ? n : 1))
        return hle_decline(t, "G_VTX length unusual");
    s = fetch(f, seg(f, w1), w0 & 0x3ff);
    if (hle_dm32(t, f->L->geom) & F3DEX_G_LIGHTING) {
        if (hle_cmd(t, LATCH_K_LIT))
            return HLE_DECLINE;
        if (f->ov != OV_LIGHT) {
            load_overlay(f, 2);
            f->ov = OV_LIGHT;
        }
    }
    why = rej1_vtx_dmem(t->dmem, f->fx, f->b->rej, w0, s.img, s.base, s.ram, &marked);
    if (why)
        return hle_decline(t, why);
    if ((t->gate || t->cmds) && hle_vtx_kinds(t, marked ? 1u : 0u, 0))
        return HLE_DECLINE;
    return HLE_OK;
}

static int cmd_vtx(struct f3dex_task *f, uint32_t w0, uint32_t w1)
{
    struct hle_task *t = f->t;
    unsigned v0x2 = (w0 >> 16) & 0xff, n = (w0 >> 10) & 0x3f, cnt = n ? n : 1, i;
    struct f3dex_vctx ctx;
    struct f3dex_vin in[32];
    struct f3dex_vtx out[32];
    struct src s;
    uint32_t geom = hle_dm32(t, f->L->geom);
    if (f->b->rej)
        return cmd_vtx_rej1(f, w0, w1);
    if ((v0x2 & 1) || (v0x2 >> 1) + cnt > 32 || dma_bytes(w0) < 16 * cnt)
        return hle_decline(t, "G_VTX slot range or length unusual");
    if (MUT(239, geom & ~F3DEX_G_DEFINED, 0))               /* (bits the microcode's mode word has no meaning for steer its vertex and triangle code in ways the struct-level functions do not model) */
        return hle_decline(t, "geometry mode bits the build does not define");
    if ((geom & F3DEX_G_LIGHTING) && MUT(651, f->b->l3brk, 0))   /* (L3DEX has no overlays: a lit G_VTX DMAs the empty entry 2 into DMEM 0 and runs what IMEM holds) */
        return hle_decline(t, "L3DEX: lit vertices (the build has no lighting code)");
    if (f->b->l3brk) {                                  /* (the vector registers G_VTX leaves for the line code) */
        unsigned k;
        for (k = 0; k < 64; k++)
            f->l3mvp_img[k] = hle_dm8(t, f->L->mvp + k);
        f->l3v = 1;
    } else
        f->l3v = 2;
    s = fetch(f, seg(f, w1), w0 & 0x3ff);               /* the class-0 DMA comes first */
    if (geom & F3DEX_G_LIGHTING) {
        uint32_t l = hle_dm32(t, f->L->lights);
        if (hle_cmd(t, LATCH_K_LIT))
            return HLE_DECLINE;
        if (f->ov != OV_LIGHT) {
            load_overlay(f, 2);
            f->ov = OV_LIGHT;
        }
        if ((int32_t)l < 0) {                           /* the lights are stale: transform the directions */
            unsigned nrec = (l & 0xfff) >> 5, k;
            int8_t raw[F3DEX_MAX_REC + 1][3], res[F3DEX_MAX_REC + 1][4];
            struct f3dex_mtx mv;
            if ((l & 31) || nrec > F3DEX_MAX_REC)
                return hle_decline(t, "G_VTX: light count unusual");
            for (k = 0; k <= nrec; k++)
                for (i = 0; i < 3; i++)
                    raw[k][i] = (int8_t)hle_dm8(t, f->L->light + 0x18 + 32 * k + i);
            f3dex_load_mtx(&mv, t->dmem, f->L->mv, 0);
            fx_relight(&mv, raw, nrec, res);
            for (k = 0; k <= nrec; k++)
                for (i = 0; i < 8; i++)
                    hle_st8(t, f->L->light + 0x20 + 32 * k + i, (uint8_t)res[k][i & 3]);
            hle_st32(t, f->L->lights, l & 0xfff);
        }
    }
    if (f3dex_load_vctx(&ctx, t->dmem, f->fx))
        return hle_decline(t, "G_VTX: light state unusual");
    for (i = 0; i < cnt; i++)
        f3dex_load_vin(&in[i], s.img, s.base + 16 * i, s.ram);
    if (g_ortho_pending && wide2d_pending(cnt) && !f->b->l3brk) {              /* (N64_WIDE 2D: the first batch through an orthographic projection) */
        struct f3dex_mtx mp;
        double v[32][3];
        f3dex_load_mtx(&mp, t->dmem, f->L->mvp, 0);
        for (i = 0; i < cnt; i++) { v[i][0] = in[i].x; v[i][1] = in[i].y; v[i][2] = in[i].z; }
        struct f3dex_mtx mv, pj;
        struct wide2d_src src = w2_src(f, f->k0 - 8);
        f3dex_load_mtx(&mv, t->dmem, f->L->mv, 0);
        f3dex_load_mtx(&pj, t->dmem, f->L->proj, 0);
        src.mv = (const struct f3d_mtx *)(const void *)&mv; src.pj = (const struct f3d_mtx *)(const void *)&pj;
        if (wide2d_batch(&mp, v, cnt, &src)) {
            const int hud = g_wide_hud == W2_HUD_KART && g_wide2d_cur && !g_wide_vt ?
                wide_hud_flat(&g_w2s, (const struct f3d_mtx *)(const void *)&mp, (const double (*)[3])v, cnt) : 0;
            W2_SQUEEZE(&mp);
            f3dex_store_mtx(&mp, t->dmem, f->L->mvp);
            if (f3dex_load_vctx(&ctx, t->dmem, f->fx))
                return hle_decline(t, "G_VTX: light state unusual");
            if (hud) ctx.vtrans[0] = (int16_t)(ctx.vtrans[0] + hud);
            if (wide2d_after_squeeze(f, w2e))
                return HLE_DECLINE;
        }
    }
    if (g_wide_hud == W2_HUD_BANJO && g_wide_k == 49152 && g_wide2d_cur && g_sq2d && (cnt == 4 || cnt == 8)) {
        double v[8][3];
        for (i = 0; i < cnt; i++) { v[i][0] = in[i].x; v[i][1] = in[i].y; v[i][2] = in[i].z; }
        int dx = wide_hud_flat(&g_w2s, (const struct f3d_mtx *)(const void *)&ctx.mp, (const double (*)[3])v, cnt);
        ctx.vtrans[0] = (int16_t)(ctx.vtrans[0] + dx);
    }
    if (g_w2s.mask && g_sq2d) {
        struct f3dex_mtx mp;
        f3dex_load_mtx(&mp, t->dmem, f->L->mvp, 0);
        wide2d_mask_in(&mp, in, cnt);
    }
    if (fx_vtx(&ctx, in, cnt, out))
        return hle_decline(t, "G_VTX: state outside what the native code supports");
    if (t->gate || t->cmds) {                           /* (the latch policy's data situations) */
        uint32_t fo = 0;
        int wn = 0;
        for (i = 0; i < cnt; i++) {
            fo |= out[i].flags;
            wn |= hle_wneg(out[i].cx[3], out[i].cf[3]);
        }
        if (hle_vtx_kinds(t, fo, wn))
            return HLE_DECLINE;
    }
    for (i = 0; i < cnt; i++) {
        unsigned a = f->L->vbuf + 0x28u * ((v0x2 >> 1) + i);
        f3dex_store_vtx(&out[i], t->dmem, a);
        if (f->fx->dlx && !(geom & F3DEX_G_CLIPPING)) f->junk |= 1u << ((v0x2 >> 1) + i); else f->junk &= ~(1u << ((v0x2 >> 1) + i));
        if (f->trace && (v0x2 >> 1) + i == 19) fprintf(stderr, "F3DEX slot17 sy %04x (vtx cmd %08x %08x)\n", (uint16_t)out[i].sy, w0, w1);
        if (i & 1)
            hle_st16(t, a + 38, out[i - 1].flags);       /* the pair's word store: the first vertex's flags land in the second one's padding */
    }
    return HLE_OK;
}

/* ---- triangles (docs/ucode-f3dex.md 5, clip.md) ------------------------------------------------------------------------------------------------------------------------------ */
/* One call of the triangle code: the addresses are twice the vertex indices; flat = the address of the vertex whose colour a flat-shaded triangle uses ($4); *res = the setup result */
static int tri_one(struct f3dex_task *f, unsigned a0, unsigned a1, unsigned a2, unsigned aflat, int *res)
{
    struct hle_task *t = f->t;
    struct f3dex_vtx v[3], vf;
    struct f3dex_tri_in ti;
    uint8_t cmd[0xc0];
    unsigned len = 0, k, ad[3] = { a0, a1, a2 };
    int rc;
    if (MUT(239, hle_dm32(t, f->L->geom) & ~F3DEX_G_DEFINED, 0))
        return hle_decline(t, "geometry mode bits the build does not define");
    for (k = 0; k < 3; k++) {
        if ((ad[k] & 1) || ad[k] >= 64)
            return hle_decline(t, "G_TRI: vertex index outside the buffer");
        f3dex_load_vtx(&v[k], t->dmem, f->L->vbuf + 0x28u * (ad[k] >> 1));
        ti.v[k] = &v[k];
    }
    if ((aflat & 1) || aflat >= 64)
        return hle_decline(t, "G_TRI: vertex index outside the buffer");
    f3dex_load_vtx(&vf, t->dmem, f->L->vbuf + 0x28u * (aflat >> 1));
    if (f->fx->dlx && (hle_dm32(t, f->L->geom) & F3DEX_G_CLIPPING) && (f->junk & ((1u << (a0 >> 1)) | (1u << (a1 >> 1)) | (1u << (a2 >> 1)))))
        return hle_decline(t, "F3DLX triangle with clipping on uses a vertex loaded with clipping off");
    ti.b = f->fx;
    ti.flat = &vf;
    ti.geom = hle_dm32(t, f->L->geom);
    ti.persp = hle_dm16(t, f->L->persp);
    ti.tile_byte = hle_dm8(t, f->L->texture + 2);
    rc = fx_tri(&ti, cmd, &len);
    *res = rc;
    if (f->trace) fprintf(stderr, "F3DEX tri %u %u %u flat %u -> rc %d len %u geom %08x f=%04x %04x %04x\n", a0, a1, a2, aflat, rc, len, ti.geom, v[0].flags, v[1].flags, v[2].flags);
    if (rc == F3DEX_TRI_REJECT || rc == F3DEX_TRI_CULL || rc == F3DEX_TRI_DEGEN)
        return hle_cmd(t, rc == F3DEX_TRI_REJECT ? LATCH_K_TRI_REJECT : LATCH_K_TRI_CULL) ? HLE_DECLINE : HLE_OK;
    if (rc == F3DEX_TRI_OK)
        return emit_bytes(f, cmd, len, 1);
    {   /* clipping */
        struct f3dex_vctx ctx;
        struct f3dex_clip_out co;
        const struct f3dex_vtx *vp[3] = { &v[0], &v[1], &v[2] };
        unsigned i;
        if (hle_cmd(t, LATCH_K_CLIP))
            return HLE_DECLINE;
        if ((hle_wneg(v[0].cx[3], v[0].cf[3]) || hle_wneg(v[1].cx[3], v[1].cf[3]) || hle_wneg(v[2].cx[3], v[2].cf[3])) && hle_cmd(t, LATCH_K_NEARCLIP))
            return HLE_DECLINE;
        if (f->ov != OV_CLIP) {
            load_overlay(f, 1);
            f->ov = OV_CLIP;
        }
        f3dex_load_vctx_geom(&ctx, t->dmem, f->fx);
        fx_clip(&ctx, vp, &co);
        for (i = 0; i < co.ntri; i++) {
            struct f3dex_tri_in tj = ti;
            unsigned l2 = 0;
            for (k = 0; k < 3; k++)
                tj.v[k] = co.tri[i][k];
            if (fx_tri_noclip(&tj, cmd, &l2) == F3DEX_TRI_OK && emit_bytes(f, cmd, l2, 1) != HLE_OK)
                return HLE_DECLINE;
        }
    }
    return HLE_OK;
}

/* the 1.x Rej builds: G_TRI2 draws w1's triangle, then w0's, and sends them as one chunk; G_TRI1 is w1's triangle (the code makes w0's one of three equal vertices, which has no area) */
static int cmd_tri_rej1(struct f3dex_task *f, uint32_t w0, uint32_t w1, int two)
{
    struct hle_task *t = f->t;
    uint32_t cmd[0xb0 / 4];
    uint8_t out[2 * 0xb0];
    uint16_t frac[16] = { 0 };
    unsigned j, k, tot = 0;
    if (!two && (f->exact || MUT(632, t->switched, 0))) {          /* (G_TRI1 writes w1's last byte over w0's three in the window: DMEM that is live when the task started with another build) */
        unsigned a = f->L->window + 312 - (unsigned)f->gp;
        for (k = 1; k < 4; k++)
            hle_st8(t, a + k, (uint8_t)w1);
    }
    for (j = 0; j < (two ? 2u : 1u); j++) {
        uint32_t ww = j ? w0 : w1;
        unsigned len = 0;
        const char *why = NULL;
        int r = rej1_tri_dmem(t->dmem, f->fx, f->b->rej, (ww >> 16) & 0xff, (ww >> 8) & 0xff, ww & 0xff, ((f->b->rej->flat1 ? w1 : ww) >> 16) & 0xff, frac, cmd, &len, &why);
        if (r < 0)
            return hle_decline(t, why);
        if (r != FX2_TRI_DRAW) {
            if (hle_cmd(t, LATCH_K_TRI_CULL))
                return HLE_DECLINE;
            continue;
        }
        for (k = 0; k < len; k++)
            out[tot + k] = (uint8_t)(cmd[k >> 2] >> (24 - 8 * (k & 3)));
        tot += MUT(619, len, j ? 0 : len);
    }
    return tot ? emit_bytes(f, out, tot, 1) : HLE_OK;
}

/* TRI1: the addresses are the bytes 1..3 of w1 (twice the vertex indices); TRI2: w1's triangle first, then w0's */
static int cmd_tri1(struct f3dex_task *f, uint32_t w1)
{
    int r;
    return tri_one(f, (w1 >> 16) & 0xff, (w1 >> 8) & 0xff, w1 & 0xff, (w1 >> 16) & 0xff, &r);
}
static int cmd_tri2(struct f3dex_task *f, uint32_t w0, uint32_t w1)
{
    int r;
    if (g_sq2d && !((w0 | w1) & 0xc1c1c1)) {            /* (N64_WIDE 2D: a letter of two triangles) */
        const unsigned v = f->L->vbuf, a[3] = { v + 20u * (w1 >> 16 & 0xff), v + 20u * (w1 >> 8 & 0xff), v + 20u * (w1 & 0xff) }, b[3] = { v + 20u * (w0 >> 16 & 0xff), v + 20u * (w0 >> 8 & 0xff), v + 20u * (w0 & 0xff) };
        r = W2_LETTER(f->t, a, b, f, w2e, hle_dm8(f->t, f->L->texture + 2), w2_src(f, f->k0));
        if (r)
            return r < 0 ? HLE_DECLINE : HLE_OK;
    }
    if (tri_one(f, (w1 >> 16) & 0xff, (w1 >> 8) & 0xff, w1 & 0xff, (w1 >> 16) & 0xff, &r) != HLE_OK)
        return HLE_DECLINE;
    return tri_one(f, (w0 >> 16) & 0xff, (w0 >> 8) & 0xff, w0 & 0xff, (w0 >> 16) & 0xff, &r);
}

/* F3DEX / F3DLX 0.95 G_QUAD (w1 bytes: v4, v1, v2, v3, twice the indices): two triangles split along the diagonal that is longer in y (v1-v3 against v2-v4); the second is skipped when the first was face-culled (the cull exit
 * returns with $31 = 0, which the quad code tests); the flat-shading vertex of both is v1 */
static int cmd_quad(struct f3dex_task *f, uint32_t w1)
{
    struct hle_task *t = f->t;
    unsigned a1 = (w1 >> 16) & 0xff, a2 = (w1 >> 8) & 0xff, a3 = w1 & 0xff, a4 = (w1 >> 24) & 0xff;
    int y[4], r, d13, d24;
    unsigned ad[4] = { a1, a2, a3, a4 }, i;
    for (i = 0; i < 4; i++) {
        if ((ad[i] & 1) || ad[i] >= 64)
            return hle_decline(t, "G_QUAD: vertex index outside the buffer");
        y[i] = (int16_t)hle_dm16(t, f->L->vbuf + 0x28u * (ad[i] >> 1) + 26);
    }
    d13 = y[2] - y[0]; if (d13 < 0) d13 = -d13;
    d24 = y[3] - y[1]; if (d24 < 0) d24 = -d24;
    {
        int swap = d13 - d24 > 0;                       /* (the disassembly prints subu's operands swapped: the code computes d13 - d24) */
        if (f->trace) fprintf(stderr, "F3DEX quad y %d %d %d %d d13 %d d24 %d swap %d\n", y[0], y[1], y[2], y[3], d13, d24, swap);
        if (tri_one(f, a1, a2, swap ? a4 : a3, a1, &r) != HLE_OK)
            return HLE_DECLINE;
        if (r == F3DEX_TRI_CULL)
            return HLE_OK;
        return tri_one(f, a3, a4, swap ? a2 : a1, a1, &r);
    }
}

/* ---- display-list control (dl.md 4, 5) ----------------------------------------------------------------------------------------------------------------------------------------- */
/* the end of the display list: pops a call, or ends the task. Returns 1 when the task ended, -1 to decline. */
static int enddl(struct f3dex_task *f)
{
    struct hle_task *t = f->t;
    int d = (int8_t)hle_dm8(t, f->L->depth) - 4;
    if (d < 0)
        return 1;
    f->k0 = ld32u(t, f->L->retstack + d);
    hle_st8(t, f->L->depth, (uint8_t)d);
    f->gp = 0;
    return (f->k0 & 7) ? -1 : 0;
}

/* the display-list address of a jump: the window is loaded from the 8-byte aligned address, which is also where the commands are */
static int jump_to(struct f3dex_task *f, uint32_t a)
{
    f->k0 = a;
    f->gp = 0;
    return (a & 7) ? hle_decline(f->t, "display list address not 8-byte aligned") : HLE_OK;
}

/* The kind of a handler pc of the build's tables. Class 0 (0x00 .. 0x3f) DMAs the operand first, class 2 (0x80 .. 0xbf) does not: a kind that belongs to the other class is not a command (BAD). */
static unsigned classify(const struct f3dex1_build *b, int cls0, unsigned h)
{
    static const uint8_t kind_of_pc[F1_NPC] = { K1_BAD, K1_NOP, K1_MTX, K1_MOVEMEM, K1_VTX, K1_DL, K1_LOADUC, K1_BRANCHZ, K1_TRI2, K1_MODVTX, K1_HALF2, K1_HALF1, K1_PERSP, K1_QUAD,
                                                 K1_CLRGEOM, K1_SETGEOM, K1_ENDDL, K1_OML, K1_OMH, K1_TEXTURE, K1_MOVEWORD, K1_POPMTX, K1_CULLDL, K1_TRI1 };
    unsigned k;
    if (h == b->pc[F1PC_nop])
        return cls0 ? K1_NOP0 : K1_NOP;
    for (k = F1PC_mtx; k < F1_NPC; k++)
        if (b->pc[k] && h == b->pc[k]) {
            unsigned kd = kind_of_pc[k];
            int c0 = kd == K1_MTX || kd == K1_MOVEMEM || kd == K1_VTX || kd == K1_DL;
            return c0 == cls0 ? kd : K1_BAD;
        }
    return K1_BAD;
}

/* the opcodes of the GBI (class 0: 0x00 .. 0x09, class 2: 0xaf .. 0xbf) through the build's handler tables (class 0 at jt0 + 2 op, class 2 at jt2 + 2 (op & 0x7f): dl.md 3.6); the other cells of the
 * overlapping tables are not handler pointers, and the other opcodes no game issues: BAD */
static void make_kinds(struct f3dex_task *f)
{
    unsigned op;
    memset(f->kind, K1_BAD, sizeof(f->kind));
    for (op = 0x00; op <= 0x09; op++)
        f->kind[op] = (uint8_t)classify(f->b, 1, hle_dm16(f->t, f->L->jt0 + 2 * op) & 0xffc);
    for (op = 0xaf; op <= 0xbf; op++)
        f->kind[op] = (uint8_t)classify(f->b, 0, hle_dm16(f->t, f->L->jt2 + 2 * (op & 0x7f)) & 0xffc);
}


static int load_ucode(struct f3dex_task *f, struct hle_cpu *c, uint32_t w0, uint32_t w1);
#include "hle_s2dex1.h"


/* ---- G_LOAD_UCODE (docs/native-f3dex.md section 5) ------------------------------------------------------------------------------------------------------------------------------- */
/* Tasks that load another text in the middle and decline at the command (SpaceStation Silicon Valley and Pokemon Puzzle League load S2DEX 1.x) have done native work for nothing: the text and data pointers of
 * a task are remembered with the number of tasks that ran with them and the number that declined at a load. When more than half did, the next tasks with the same pair decline at once, every 64th runs again
 * (the F3DEX2 front-end's rule, hle_f3dex2.c; the counts are halved from 1024 runs on). */
static struct { uint32_t uc, data; unsigned runs, loads, skip; } l_loads[8];
static unsigned l_nloads;

static int load_known(const struct hle_task *t)
{
    unsigned i;
    static int off = -1;
    if (off < 0)
        off = getenv("F3DEX_NO_LOADMEM") != NULL;          /* (a measurement aid: the memory off, tasks that load decline late) */
    if (off)
        return 0;
    for (i = 0; i < l_nloads; i++)
        if (l_loads[i].uc == hle_dm32(t, 0xfd0) && l_loads[i].data == hle_dm32(t, 0xfd8)) {
            if (MUT(466, l_loads[i].loads * 2 > l_loads[i].runs, 1) && ++l_loads[i].skip % 64 != 0)
                return 1;
            if (++l_loads[i].runs >= 1024) {
                l_loads[i].runs /= 2;
                l_loads[i].loads /= 2;
            }
            return 0;
        }
    return 0;
}

static void load_note(const struct f3dex_task *f)
{
    unsigned i;
    for (i = 0; i < l_nloads; i++)
        if (l_loads[i].uc == f->p_uc && l_loads[i].data == f->p_data) {
            l_loads[i].loads++;
            return;
        }
    if (l_nloads < sizeof(l_loads) / sizeof(l_loads[0])) {
        l_loads[l_nloads].uc = f->p_uc;
        l_loads[l_nloads].data = f->p_data;
        l_loads[l_nloads].runs = 1;
        l_loads[l_nloads++].loads = 1;
    }
}

/* the load of these pointers ran through (the loaded text has a build now): the pointers start afresh, or load_known would decline them 63 tasks in 64 for as long as the old loads outnumber the runs */
static void load_took(const struct f3dex_task *f)
{
    unsigned i;
    for (i = 0; i < l_nloads; i++)
        if (l_loads[i].uc == f->p_uc && l_loads[i].data == f->p_data) {
            l_loads[i].loads = 0;
            l_loads[i].runs = 1;
            l_loads[i].skip = 0;
        }
}

/* The build a G_LOAD_UCODE loads: the one whose text is the first 0xf48 bytes at `src` (f3dex1_build.load_key; a build the probe latched for this text has the key as its id: probe.c, and comes first, as in the
 * F3DEX2 front-end's loaded_build). Only a build of this front-end can be taken over. The keys of the last two texts are remembered (compared with memcmp against RDRAM). NULL: not a registered (or latched) build. */
static const struct hle_ucode *loaded_build(const struct hle_task *t, uint32_t src)
{
    static struct { uint8_t text[0xf48]; uint32_t addr; uint64_t key; int used; } slot[2];
    static unsigned next;
    const struct hle_ucode *u;
    uint64_t key = 0;
    unsigned i;
    HLE_SEEN(t, src, 0x1000);
    for (i = 0; i < 2; i++)
        if (slot[i].used && slot[i].addr == src && !memcmp(slot[i].text, t->rdram + src, 0xf48)) {
            key = slot[i].key;
            break;
        }
    if (i == 2) {
        key = armlet_ucode_hash(t->rdram, src, 0xf48);
        i = next++ & 1;
        memcpy(slot[i].text, t->rdram + src, 0xf48);
        slot[i].addr = src;
        slot[i].key = key;
        slot[i].used = 1;
    }
    key = MUT(467, key, ~key);
    u = armlet_hle_find(key);
    if (u && !hle_build_usable(t, u))                   /* a derived build that is not latched is not taken over, and neither is a registered one in its place (ARMLET_PROBE_FORCE) */
        return NULL;
    if (u && u->fam == &f3dex1_fam && ((const struct f3dex1_build *)u->fam_data)->load_key == key) {
        static const struct hle_ucode *logged[8];
        static unsigned nlogged;
        unsigned q;
        for (q = 0; q < nlogged && logged[q] != u; q++)
            ;
        if (!t->dx && q == nlogged && nlogged < 8 && !strncmp(u->name, "derived", 7)) {
            logged[nlogged++] = u;
            armlet_log(M64MSG_INFO, "hle: G_LOAD_UCODE of %016llx runs the latched build \"%s\"", (unsigned long long)key, u->name);
        }
        return u;
    }
    for (u = armlet_hle_next(NULL); u; u = armlet_hle_next(u))
        if (u->fam == &f3dex1_fam && key && hle_build_usable(t, u) && ((const struct f3dex1_build *)u->fam_data)->load_key == key)
            return u;
    return NULL;
}

/* The state of the loop from the interpreter at the first fetch of the microcode's command loop: at the start of the task and after the initialisation of a microcode that G_LOAD_UCODE started. Declines a state
 * the front-end does not know. */
static int enter(struct f3dex_task *f, const struct hle_cpu *c)
{
    struct hle_task *t = f->t;
    const struct f3dex_layout *L = f->L;
    f->s2 = f->b->s2;
    if (f->s2)
        return s2_enter(f, c);
    f->k0 = c->r[HLE_REG_K0] - 320;                     /* $26 = the address after the first window */
    f->gp = 320;
    f->ov = OV_TEXT;
    f->wp = hle_dm32(t, L->rdp_wp);
    f->fstart = hle_dm32(t, L->fifo);
    f->fend = hle_dm32(t, L->fifo + 4);
    if (f->wp & 7)
        return hle_decline(t, "RDP write pointer not 8-byte aligned");
    if (*t->cr[11] & 1)                                 /* (the microcode's start clears XBUS with DPC_STATUS <- 1: the lists are the FIFO's whatever the previous task left) */
        return hle_decline(t, "XBUS still set after the start of the task");
    *t->cr[11] |= MUT(490, 0, 1);
    if (f->trace) fprintf(stderr, "F3DEX enter k0 %08x k1 %x gp %x s7 %x bufsel %x\n", f->k0, c->r[27], c->r[28], c->r[23], f->b->rej ? hle_dm16(t, f->b->rej->bufsel) : 0);
    if ((f->k0 & 7) || c->r[27] != L->window || c->r[28] != L->operand || c->r[23] != L->outbuf)
        return hle_decline(t, "unusual state at the command loop");
    if (f->b->rej && hle_dm16(t, f->b->rej->bufsel) != c->r[23])
        return hle_decline(t, "unusual state at the command loop");
    make_kinds(f);
    return HLE_OK;
}

/* G_LOAD_UCODE (opcode 0xaf; w1: the text's RDRAM address; G_RDPHALF_1's word, DMEM L->half1: the data's; w0 & 0xffff: the data's DMA length register). The command's handler (pc f3dex1_build.pc[loaduc], in the
 * part of the text that stays in IMEM) saves the display list position (the next command's address, k0 + k1 - gp) in OSTask.data_ptr (DMEM 0xff0) and the text address in OSTask.ucode (0xfd0), copies the first
 * 0xf18 bytes of the text to IMEM 0x80 and the data to DMEM 0, waits for the DMA and starts the new text at IMEM 0x80. That is the start of a task that continues the old one: the initialisation (a "fresh" start, the
 * flags word of OSTask is clear) patches the DMA table with the new text address, sets the FIFO bounds and the RDP write pointer from OSTask (the data overwrites the DMEM words they are kept in, so they are
 * the data image's, which the task has to have prepared), fetches the first window from data_ptr and enters the loop. It runs on the interpreter, as at the start of the task, up to the new build's first command
 * fetch. What the microcode carries across is what that code does not write: DMEM above the data it loads (OSTask, the matrices and the vertex buffer when the data is shorter than they begin, the segments table
 * ...), IMEM outside the text copied (0 .. 0x7f and 0xf98 .. 0xfff: the loop head and the DMA routines, equal in the 1.2x builds: tails that differ decline), the SP / DPC registers and RDRAM. The loop's own
 * state is made anew from the interpreter's (enter), and the staged output goes to the FIFO first, so that RDRAM, DPC_END and DMEM have what the microcode has at the command. The same text is a re-initialisation
 * (the display list goes on where it was); the text of another registered (or latched) F3DEX 1.x build changes the record the loop works with. Anything else declines. Returns HLE_STOP to go on, or what f3dex_run returns. */
/* The part of a text that a G_LOAD_UCODE leaves in IMEM (0xf18 .. 0xf7f of the text, IMEM 0xf98 .. 0xfff; what lies behind 0xf80 is the overlay code the text is followed by) must be the same in the text that loads and the one that is loaded: the loop head and the DMA routines. The one place the F3DEX 1.2x
 * texts and S2DEX 1.x differ in is the wait for the DMA (text 0xf48 .. 0xf4f, IMEM 0xfc8 / 0xfcc): S2DEX spins on its own pc and reads the status once more in the delay slot, F3DEX branches back to the read. A wait ends at the
 * first read when the DMA is done, which it always is in the emulation, so the one routine is as good as the other (docs/ucode-s2dex1.md, section 6). */
static int tail_differs(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a + 0xf18, b + 0xf18, 0xf48 - 0xf18) || memcmp(a + 0xf50, b + 0xf50, 0xf80 - 0xf50);
}

/* ---- L3DEX: the line commands on the interpreter (docs/native-f3dex.md section 10) ------------------------------------------------------------------------------------------------ */
/* G_LINE3D and the outlines of G_TRI1 / G_TRI2 run the microcode's own code from the opcode's handler (the operands read from the window, the line routine at 0x910 with its clipping, its RDP commands
 * and its flush per line) to the loop return: the staged output is synced first, the command is put where the handler reads it, and the FIFO pointer and the DMA registers are taken back after */
static int l3_line(struct f3dex_task *f, struct hle_cpu *c, uint32_t w0, uint32_t w1, unsigned op)
{
    struct hle_task *t = f->t;
    const struct f3dex_layout *L = f->L;
    unsigned at = L->window + 320 - (unsigned)f->gp;     /* (the address after the command, the microcode's k1) */
    int rc;
    static int off = -1;
    if (off < 0)
        off = getenv("F3DEX_L3_NOLINES") != NULL;          /* (a measurement aid: the lines declined, the task on the JIT) */
    if (off)
        return hle_decline(t, "L3DEX: line commands off (F3DEX_L3_NOLINES)");
    sync_out(f);
    hle_st32(t, at - 8, w0);
    hle_st32(t, at - 4, w1);
    c->r[HLE_REG_T9] = w0;
    c->r[HLE_REG_T8] = w1;
    c->r[HLE_REG_K0] = f->k0 + f->gp;
    c->r[HLE_REG_K1] = MUT(653, at, at - 8);
    c->r[28] = L->operand;
    c->r[HLE_REG_S7] = L->outbuf;
    c->r[29] = 0x110;
    c->pc = hle_dm16(t, L->jt2 + 2 * (op & 0x7f)) & 0xffc;
    c->stop_pc = f->b->pc[F1PC_nop];
    c->steps = 0;
    if (f->l3v == 2)
        return hle_decline(t, "L3DEX: a line after the host's G_VTX (its vector registers)");
    if (f->l3v == 1 && MUT(655, 1, 0)) {                /* G_VTX's loads of v8 .. v15, from the MVP of its time (a G_MTX since then changed DMEM, not the registers) */
        uint8_t cur[64];
        unsigned k, pc = c->pc;
        for (k = 0; k < 64; k++) {
            cur[k] = hle_dm8(t, L->mvp + k);
            hle_st8(t, L->mvp + k, f->l3mvp_img[k]);
        }
        c->r[HLE_REG_RA] = f->b->pc[F1PC_nop];
        c->pc = f->b->l3mvp;
        rc = hle_rsp_run(t, c);
        for (k = 0; k < 64; k++)
            hle_st8(t, L->mvp + k, cur[k]);
        if (rc != HLE_STOP)
            return HLE_DECLINE;
        c->pc = pc;
        c->steps = 0;
    }
    f->l3v = 0;
    if (!f->exact && MUT(654, 1, 0)) {                    /* (the registers as the lean mode's DMAs would have left them: a line the code rejects issues none) */
        hle_mtc0(t, 0, f->dc0);
        hle_mtc0(t, 1, f->dc1);
    }
    rc = hle_rsp_run(t, c);
    if (rc == HLE_OK)
        return hle_decline(t, "L3DEX: the line code ended the task");
    if (rc != HLE_STOP)
        return HLE_DECLINE;
    f->wp = hle_dm32(t, L->rdp_wp);
    f->vend = f->wp;
    f->vend_dirty = 0;
    f->dc0 = *t->cr[0];
    f->dc1 = *t->cr[1];
    return HLE_OK;
}

static int load_ucode(struct f3dex_task *f, struct hle_cpu *c, uint32_t w0, uint32_t w1)
{
    struct hle_task *t = f->t;
    const struct f3dex_layout *L = f->L;
    const struct f3dex1_build *nb = f->b;
    uint32_t src = w1 & 0x7ffff8, cur = f->uc & 0x7ffff8, size = ((w0 & 0xfff) | 7) + 1;
    int rc;

    if (++f->nloads > 64)
        return hle_decline(t, "too many G_LOAD_UCODE in a task");
    if (src + 0x1000 > 0x800000 || cur + 0x1000 > 0x800000) {
        if (!t->dx)
            load_note(f);
        return hle_decline(t, "G_LOAD_UCODE outside RDRAM");
    }
    HLE_SEEN(t, src, 0x1000);
    HLE_SEEN(t, cur, 0x1000);
    if (memcmp(t->rdram + src, t->rdram + cur, 0x1000)) {
        const struct hle_ucode *nu = loaded_build(t, src);
        if (MUT(463, 1, 0))                             /* (the probe derives a loaded text too, from a replay as well: the data image is what DMA fills DMEM 0 with, `size` bytes) */
            armlet_probe_note_load(src, hle_dm32(t, L->half1), (w0 & 0xfff) + 1);
        if (f->trace)
            fprintf(stderr, "F3DEX G_LOAD_UCODE text %08x key %016llx data %08x -> %s\n", src, (unsigned long long)armlet_ucode_hash(t->rdram, src, 0xf48), hle_dm32(t, L->half1), nu ? nu->name : "(not registered)");
        if (!nu || (t->ctx && !armlet_gfx_allowed(&t->ctx->cfg, nu->id))) {
            if (!t->dx)
                load_note(f);
            return hle_decline(t, "G_LOAD_UCODE of another ucode");
        }
        if (hle_cmd(t, LATCH_K_LOAD))                   /* (the latch policy: a ucode load is a risky path of the host build) */
            return HLE_DECLINE;
        if (!t->dx)
            load_took(f);
        f->nu = nu;
        if (MUT(464, tail_differs(t->rdram + src, t->rdram + cur), 0)) {
            if (!t->dx)
                load_note(f);
            return hle_decline(t, "G_LOAD_UCODE: the part of the text that stays in IMEM differs");
        }
        nb = (const struct f3dex1_build *)nu->fam_data;
        if (MUT(470, size < 0x800, 0)) {                /* the data segments of the builds differ in a few constants (the end of the overlay window ..) that the other build's code reads: only a whole image is a state the front-end knows */
            if (!t->dx)
                load_note(f);
            return hle_decline(t, "G_LOAD_UCODE of another build with a partial data image");
        }
    }
    if (!nb->s2 && (f3dex_lay(&nb->fx)->vtab < f3dex_lay(&nb->fx)->mw_tab + 2 || !nb->pc[F1PC_head]))
        return hle_decline(t, "the build's G_MOVEWORD table has no room");
    if (f->junk && size > L->vbuf) {                   /* (only a decline: the slots the data overwrites would hold its flags and no longer be junk, which the native code would have to follow) */
        if (!t->dx)
            load_note(f);
        return hle_decline(t, "G_LOAD_UCODE data over F3DLX vertices loaded with clipping off");
    }

    if (MUT(462, 0, 1))                                 /* (a mutation: the command does nothing) */
        return HLE_STOP;
    sync_out(f);                                        /* RDRAM, the FIFO write pointer in DMEM and DPC_END as the microcode has them */
    c->r[HLE_REG_T9] = w0;                              /* the registers as the loop head leaves them for the handler */
    c->r[HLE_REG_T8] = w1;
    c->r[HLE_REG_K0] = f->k0 + f->gp;
    c->r[HLE_REG_K1] = L->operand - f->gp;
    c->r[28] = L->operand;
    if (f->s2) {                                        /* S2DEX 1.x's loop: k1 counts the bytes left in the window up to 0 (negative), the output pointer is live, the handler clears $28 itself */
        c->r[HLE_REG_K1] = (uint32_t)-f->gp;
        c->r[28] = 0;
        c->r[HLE_REG_S7] = f->s7;
    }
    if (MUT(460, 0, 1))
        c->r[HLE_REG_K0] = f->k0 + f->gp + 8;
    c->pc = f->b->pc[F1PC_loaduc];
    c->stop_pc = nb->pc[F1PC_head];
    rc = hle_rsp_run(t, c);
    if (rc == HLE_OK)
        return HLE_OK;                                  /* the task ended in the initialisation */
    if (rc != HLE_STOP)
        return HLE_DECLINE;
    if (*t->cr[4] & 0x80)
        return hle_decline(t, "yield request pending");
    f->uc = MUT(468, src, f->uc);
    if (nb != f->b) {
        t->switched = 1;
        hle_bind(t, f->nu);                             /* (the loaded build's gate, or its counting in a replay that validates it) */
    }
    f->b = MUT(461, nb, f->b);
    f->L = f3dex_lay(&f->b->fx);
    f->fx = &f->b->fx;
    if (enter(f, c) != HLE_OK)
        return HLE_DECLINE;
    return HLE_STOP;
}

#ifdef JOEY64_INTERP_TRACE
#include "../interp_trace.h"
#include "../interp_gen.h"
#include <math.h>
/* (developer only, interpolation P2, interp_gen.c) F3D fixed-point matrices as doubles and back */
static void itp_mtx_d(const struct f3dex_mtx *m, double *o)
{
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            o[4 * r + c] = (double)(int32_t)((uint32_t)(uint16_t)m->i[r][c] << 16 | m->f[r][c]) / 65536.0;
}
static void itp_d_mtx(const double *o, struct f3dex_mtx *m)
{
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            double x = o[4 * r + c] * 65536.0;
            long long v = x > 2147483647.0 ? 2147483647ll : x < -2147483648.0 ? -2147483647ll - 1 : llround(x);
            m->i[r][c] = (int16_t)((uint32_t)v >> 16);
            m->f[r][c] = (uint16_t)v;
        }
}
/* the real run: what the replay will read, each vertex load's matrices, the render state of its draws */
static void itp_f3dex_rec(struct f3dex_task *f, unsigned op, uint32_t w0, uint32_t w1)
{
    struct hle_task *t = f->t;
    unsigned kd;
    itp_mark(f->k0 - 8, 320);
    if (op >= 0xc0) {
        if (op == 0xfc)
            itp_rec_cmd(ITP_K_STATE, 0, 0, (uint64_t)(w0 & 0xffffff) << 32 | w1);
        else if (op == 0xfd)
            itp_rec_cmd(ITP_K_TIMG, seg(f, w1), 0, 0);
        else if (op == 0xff)
            itp_rec_cmd(ITP_K_CIMG, seg(f, w1), w0 & 0xffffff, 0);
        return;
    }
    if (f->s2 || (op >= 0x40 && op < 0x80))             /* (S2DEX 1.x: no matrices or vertices to record; its objects are read by hle_dma_read, which marks them) */
        return;
    kd = f->kind[op];
    if (op < 0x40)
        itp_mark(seg(f, w1), (w0 & 0x3ff) + 1);
    switch (kd) {
    case K1_MTX: {
        unsigned pp = (w0 >> 16) & 0xff;
        if (pp & 1)
            itp_rec_cmd(ITP_K_PROJ, 0, 0, 0);
        else if (pp & 2) {
            uint64_t h = 0xcbf29ce484222325ull;
            uint32_t a = seg(f, w1);
            for (int i = 0; i < 16; i++) {
                h ^= hle_rd32(t, a + 4 * i);
                h *= 0x100000001b3ull;
            }
            itp_rec_cmd(ITP_K_MTX_LOAD, 0, 0, h);
        } else
            itp_rec_cmd(ITP_K_MTX_MUL, 0, 0, 0);
        break;
    }
    case K1_POPMTX:
        itp_mark(hle_dm32(t, f->L->mtx_sp) - 64, 64);
        itp_rec_cmd(ITP_K_POP, 0, 0, 0);
        break;
    case K1_VTX: {
        struct f3dex_mtx a, b;
        double mv[16], pj[16];
        f3dex_load_mtx(&a, t->dmem, f->L->mv, 0);
        f3dex_load_mtx(&b, t->dmem, f->L->proj, 0);
        itp_mtx_d(&a, mv);
        itp_mtx_d(&b, pj);
        itp_rec_vtx(f->k0 - 8, seg(f, w1), (w0 >> 10) & 0x3f, mv, pj);
        break;
    }
    case K1_TRI1: itp_rec_cmd(ITP_K_TRI, 1, 0, 0); break;
    case K1_QUAD: itp_rec_cmd(ITP_K_TRI, 2, 0, 0); break;
    case K1_TRI2: itp_rec_cmd(ITP_K_TRI, 2, 0, 0); break;
    case K1_OML: itp_rec_cmd(ITP_K_STATE, 1, w0, w1); break;
    case K1_OMH: itp_rec_cmd(ITP_K_STATE, 2, w0, w1); break;
    case K1_SETGEOM: itp_rec_cmd(ITP_K_STATE, 3, w1, 0); break;
    case K1_CLRGEOM: itp_rec_cmd(ITP_K_STATE, 4, w1, 0); break;
    case K1_TEXTURE: itp_rec_cmd(ITP_K_STATE, 5, 0, (uint64_t)w0 << 32 | w1); break;
    }
}
/* the shadow replay: this vertex load's matrices replaced by the generated frame's (DMEM left alone when they are the same) */
static void itp_f3dex_shadow(struct f3dex_task *f)
{
    struct hle_task *t = f->t;
    const struct f3dex_layout *L = f->L;
    double mv[16], pj[16];
    struct f3dex_mtx a, b, ca, cb;
    if (!itp_shadow_vtx(f->k0 - 8, mv, pj))
        return;
    itp_d_mtx(mv, &a);
    itp_d_mtx(pj, &b);
    f3dex_load_mtx(&ca, t->dmem, L->mv, 0);
    f3dex_load_mtx(&cb, t->dmem, L->proj, 0);
    if (!memcmp(&a, &ca, sizeof(a)) && !memcmp(&b, &cb, sizeof(b)))
        return;
    f3dex_store_mtx(&a, t->dmem, L->mv);
    f3dex_store_mtx(&b, t->dmem, L->proj);
    mvp_recompute(f);
    hle_st8(t, L->lights, 0xff);
}
#endif

static int f3dex_run(struct hle_task *t, const struct hle_ucode *u)
{
    const struct f3dex1_build *b = (const struct f3dex1_build *)u->fam_data;
    const struct f3dex_layout *L = f3dex_lay(&b->fx);
    struct f3dex_task f;
    struct hle_cpu c;
    int rc;
    static int exact = -1;

    if (exact < 0) {
        exact = 0;
        prof_init();
    }
    exact = hle_exact();      /* debugging: issue the microcode's DMA reads too (DMEM staging, the SP register write events) */
    memset(&f, 0, sizeof(f));
    f.t = t;
    f.b = b;
    f.L = L;
    f.fx = &b->fx;
    f.exact = exact;
    { static int tr = -1; if (tr < 0) tr = getenv("F3DEX_TRACE") != NULL; f.trace = tr; }
    wide2d_task_begin();
    w2_held = 0;
    t->fam = &f;
    if (hle_dm32(t, 0xfc4) & 1)
        return hle_decline(t, "yielded task");
    if (*t->cr[4] & 0x80)
        return hle_decline(t, "yield request pending");
    if (!b->s2 && L->vtab < L->mw_tab + 2)
        return hle_decline(t, "the build's G_MOVEWORD table has no room");
    f.uc = hle_dm32(t, 0xfd0);
    f.p_uc = f.uc;
    f.p_data = hle_dm32(t, 0xfd8);
    if (!t->dx && load_known(t))
        return hle_decline(t, "an earlier task with these pointers loaded another ucode");

    /* the boot code and the microcode's initialisation, on the interpreter, up to the command loop head */
    uint64_t tt0 = P.prof ? now_ns() : 0, ti0 = tt0;
    hle_cpu_init(t, &c, t->start_pc, 1u << 16);
    c.stop_pc = b->pc[F1PC_head];
    rc = hle_rsp_run(t, &c);
    if (P.prof) P.ns_init += now_ns() - ti0;
    if (rc == HLE_OK)
        return HLE_OK;                                  /* the boot code ended the task (a pending signal): exactly as the microcode */
    if (rc != HLE_STOP)
        return HLE_DECLINE;
    if (enter(&f, &c) != HLE_OK)
        return HLE_DECLINE;
    f.dc0 = *t->cr[0];
    f.dc1 = *t->cr[1];

    for (;;) {
        uint32_t w0, w1;
        unsigned op;
        if (f.bad)
            return hle_decline(t, f.bad);
        if (++f.ncmds > 30000)
            return hle_decline(t, "more commands than the status polls allow");
        if (g_wide_k > 0 && ring_hit(&f, f.k0, 8))
            return hle_decline(t, "the display list is inside the RDP output ring");
        w0 = hle_rd32(t, f.k0);
        w1 = hle_rd32(t, f.k0 + 4);
        f.k0 += 8;
        f.gp -= 8;
        op = w0 >> 24;
        if (hle_cmd(t, op))                             /* (the latch policy's command-kind gate; the count of a replay under validation) */
            return HLE_DECLINE;
#ifdef JOEY64_INTERP_TRACE
        if (f.s2 || !f.b->rej) {                        /* (S2DEX 1.x too: a task that starts in it sets the colour image there, Yoshi's Story) */
            if (itp_live && !t->dx)
                itp_f3dex_rec(&f, op, w0, w1);
            else if (!f.s2 && itp_shadow_dx && (void *)t->dx == itp_shadow_dx && op < 0x40 && f.kind[op] == K1_VTX)
                itp_f3dex_shadow(&f);
        }
#endif
        if (f.trace) fprintf(stderr, "F3DEX cmd %u: %08x %08x\n", f.ncmds, w0, w1);
        if (wide2d_before_cmd(&f, w2e))                 /* (N64_WIDE 2D: the game's othermode back after a squeezed orthographic matrix) */
            return HLE_DECLINE;
        if (w2_held && (op >= 0xc0 || (f.kind[op] != K1_HALF1 && f.kind[op] != K1_HALF2))) {      /* (a held rectangle whose halves did not follow: as it was) */
            w2_held = 0;
            if (emit8(&f, w2_hw0, w2_hw1) != HLE_OK)
                return HLE_DECLINE;
        }
        if (f.s2) {                                     /* S2DEX 1.x (hle_s2dex1.h) */
            rc = s2_cmd(&f, &c, op, w0, w1);
            if (rc == S2R_END)
                return s2_end(&f, &c);
            if (rc == S2R_FINISH)
                return HLE_OK;
            if (rc != HLE_OK)
                return rc;
            b = f.b;                                    /* (a G_LOAD_UCODE may have switched the build) */
            L = f.L;
            f.dc0 = *t->cr[0];                          /* (the interpreter ran the new text's start-up: its DMAs are real) */
            f.dc1 = *t->cr[1];
        } else if (op >= 0xc0) {                        /* the RDP commands: copied, the segment address of the image commands resolved */
            if (op >= 0xfd)
                w1 = seg(&f, w1);
            else if (op == 0xed && MUT(648, b->l3brk, 0)) {      /* L3DEX: the scissor for the line code's clipping, ulx uly lrx lry */
                hle_st16(t, 0x144, (uint16_t)((w0 >> 12) & 0xfff));
                hle_st16(t, 0x146, (uint16_t)(w0 & 0xfff));
                hle_st16(t, 0x148, (uint16_t)((w1 >> 12) & 0xfff));
                hle_st16(t, 0x14a, (uint16_t)(w1 & 0xfff));
            }
            if (g_wide_k <= 0 && g_wide_on > 0)
                wide2d_plain(&w0, &w1);
            if (g_wide_k > 0 && (op == 0xe4 || op == 0xe5) && wide2d_on()) {     /* (N64_WIDE 2D: held for its halves) */
                w2_held = 1; w2_hw0 = w0; w2_hw1 = w1;
            } else if (g_wide_k > 0 ? wide2d_pass(&f, w2e, w0, w1) : emit8(&f, w0, w1) != HLE_OK)
                return HLE_DECLINE;
        } else if (op >= 0x40 && op < 0x80) {
            /* class 1: a no-op without a DMA */
        } else {
            unsigned kd = f.kind[op];
            if (op < 0x40) {                            /* class 0: a DMA into the operand buffer is started for every one of them; then the handler */
                /* (the DMA is not issued in the lean mode, and the buffer and the output buffer after it are dead: a length that runs on into the live DMEM past the output buffer is not a game's) */
                /* (the 1.x Rej builds: the output buffers behind it are dead between commands up to 0xf48, which no DMA reaches; F3DLP.Rej's G_VTX of up to 62 vertices runs into them) */
                if (MUT(227, dma_bytes(w0) > (b->rej ? MUT(643, 0xf48u, L->outbuf) : (unsigned)L->outbuf) - L->operand, 0))
                    return hle_decline(t, "class-0 operand longer than the operand buffer");
                dma_note(&f, L->operand, seg(&f, w1), w0 & 0x3ff);
            }
            switch (kd) {
            case K1_NOP0:
                if (f.exact)
                    hle_dma_read(t, L->operand, seg(&f, w1), w0 & 0x3ff);
                break;
            case K1_NOP:
                break;
            case K1_MTX: if (cmd_mtx(&f, w0, w1) != HLE_OK) return HLE_DECLINE; break;
            case K1_MOVEMEM: if (cmd_movemem(&f, w0, w1) != HLE_OK) return HLE_DECLINE; break;
            case K1_VTX: if (cmd_vtx(&f, w0, w1) != HLE_OK) return HLE_DECLINE; break;
            case K1_DL: {
                int d = (int8_t)hle_dm8(t, L->depth);
                if (f.exact)
                    hle_dma_read(t, L->operand, seg(&f, w1), w0 & 0x3ff);
                if (((w0 >> 16) & 0xff) == 0) {          /* a call */
                    if (d < 0)
                        return hle_decline(t, "G_DL: negative stack depth");
                    if (d - 68 > 0)
                        break;                          /* the stack is full: the command is ignored */
                    if (MUT(625, 1, 0))
                        st32u(t, L->retstack + d, f.k0);
                    else
                        hle_st32(t, L->retstack + d, f.k0);
                    hle_st8(t, L->depth, (uint8_t)(d + 4));
                }
                if (jump_to(&f, seg(&f, w1)) != HLE_OK)
                    return HLE_DECLINE;
                break;
            }
            case K1_HALF1:
                hle_st32(t, L->half1, w1);
                break;
            case K1_HALF2:
                if (w2_held) {
                    struct wide2d_src src = w2_src(&f, f.k0);
                    w2_held = 0;
                    if (wide2d_rect(&f, w2e, w2_hw0, w2_hw1, hle_dm32(t, L->half1), w1, hle_dm32(t, L->omh), hle_dm32(t, L->oml), &src))
                        return HLE_DECLINE;
                    break;
                }
                if (emit8(&f, hle_dm32(t, L->half1), w1) != HLE_OK)
                    return HLE_DECLINE;
                break;
            case K1_LOADUC: {
                int r = load_ucode(&f, &c, w0, w1);
                if (r != HLE_STOP)
                    return r;
                b = f.b;
                L = f.L;
                break;
            }
            case K1_BRANCHZ: {
                uint32_t vz;
                if (b->rej) {                           /* (the screen z of the record w0 >> 10 bytes in: the GBI's 5 v << 12; F3DLP.Rej w0 << 3, the address wrapping as DMEM's) */
                    unsigned rs = rej1_rec(b->rej), o = (b->rej->lp ? MUT(637, w0 << 3, w0 << 2) : w0 >> 10) & 0xfff;
                    if (MUT(620, o % rs || o >= rs * rej1_nslots(b->rej), 0))
                        return hle_decline(t, "G_BRANCH_Z vertex out of range");
                    vz = hle_dm32(t, b->rej->vbuf + o + 4);
                } else {
                    if (MUT(472, f1_vidx_bad(w0), 0))  /* (as G_MODIFYVTX: the slot address of an offset past the table is staged data the lean mode does not have) */
                        return hle_decline(t, "G_BRANCH_Z vertex out of range");
                    vz = hle_dm32(t, hle_dm16(t, L->vtab + (w0 & 0xfff)) + 0x1c);
                }
                if ((int32_t)(vz - w1) <= 0 && hle_cmd(t, LATCH_K_BRZ))
                    return HLE_DECLINE;
                if ((int32_t)(vz - w1) <= 0 && jump_to(&f, seg(&f, hle_dm32(t, L->half1))) != HLE_OK)
                    return HLE_DECLINE;
                break;
            }
            case K1_TRI2:
                if (b->l3brk) {
                    if (l3_line(&f, &c, w0, w1, op) != HLE_OK)
                        return HLE_DECLINE;
                    break;
                }
                if ((b->rej ? cmd_tri_rej1(&f, w0, w1, 1) : cmd_tri2(&f, w0, w1)) != HLE_OK)
                    return HLE_DECLINE;
                break;
            case K1_MODVTX: {
                if (g_wide_k > 0 && ((w0 >> 16) & 0xff) == 0x18 && wide2d_on()) {     /* (N64_WIDE 2D: a corner the game places on the screen) */
                    struct wide2d_src src = w2_src(&f, f.k0);
                    w1 = wide2d_modxy(&src, w0, w1);
                }
                if (b->rej) {                           /* the field's offset ^ 0x18 into the record of w0 * 10 (F3DLP.Rej * 8; 0x10 colour -> +8, 0x14 st -> +12, 0x18 xy -> +0, 0x1c z -> +4) */
                    unsigned v2 = w0 & 0xfff, fo = (w0 >> 16) & 0xff;
                    if (MUT(621, (v2 & 1) || v2 >= 2 * rej1_nslots(b->rej) || fo < 0x10 || fo > 0x1c || (fo & 3), 0))
                        return hle_decline(t, "G_MODIFYVTX out of range");
                    st32u(t, b->rej->vbuf + rej1_rec(b->rej) / 2 * v2 + (fo ^ MUT(622, 0x18, 0x10)), w1);
                    break;
                }
                if (MUT(471, f1_vidx_bad(w0) || ((w0 >> 16) & 0xff) >= 0x28 || ((w0 >> 16) & 3), 0))      /* a vertex outside the 32 slots, an odd number, or a field outside the record: the slot address is read from, and the store goes to, anywhere in DMEM (Toy Story 2 perturbed: 0x800 read the staging area the lean mode does not fill) */
                    return hle_decline(t, "G_MODIFYVTX out of range");
                unsigned va = hle_dm16(t, L->vtab + (w0 & 0xfff));
                st32u(t, ((w0 >> 16) & 0xff) + va, w1);
                break;
            }
            case K1_PERSP:
                hle_st16(t, L->persp, (uint16_t)w1);
                break;
            case K1_QUAD:
                if (b->l3brk) {
                    if (l3_line(&f, &c, w0, w1, op) != HLE_OK)
                        return HLE_DECLINE;
                    break;
                }
                if (cmd_quad(&f, w1) != HLE_OK)
                    return HLE_DECLINE;
                break;
            case K1_CLRGEOM: hle_st32(t, L->geom, hle_dm32(t, L->geom) & ~w1); break;
            case K1_SETGEOM: hle_st32(t, L->geom, hle_dm32(t, L->geom) | w1); break;
            case K1_ENDDL: {
                int e = enddl(&f);
                if (e > 0)
                    goto end;
                if (e < 0)
                    return hle_decline(t, "display list address not 8-byte aligned");
                break;
            }
            case K1_OML: case K1_OMH: {
                unsigned a = kd == K1_OML ? L->oml : L->omh;
                uint32_t m = (uint32_t)(((1u << (w0 & 31)) - 1) << ((w0 >> 8) & 31));
                hle_st32(t, a, (hle_dm32(t, a) & ~m) | w1);
                if (emit8(&f, wide2d_om(hle_dm32(t, L->omh), hle_dm32(t, L->oml)), hle_dm32(t, L->oml)) != HLE_OK)
                    return HLE_DECLINE;
                break;
            }
            case K1_TEXTURE:
                hle_st32(t, L->texture, w0);
                hle_st32(t, L->texture + 4, w1);
                hle_st32(t, L->geom, (hle_dm32(t, L->geom) & ~2u) | ((w0 & 1) << 1));
                break;
            case K1_MOVEWORD: {
                unsigned ii = w0 & 0xff;
                unsigned off = (w0 >> 8) & 0xffff;
                if ((ii & 1) || ii > (unsigned)(L->vtab - L->mw_tab - 2))      /* (the table of G_MOVEWORD ends where the vertex table begins: 8 entries, 7 in the 0.95 builds) */
                    return hle_decline(t, "G_MOVEWORD index outside the table");
                if (MUT(238, (off & 3) || off > (ii == 10 ? 0x1fc : 0x3c), 0))     /* a game's offsets are words within the group (segments 0 .. 0x3c, clip ratios, the light colours up to the last light) */
                    return hle_decline(t, "G_MOVEWORD offset outside what a game writes");
                st32u(t, (unsigned)(int16_t)hle_dm16(t, L->mw_tab + ii) + ((w0 >> 8) & 0xffff), w1);
                if (g_wide_k > 0 && ii == 12 && wide_forced == 2) {     /* gSPForceMatrix (N64_WIDE: squeezed once) */
                    struct f3dex_mtx mp;
                    f3dex_load_mtx(&mp, t->dmem, L->mvp, 0);
                    if (wide_force((struct f3d_mtx *)(void *)&mp, (int16_t)hle_dm16(t, L->viewport), (int16_t)hle_dm16(t, L->viewport + 2), (int16_t)hle_dm16(t, L->viewport + 8), (int16_t)hle_dm16(t, L->viewport + 10)))
                        f3dex_store_mtx(&mp, t->dmem, L->mvp);
                    wide_forced = 1;
                } else if (g_wide_k > 0 && ii == 0 && wide_forced != 2) {       /* gSPInsertMatrix */
                    struct f3dex_mtx mp;
                    f3dex_load_mtx(&mp, t->dmem, L->mvp, 0);
                    if (wide_insert((struct f3d_mtx *)(void *)&mp, (unsigned)((int16_t)hle_dm16(t, L->mw_tab) + (int)off - (int)L->mvp), w1))
                        f3dex_store_mtx(&mp, t->dmem, L->mvp);
                }
                break;
            }
            case K1_POPMTX: cmd_popmtx(&f); break;
            case K1_CULLDL: {                               /* culled when some clip-flag bit is set in all the vertices of the range */
                uint32_t acc = f.fx->reject_mask;
                unsigned guard = 0;
                if (b->rej) {                               /* the 1.x Rej builds: when the x of every vertex from w0's to w1's is the mark (the numbers times 10, F3DLP.Rej 8, are byte offsets) */
                    uint32_t rs = rej1_rec(b->rej), pa = (w0 * (rs / 2)) & 0xffff, pb = w1 * MUT(638, rs / 2, 10), p;
                    if (MUT(623, pa % rs || pb % rs || pb < pa || pb >= rs * rej1_nslots(b->rej), 0))
                        return hle_decline(t, "G_CULLDL range unusual");
                    for (p = pa; acc && p <= pb; p += rs)
                        if (hle_dm16(t, b->rej->vbuf + p) != MUT(624, REJ1_MARK_X, 0x7ffc))
                            acc = 0;
                } else if (b->culldl_off) {                        /* byte offsets into the vertex buffer, the last vertex excluded */
                    unsigned p = w0 & 0x3ff;
                    if (w1 <= p || (w1 - p) % 40 || w1 > 40 * 32)
                        return hle_decline(t, "G_CULLDL range unusual");
                    do { if (f.junk >> (p / 40) & 1) return hle_decline(t, "G_CULLDL over F3DLX vertices loaded with clipping off"); acc &= hle_dm16(t, L->vbuf + 0x24 + p); p += 40; } while (p != w1 && ++guard < 64);
                } else {
                    unsigned pa = hle_dm16(t, L->vtab + (w0 & 0xfff)), pb = hle_dm16(t, L->vtab + (w1 & 0xfff)), p = pa;
                    if (pb < pa || (pb - pa) % 40 || pb > L->vbuf + 0x28u * 31)
                        return hle_decline(t, "G_CULLDL range unusual");
                    for (;;) {
                        if (p >= L->vbuf && (f.junk >> ((p - L->vbuf) / 40) & 1))     /* (a record below the buffer is not a slot: its flags are what DMEM holds, for both) */
                            return hle_decline(t, "G_CULLDL over F3DLX vertices loaded with clipping off");
                        acc &= (uint32_t)(int32_t)(int16_t)hle_dm16(t, p + 0x24);
                        if (p == pb)
                            break;
                        p += 40;
                    }
                }
                if (acc != 0) {
                    int e;
                    if (hle_cmd(t, LATCH_K_CULLDL))
                        return HLE_DECLINE;
                    e = enddl(&f);
                    if (e > 0)
                        goto end;
                    if (e < 0)
                        return hle_decline(t, "display list address not 8-byte aligned");
                }
                break;
            }
            case K1_TRI1:
                if (b->l3brk) {
                    if (l3_line(&f, &c, w0, w1, op) != HLE_OK)
                        return HLE_DECLINE;
                    break;
                }
                if ((b->rej ? cmd_tri_rej1(&f, w0, w1, 0) : cmd_tri1(&f, w1)) != HLE_OK)
                    return HLE_DECLINE;
                break;
            default:
                return hle_decline(t, op < 0x40 ? "unsupported class-0 opcode" : "unsupported class-2 opcode");
            }
        }
        if (f.gp <= 0) {                                /* the window is used up (or a list change): the next 40 commands */
            if (f.k0 & 7)
                return hle_decline(t, "display list address not 8-byte aligned");
            if (f.exact || f.s2 || ((b->rej || MUT(652, b->l3brk, 0)) && t->switched))     /* (S2DEX's DMEM state is its own: the window is read as the microcode reads it, which also leaves the DMA registers where the microcode does; a task
                                                                   that loaded a 1.x Rej or L3DEX text: its window is over F3DEX 1.x vertex slots (L3DEX: the end of slot 31), which are live for the build the task started with) */
                hle_dma_read(t, L->window, MUT(631, f.k0, f.k0 + 8), 319);
            dma_note(&f, L->window, f.k0, 319);
            f.gp = 320;
            if (MUT(243, g_wide_k <= 0 && ring_hit(&f, f.k0, 320), 0))
                f.bad = "the display list is inside the RDP output ring";
        }
    }

end:
    if (w2_held) {                                      /* (N64_WIDE 2D) */
        w2_held = 0;
        emit8(&f, w2_hw0, w2_hw1);
    }
    wide2d_task_end(&f, w2e);
    if (!f.exact)
        sync_out(&f);
    /* the end of the task: the overlay 3 code is loaded and runs: SP_STATUS gets SIG2, BREAK (L3DEX: the same code in the text, no overlay) */
    if (!MUT(649, b->l3brk, 0))
        load_overlay(&f, 3);
    else if (!f.exact) {
        hle_mtc0(t, 0, f.dc0);
        hle_mtc0(t, 1, f.dc1);
    }
    hle_mtc0(t, 4, 0x4000);
    hle_break(t, b->l3brk ? b->l3brk : (hle_dm16(t, 0x26) & 0xfff) + 0x1c);          /* DMEM 0x26: the IMEM address of overlay 3 (the DMA table) = the window; its BREAK is at +0x18 */
    if (P.prof) { P.ns_task += now_ns() - tt0; P.tasks++; P.ncmds += f.ncmds; }
    prof_report();
    return HLE_OK;
}

const struct hle_family f3dex1_fam = { .name = "f3dex", .run = f3dex_run };

/* ---- the builds ---------------------------------------------------------------------------------------------------------------------------------------------------------------- */
/* Layouts other than f3dex_lay_std (f3dex_vtx_fx.c): Turok's F3DEX.NoN 1.00 has the class tables 4 bytes higher (the 0.95 places), the 0.95 builds also the vertex table 2 lower and the display-list
 * stack depth byte at 0x110 (0x110 .. 0x113 is the perspective word in the 1.2x builds) */
static const struct f3dex_layout l_lay_c4 = { .jt0 = 0xc4, .jt2 = 0x76, .half1 = 0x10c, .persp = 0x112, .geom = 0x114, .omh = 0x118, .oml = 0x11c, .texture = 0x120, .rdp_wp = 0x128, .lights = 0x12c,
    .mtx_sp = 0x134, .mtx_lim = 0x15c, .depth = 0x148, .fifo = 0x150, .segs = 0x160, .light = 0x1a0, .mm_tab = 0x270, .mw_tab = 0x30e, .vtab = 0x31e, .viewport = 0x380, .fog = 0x390,
    .retstack = 0x398, .mv = 0x3e0, .proj = 0x420, .mvp = 0x460, .vbuf = 0x4a0, .window = 0x9a0, .operand = 0xae0, .outbuf = 0xce0,
    .lim = 0x28, .tgbias = 0x38, .vsign = 0x50, .clip_k = 0x76, .planes = 0x98, .tg = 0xa2, .plane_masks = 0xb2 };
static const struct f3dex_layout l_lay_095 = { .jt0 = 0xc4, .jt2 = 0x76, .half1 = 0x10c, .persp = 0x112, .geom = 0x114, .omh = 0x118, .oml = 0x11c, .texture = 0x120, .rdp_wp = 0x128, .lights = 0x12c,
    .mtx_sp = 0x134, .mtx_lim = 0x15c, .depth = 0x110, .fifo = 0x150, .segs = 0x160, .light = 0x1a0, .mm_tab = 0x270, .mw_tab = 0x30e, .vtab = 0x31c, .viewport = 0x380, .fog = 0x390,
    .retstack = 0x398, .mv = 0x3e0, .proj = 0x420, .mvp = 0x460, .vbuf = 0x4a0, .window = 0x9a0, .operand = 0xae0, .outbuf = 0xce0,
    .lim = 0x28, .tgbias = 0x38, .vsign = 0x50, .clip_k = 0x76, .planes = 0x98, .tg = 0xa2, .plane_masks = 0xb2 };

/* .fx = { reject_mask, non, dlx, layout }; .pc in the order of F3DEX_PC_FIELDS:
 *          head   nop    mtx    movemem vtx   dl     loaduc branchz tri2  modvtx half2  half1  persp  quad   clrgeom setgeom enddl oml    omh    texture moveword popmtx culldl tri1
 * (read from each text's handler tables: docs/ucode-f3dex/dl.md section 3.6; load_key: the FNV-1a-64 of the text's first 0xf48 bytes, from the dumps) */
static const struct f3dex1_build l_b_121 = { .fx = { 0x7070, 0, 0, &f3dex_lay_std },                 /* F3DEX 1.21 */
    .pc = { 0x058, 0x09c, 0x554, 0x6d0, 0x3a8, 0x6e0, 0xf8c, 0x2f8, 0x1e4, 0x334, 0x350, 0x348, 0, 0, 0x320, 0x310, 0x2d8, 0x27c, 0x274, 0x250, 0x238, 0x204, 0x2b8, 0x1bc },
    .culldl_off = 0, .load_key = 0xe00c958ba9b578c0ull };
static const struct f3dex1_build l_b_non122 = { .fx = { 0x7030, 1, 0, &f3dex_lay_std },                 /* F3DEX.NoN 1.22 */
    .pc = { 0x058, 0x09c, 0x574, 0x6f0, 0x3a8, 0x700, 0xf8c, 0x2f8, 0x1e4, 0x334, 0x350, 0x348, 0, 0, 0x320, 0x310, 0x2d8, 0x27c, 0x274, 0x250, 0x238, 0x204, 0x2b8, 0x1bc },
    .culldl_off = 0, .load_key = 0x3e4037f1162004e8ull };
static const struct f3dex1_build l_b_123 = { .fx = { 0x7070, 0, 0, &f3dex_lay_std },                 /* F3DEX 1.23 */
    .pc = { 0x058, 0x09c, 0x54c, 0x6c8, 0x3a0, 0x6d8, 0xf8c, 0x2f0, 0x1dc, 0x32c, 0x348, 0x340, 0, 0, 0x318, 0x308, 0x2d0, 0x274, 0x26c, 0x248, 0x230, 0x1fc, 0x2b0, 0x1b4 },
    .culldl_off = 0, .load_key = 0x5e166557ca542f4cull };
static const struct f3dex1_build l_b_lx123 = { .fx = { 0x7070, 0, 1, &f3dex_lay_std },                 /* F3DLX 1.23 */
    .pc = { 0x058, 0x09c, 0x578, 0x6f4, 0x3b0, 0x704, 0xf80, 0x2e8, 0x1d4, 0x324, 0x340, 0x338, 0, 0, 0x310, 0x300, 0x2c8, 0x26c, 0x264, 0x240, 0x228, 0x1f4, 0x2a8, 0x1ac },
    .culldl_off = 0, .load_key = 0x6b7f51fed2105fb1ull };
static const struct f3dex1_build l_b_095 = { .fx = { 0x7070, 0, 0, &l_lay_095 },                 /* F3DEX 0.95 */
    .pc = { 0x058, 0x09c, 0x5dc, 0x758, 0x430, 0x768, 0, 0, 0x224, 0, 0x3d8, 0x3d0, 0x3c8, 0x244, 0x3b4, 0x3a4, 0x384, 0x32c, 0x324, 0x300, 0x2e8, 0x2b4, 0x368, 0x1fc },
    .culldl_off = 1, .load_key = 0xbd2eddb3d4739b35ull };
static const struct f3dex1_build l_b_lx095 = { .fx = { 0x7070, 0, 1, &l_lay_095 },                 /* F3DLX 0.95 (no dump: the pcs from dl.md section 3.6) */
    .pc = { 0x058, 0x09c, 0x608, 0x784, 0x440, 0x794, 0, 0, 0x21c, 0, 0x3d0, 0x3c8, 0x3c0, 0x23c, 0x3ac, 0x39c, 0x37c, 0x324, 0x31c, 0x2f8, 0x2e0, 0x2ac, 0x360, 0x1f4 },
    .culldl_off = 1, .load_key = 0 };
static const struct f3dex1_build l_b_lx121 = { .fx = { 0x7070, 0, 1, &f3dex_lay_std },                 /* F3DLX 1.21 */
    .pc = { 0x058, 0x09c, 0x580, 0x6fc, 0x3b8, 0x70c, 0xf80, 0x2f0, 0x1dc, 0x32c, 0x348, 0x340, 0, 0, 0x318, 0x308, 0x2d0, 0x274, 0x26c, 0x248, 0x230, 0x1fc, 0x2b0, 0x1b4 },
    .culldl_off = 0, .load_key = 0x7fbe76cb59dbef39ull };
static const struct f3dex1_build l_b_lxn121 = { .fx = { 0x7030, 1, 1, &f3dex_lay_std },                 /* F3DLX.NoN 1.21 */
    .pc = { 0x058, 0x09c, 0x5a0, 0x71c, 0x3b8, 0x72c, 0xf80, 0x2f0, 0x1dc, 0x32c, 0x348, 0x340, 0, 0, 0x318, 0x308, 0x2d0, 0x274, 0x26c, 0x248, 0x230, 0x1fc, 0x2b0, 0x1b4 },
    .culldl_off = 0, .load_key = 0x528d66df73e165c9ull };
static const struct f3dex1_build l_b_lxn123 = { .fx = { 0x7030, 1, 1, &f3dex_lay_std },                 /* F3DLX.NoN 1.23 */
    .pc = { 0x058, 0x09c, 0x598, 0x714, 0x3b0, 0x724, 0xf80, 0x2e8, 0x1d4, 0x324, 0x340, 0x338, 0, 0, 0x310, 0x300, 0x2c8, 0x26c, 0x264, 0x240, 0x228, 0x1f4, 0x2a8, 0x1ac },
    .culldl_off = 0, .load_key = 0x16cc2c957cb30d31ull };
static const struct f3dex1_build l_b_non100 = { .fx = { 0x7030, 1, 0, &l_lay_c4 },                 /* F3DEX.NoN 1.00 (Turok): 1.2x opcodes, no G_BRANCH_Z / G_LOAD_UCODE */
    .pc = { 0x058, 0x09c, 0x5bc, 0x738, 0x3f0, 0x748, 0, 0, 0x224, 0x37c, 0x398, 0x390, 0, 0, 0x368, 0x358, 0x338, 0x2dc, 0x2d4, 0x2b0, 0x298, 0x264, 0x318, 0x1fc },
    .culldl_off = 0, .load_key = 0x5db9ec31c25de879ull };

/* DMEM dead at the end of a task: scratch and leftovers (docs/ucode-f3dex.md section 8). CANDIDATES until the poison probe has established them for this family (ARMLET_DMEM_POISON); each
 * entry says what writes it. The window / operand / output buffer are only dead because the native code does not issue the microcode's DMA reads (F3DEX_EXACT=1 does). */
#define F1_DEAD_PADS_1 { 0x1c3, 0x1c4 }, { 0x1c7, 0x1c8 }, { 0x1e3, 0x1e4 }, { 0x1e7, 0x1e8 }, { 0x203, 0x204 }, { 0x207, 0x208 }, { 0x223, 0x224 }, { 0x227, 0x228 }, { 0x243, 0x244 }, { 0x247, 0x248 }, \
    { 0x263, 0x264 }, { 0x267, 0x268 }, { 0x283, 0x284 }, { 0x287, 0x288 },
#define F1_DEAD_PADS_2 { 0x2a3, 0x2a4 }, { 0x2a7, 0x2a8 },          /* (S2DEX 1.x's flags words: its list leaves these two out) */
#define F1_DEAD_PADS_3 { 0x2c3, 0x2c4 }, { 0x2c7, 0x2c8 }, { 0x2e3, 0x2e4 }, { 0x2e7, 0x2e8 },
#define F1_DEAD_MAIN \
    { 0x0b4, 0x0b6 },       /* the clipper's fan pivot */ \
    { 0x106, 0x108 },       /* the return address G_VTX and the clipper keep, the fan pointer */ \
    { 0x158, 0x15a },       /* the clipper's stale return address */ \
    { 0x9a0, 0xce0 },       /* the command window and the operand buffer */ \
    { 0xbe0, 0xc40 },       /* the triangle scratch (sorted vertex addresses, perspective-scaled s/t/w, texture scale inputs) */ \
    { 0xc40, 0xc70 },       /* the clipper's polygon lists */ \
    { 0xce0, 0xd90 },       /* the RDP output buffer and the triangle code's coefficient scratch beyond the command */ \
    { 0xd90, 0xde0 },       /* (not used by F3DEX 1.x: the first output buffer of the 1.x Rej builds, and its triangle scratch, which a task that loads the Rej text leaves there) */ \
    { 0xde0, 0xfc0 },       /* (the vertex clip flags of every slot follow: junk after an F3DLX G_VTX with clipping off, internal to a task otherwise) */       /* the clipper's new vertices, the matrix product scratch (0xde0..0xe1f), the light-recompute scratch (0xdf0..0xe2f) */ \
    /* the clip flags (+0x24, +0x26) of the 32 vertex slots */ \
    { 0x4c4, 0x4c8 }, \
    { 0x4ec, 0x4f0 }, \
    { 0x514, 0x518 }, \
    { 0x53c, 0x540 }, \
    { 0x564, 0x568 }, \
    { 0x58c, 0x590 }, \
    { 0x5b4, 0x5b8 }, \
    { 0x5dc, 0x5e0 }, \
    { 0x604, 0x608 }, \
    { 0x62c, 0x630 }, \
    { 0x654, 0x658 }, \
    { 0x67c, 0x680 }, \
    { 0x6a4, 0x6a8 }, \
    { 0x6cc, 0x6d0 }, \
    { 0x6f4, 0x6f8 }, \
    { 0x71c, 0x720 }, \
    { 0x744, 0x748 }, \
    { 0x76c, 0x770 }, \
    { 0x794, 0x798 }, \
    { 0x7bc, 0x7c0 }, \
    { 0x7e4, 0x7e8 }, \
    { 0x80c, 0x810 }, \
    { 0x834, 0x838 }, \
    { 0x85c, 0x860 }, \
    { 0x884, 0x888 }, \
    { 0x8ac, 0x8b0 }, \
    { 0x8d4, 0x8d8 }, \
    { 0x8fc, 0x900 }, \
    { 0x924, 0x928 }, \
    { 0x94c, 0x950 }, \
    { 0x974, 0x978 }, \
    { 0x99c, 0x9a0 },
/* the fourth byte of each transformed light direction (and its copy), records 0..9 (the shim of tools/equiv takes 64 ranges per ucode): a leftover of the vector registers the relight reads (mtx.md 4.2), never read */
#define F1_DEAD_RANGES F1_DEAD_MAIN F1_DEAD_PADS_1 F1_DEAD_PADS_2 F1_DEAD_PADS_3
static const struct hle_dead_range l_dead[] = { F1_DEAD_RANGES };


#define U(var, uid, nm, bld) HLE_UCODE(var) = { .id = (uid), .name = (nm), .fam = &f3dex1_fam, .fam_data = &(bld), .dead = l_dead, .n_dead = sizeof(l_dead) / sizeof(l_dead[0]), .ring_off = 0xfe8, .flags = HLE_F_XBUS_OK }
U(l_bk, 0x208a567e9aead5eaull, "F3DEX 1.21 (Banjo-Kazooie, Glover, Bomberman Hero, Quest 64)", l_b_121);
U(l_sf, 0xfd5a31ccf6d40b62ull, "F3DEX.NoN 1.22 (Star Fox 64, Quake, Wetrix)", l_b_non122);
U(l_ts_ex, 0x047252e810e35d56ull, "F3DEX 1.23 (Toy Story 2, Earthworm Jim 3D, Mystical Ninja, SpaceStation, Pokemon Puzzle League)", l_b_123);
U(l_ts_lx, 0x7502cfb7098eeffbull, "F3DLX 1.23 (Toy Story 2, A Bug's Life)", l_b_lx123);
U(l_mk_ex, 0x34dad67335a54cdaull, "F3DEX 0.95 (Mario Kart 64)", l_b_095);
U(l_mk_lx, 0x5f33f7c2be924de0ull, "F3DLX 0.95", l_b_lx095);
U(l_wo, 0x76c763bc18ad3ab3ull, "F3DLX 1.21 (Wipeout 64)", l_b_lx121);
U(l_cf, 0x0a7cc6c93363c663ull, "F3DLX.NoN 1.21 (Clay Fighter SC)", l_b_lxn121);
U(l_ig, 0xcc09096cb6a48e7bull, "F3DLX.NoN 1.23 (Iggy's Reckin' Balls, Penny Racers)", l_b_lxn123);
U(l_tu, 0x5063f108118bf62aull, "F3DEX.NoN 1.00 (Turok)", l_b_non100);

/* ---- L3DEX 1.21 / 1.23 (the line microcode; docs/native-f3dex.md section 10) --------------------------------------------------------------------------------------------------------------------------------- */
/* F3DEX 1.2x's commands and vertex code on a layout 0x20 lower from 0x340 up (the line code's state below), the display-list depth at 0x15a, no overlays (no lighting); the line commands (G_LINE3D at the
 * quad slot, the outlines of G_TRI1 / G_TRI2: their setup behind G_DL) run on the interpreter (l3_line). vbuf from the vertex table (0x31e: 0x480); the derivation has no instruction that names it. head: the
 * loop is in the text (0x14c: the DMA wait, then the window), not below it at 0x058 as in F3DEX 1.2x */
static const struct f3dex_layout l_lay_l3 = { .jt0 = 0xc0, .jt2 = 0x76, .half1 = 0x10c, .persp = 0x112, .geom = 0x114, .omh = 0x118, .oml = 0x11c, .texture = 0x120, .rdp_wp = 0x128, .lights = 0x12c,
    .mtx_sp = 0x134, .mtx_lim = 0x15c, .depth = 0x15a, .fifo = 0x150, .segs = 0x160, .light = 0x1a0, .mm_tab = 0x270, .mw_tab = 0x30e, .vtab = 0x31e, .viewport = 0x360, .fog = 0x370,
    .retstack = 0x378, .mv = 0x3c0, .proj = 0x400, .mvp = 0x440, .vbuf = MUT(645, 0x480, 0x4a0), .window = 0x980, .operand = 0xac0, .outbuf = 0xcc0,
    .lim = 0x28, .tgbias = 0x38, .vsign = 0x50, .clip_k = 0x76, .planes = 0x98, .tg = 0xa2, .plane_masks = 0xb2 };
static const struct f3dex1_build l_b_l3_121 = { .fx = { 0x7070, 0, 0, &l_lay_l3 },                 /* L3DEX 1.21 */
    .pc = { MUT(647, 0x14c, 0x058), 0x190, 0x750, 0x8cc, 0x5a8, 0x8dc, 0xf8c, 0x4c4, 0x344, 0x500, 0x51c, 0x514, 0, 0x31c, 0x4ec, 0x4dc, 0x4a4, 0x448, 0x440, 0x41c, 0x404, 0x3d0, 0x484, 0x388 },
    .culldl_off = 0, .load_key = 0x4be5600138eb6016ull, .l3brk = 0x1c4, .l3mvp = 0x884 };
static const struct f3dex1_build l_b_l3_123 = { .fx = { 0x7070, 0, 0, &l_lay_l3 },                 /* L3DEX 1.23 */
    .pc = { MUT(647, 0x14c, 0x058), 0x190, 0x748, 0x8c4, 0x5a0, 0x8d4, 0xf8c, 0x4bc, 0x33c, 0x4f8, 0x514, 0x50c, 0, 0x314, 0x4e4, 0x4d4, 0x49c, 0x440, 0x438, 0x414, 0x3fc, 0x3c8, 0x47c, 0x380 },
    .culldl_off = 0, .load_key = 0xc5d69ebf8a0ec42cull, .l3brk = 0x1c4, .l3mvp = 0x87c };
/* F1_DEAD_MAIN on this layout: the window, operand and output buffers and the scratch above them 0x20 lower, the clip flags of the slots from 0x480 */
static const struct hle_dead_range l_dead_l3[] = { { 0x0b4, 0x0b6 }, { 0x106, 0x108 }, { 0x158, 0x15a }, { 0x980, 0xcc0 }, { 0xcc0, 0xd70 }, { 0xdc0, 0xfc0 },
    { 0x4a4, 0x4a8 }, { 0x4cc, 0x4d0 }, { 0x4f4, 0x4f8 }, { 0x51c, 0x520 }, { 0x544, 0x548 }, { 0x56c, 0x570 }, { 0x594, 0x598 }, { 0x5bc, 0x5c0 }, { 0x5e4, 0x5e8 }, { 0x60c, 0x610 }, { 0x634, 0x638 }, { 0x65c, 0x660 }, { 0x684, 0x688 }, { 0x6ac, 0x6b0 }, { 0x6d4, 0x6d8 }, { 0x6fc, 0x700 }, { 0x724, 0x728 }, { 0x74c, 0x750 }, { 0x774, 0x778 }, { 0x79c, 0x7a0 }, { 0x7c4, 0x7c8 }, { 0x7ec, 0x7f0 }, { 0x814, 0x818 }, { 0x83c, 0x840 }, { 0x864, 0x868 }, { 0x88c, 0x890 }, { 0x8b4, 0x8b8 }, { 0x8dc, 0x8e0 }, { 0x904, 0x908 }, { 0x92c, 0x930 }, { 0x954, 0x958 }, { 0x97c, 0x980 },
    F1_DEAD_PADS_1 F1_DEAD_PADS_2 F1_DEAD_PADS_3 };
#define UL(var, uid, nm, bld) HLE_UCODE(var) = { .id = (uid), .name = (nm), .fam = &f3dex1_fam, .fam_data = &(bld), .dead = l_dead_l3, .n_dead = sizeof(l_dead_l3) / sizeof(l_dead_l3[0]), .ring_off = 0xfe8, .flags = HLE_F_XBUS_OK }
UL(l_l3_121, 0x3c7a64e0b92bd7f1ull, "L3DEX 1.21 (Wipeout 64, Hiryuu no Ken Twin; loaded by Body Harvest, Madden 64 .. 2002)", l_b_l3_121);
UL(l_l3_123, 0x79fbd1d6c8894655ull, "L3DEX 1.23 (Hamster Monogatari 64; loaded by Nintama Rantarou 64, Pro Mahjong Tsuwamono 64, SD Hiryuu no Ken Densetsu)", l_b_l3_123);

/* ---- the 1.x Rej builds (rej1_dmem.h; docs/ucode-rej.md section 11) ------------------------------------------------------------------------------------------------------------------------------------- */
/* .pc in the order of F3DEX_PC_FIELDS, from the handler tables (no G_PERSPNORM, no G_QUAD: opcode 0xb5 is the no-op) */
static const struct f3dex1_build l_b_lxrej123 = { .fx = { 0x7070, 0, 1, &rej1_lay_123 },                 /* F3DLX.Rej 1.23 */
    .pc = { 0x058, 0x09c, 0x6ec, 0x868, 0x3ac, 0x878, 0xf80, 0x2d8, 0xa70, 0x314, 0x33c, 0x334, 0, 0, 0x300, 0x2f0, 0x2b8, 0x248, 0x240, 0x21c, 0x204, 0x1d0, 0x284, 0x1c0 },
    .culldl_off = 0, .load_key = 0x80a5362e1b53a228ull, .rej = &rej1_123 };
/* dead at the end of a task: the return address G_VTX keeps, the command window and the operand buffer, the two output buffers (and the triangle code's scratch in them), the relight's scratch, the fourth bytes of
 * the transformed light directions */
static const struct hle_dead_range l_dead_rej1[] = { { 0x106, 0x108 }, { 0x940, 0xc80 }, { 0xc80, 0xf48 }, { 0xf70, 0xfc0 }, F1_DEAD_PADS_1 F1_DEAD_PADS_2 F1_DEAD_PADS_3 };
static const struct f3dex1_build l_b_lxrej121 = { .fx = { 0x7070, 0, 1, &rej1_lay_123 },                 /* F3DLX.Rej 1.21 */
    .pc = { 0x058, 0x09c, 0x6f4, 0x870, 0x3b4, 0x880, 0xf80, 0x2e0, 0xa78, 0x31c, 0x344, 0x33c, 0, 0, 0x308, 0x2f8, 0x2c0, 0x250, 0x248, 0x224, 0x20c, 0x1d8, 0x28c, 0x1c8 },
    .culldl_off = 0, .load_key = 0x578ac8cc405d9e81ull, .rej = &rej1_121 };
static const struct f3dex1_build l_b_lxrej123a = { .fx = { 0x7070, 0, 1, &rej1_lay_123 },                /* F3DLX.Rej 1.23, the earlier text (the 1.21 pcs) */
    .pc = { 0x058, 0x09c, 0x6f4, 0x870, 0x3b4, 0x880, 0xf80, 0x2e0, 0xa78, 0x31c, 0x344, 0x33c, 0, 0, 0x308, 0x2f8, 0x2c0, 0x250, 0x248, 0x224, 0x20c, 0x1d8, 0x28c, 0x1c8 },
    .culldl_off = 0, .load_key = 0xb066853d859b8470ull, .rej = &rej1_123a };
#define UR(var, uid, nm, bld) HLE_UCODE(var) = { .id = (uid), .name = (nm), .fam = &f3dex1_fam, .fam_data = &(bld), .dead = l_dead_rej1, .n_dead = sizeof(l_dead_rej1) / sizeof(l_dead_rej1[0]), .ring_off = 0xfe8, .flags = HLE_F_XBUS_OK }
UR(l_lxrej123, 0x4610a50be23b3d62ull, "F3DLX.Rej 1.23 (Bust-A-Move 2, Bust-A-Move '99, Puzzle Bobble 64, Mortal Kombat 4, Dezaemon 3D)", l_b_lxrej123);
UR(l_lxrej123a, 0x7b02bbdc4199a4baull, "F3DLX.Rej 1.23 (WCW vs. nWo World Tour, Virtual Pro Wrestling 64, Hiryuu no Ken Twin)", l_b_lxrej123a);
UR(l_lxrej121, 0x3c51d836d337efabull, "F3DLX.Rej 1.21 (Air Boarder 64, ISS 64, Mortal Kombat Mythologies, Fighters Destiny, SimCity 2000)", l_b_lxrej121);
/* F3DLP.Rej (docs/ucode-rej.md section 12): F3DLX.Rej with 16-byte records and the texture without perspective; the handlers below the vertex code 8 bytes (1.23: 0x10) lower than F3DLX.Rej 1.21's.
 * The ids are those of the task texts; the load keys are the ids the games that load them show (e736.., 3f45..) */
static const struct f3dex1_build l_b_lprej123 = { .fx = { 0x7070, 0, 1, &rej1_lay_123 },                 /* F3DLP.Rej 1.23 */
    .pc = { 0x058, 0x09c, 0x6a8, 0x824, 0x394, 0x834, 0xf80, 0x2c8, 0xa28, 0x304, 0x324, 0x31c, 0, 0, 0x2f0, 0x2e0, 0x2a8, 0x248, 0x240, 0x21c, 0x204, 0x1d0, 0x284, 0x1c0 },
    .culldl_off = 0, .load_key = 0x3f452a886ec5e6aeull, .rej = &rej1_lp123 };
static const struct f3dex1_build l_b_lprej121 = { .fx = { 0x7070, 0, 1, &rej1_lay_123 },                 /* F3DLP.Rej 1.21 */
    .pc = { 0x058, 0x09c, 0x6b0, 0x82c, 0x39c, 0x83c, 0xf80, 0x2d0, 0xa30, 0x30c, 0x32c, 0x324, 0, 0, 0x2f8, 0x2e8, 0x2b0, 0x250, 0x248, 0x224, 0x20c, 0x1d8, 0x28c, 0x1c8 },
    .culldl_off = 0, .load_key = 0xe736939ad4e44309ull, .rej = &rej1_lp121 };
UR(l_lprej123, 0xcaa044a03073af58ull, "F3DLP.Rej 1.23 (Quake II; loaded by All-Star Baseball 99, ISS '98, World Soccer France '98)", l_b_lprej123);
UR(l_lprej121, 0x9dac48512ee7d3e3ull, "F3DLP.Rej 1.21 (Ken Griffey Jr.'s Baseball, J.League Eleven Beat 1997; loaded by Bio F.R.E.A.K.S., Fighting Force 64, NFL QBC 98, Madden)", l_b_lprej121);

/* ---- S2DEX 1.06 / 1.07 (hle_s2dex1.h; docs/ucode-s2dex1.md) ------------------------------------------------------------------------------------------------------------------------------------------ */
static const struct f3dex_layout l_lay_s2d1 = { .half1 = 0xe0, .omh = 0xc8, .oml = 0xcc, .rdp_wp = 0xd4, .depth = 0xd0, .fifo = 0xfe8, .segs = 0xe8, .retstack = 0x128, .window = 0x3c0, .outbuf = 0x588 };
/* the pcs by S2D1_PC_FIELDS: nop half0 half1 half2 enddl omh oml moveword rendermode setom segcopy scissor sync copy seldl dl movemem bg1cyc rect sprite bgcopy loadtxtr loaduc ldtx_spr ldtx_rect (read from the jump tables in the data images) */
static const struct s2d1_build l_s2_106 = { .jt = 0x3aa, .bgc107 = 0,
    .pc = { 0x158, 0x000, 0x00c, 0x014, 0x038, 0x050, 0x054, 0x0b0, 0x0c8, 0x108, 0x114, 0x1f4, 0x220, 0x224, 0x184, 0x1b4, 0x1dc, 0x6e8, 0x6f4, 0x238, 0x968, 0xc84, 0xf6c, 0x258, 0x714 } };
static const struct s2d1_build l_s2_107 = { .jt = 0x3aa, .bgc107 = 1,
    .pc = { 0x158, 0x000, 0x00c, 0x014, 0x038, 0x050, 0x054, 0x0b0, 0x0c8, 0x108, 0x114, 0x1f4, 0x220, 0x224, 0x184, 0x1b4, 0x1dc, 0x6e8, 0x6f4, 0x238, 0x968, 0xcb0, 0xf6c, 0x258, 0x714 } };
static const struct f3dex1_build l_b_s2_106 = { .fx = { 0, 1, 0, &l_lay_s2d1 }, .pc = { [F1PC_head] = 0x158, [F1PC_loaduc] = 0xf6c }, .load_key = 0x3a88b2c21c8ec254ull, .s2 = &l_s2_106 };
static const struct f3dex1_build l_b_s2_107 = { .fx = { 0, 1, 0, &l_lay_s2d1 }, .pc = { [F1PC_head] = 0x158, [F1PC_loaduc] = 0xf6c }, .load_key = 0x9f01e13abd30c872ull, .s2 = &l_s2_107 };
/* dead at the end of a task: the display list window (the lean mode reads the list from RDRAM) and the RDP output buffer with its slack (the commands are assembled there; the flush DMAs them to the FIFO), and the F3DEX 1.x ranges: the tasks of
 * these builds load an F3DEX 1.x text (Yoshi's Story: F3DEX.NoN 1.22, Pokemon Puzzle League: F3DEX 1.23) and back, and what it leaves in its window, output buffer and scratch is not kept (the lean F3DEX 1.x path) */
static const struct hle_dead_range l_dead_s2d1[] = { { 0x3c0, 0x500 }, { 0x588, 0x960 }, F1_DEAD_MAIN F1_DEAD_PADS_1 F1_DEAD_PADS_3 };
#define S2U(var, uid, nm, bld) HLE_UCODE(var) = { .id = (uid), .name = (nm), .fam = &f3dex1_fam, .fam_data = &(bld), .dead = l_dead_s2d1, .n_dead = sizeof(l_dead_s2d1) / sizeof(l_dead_s2d1[0]), .ring_off = 0xfe8 }
S2U(l_s2_y, 0x5b327e0de25d12b9ull, "S2DEX 1.06 (Yoshi's Story)", l_b_s2_106);
S2U(l_s2_p, 0x190d04dfa000cd4bull, "S2DEX 1.07 / S2DEXD 1.07 (Bangaioh, Magical Tetris Challenge, Pokemon Puzzle League)", l_b_s2_107);

#endif
