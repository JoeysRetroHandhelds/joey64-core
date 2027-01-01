/*
 * arMLEt - probe.c: the probe (probe.h; docs/design.md, "The probe")
 *
 * First sight of an unknown graphics microcode (a pair of text id and data id): the record is derived from the text (derive.c, a few milliseconds). If the verdict is EXACT or NEAR the derived
 * build is tried, a few canned tasks per call, on the following graphics tasks: at the start of the game's own task the RSP state is saved, the OSTask is pointed at a canned display list
 * written to the tail of the RDP output ring, the build's front-end and the JIT each run the canned task from that state (in the sandbox: no RDP list reaches the video plugin, the RDRAM
 * writes are undone), the end states are compared, and then the state, the registers and the RDRAM are put back. The game's task runs on the JIT as it always did.
 *
 * Copyright (C) 2026 arMLEt contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "armlet.h"
#include "probe.h"

#ifdef ARMLET_NATIVE
#include "dbuild.h"
#include "f3dex_bld.h"
#include "f3d_bld.h"
#include "derive.h"
#include "gate.h"
#include "hle.h"
#include "hle_f3dex2_int.h"
#include "hle_internal.h"
#include "native/native.h"
#include "native/native_internal.h"
#include "probe_cases.h"
#include "ucache.h"
#include "ucode_known.h"
#include "ucode_live.h"
#include "validate.h"

#define PAIR_MAX 16
#define MAX_TASKS 128
#define KEPT_MATCHES 192        /* a kept build is sampled, at the slowest rate, until this many real tasks were equal over all sessions (the NEAR run's length) */
#define UNCLEAN_MAX 4           /* a kept build is validated again after this many sessions in a row that did not close the ROM (one of its tasks may have ended them) */

enum { PS_NEW, PS_PROBING, PS_DONE };

struct pair {
    uint64_t tid, did;
    int state, outcome, latched, from_cache, force, experiment;
    int loaded;                         /* a text that a G_LOAD_UCODE loads in the middle of a task (S2DEX in Kirby 64's and Ocarina of Time's): tid is its load key, and the canned tasks start with it */
    uint32_t ta, da, ds;                /* the text, the data image and its size in the game's RDRAM */
    struct dbuild *b;
    struct derive_result dr;
    unsigned next, total;
    uint8_t kind[MAX_TASKS], seed[MAX_TASKS];
    unsigned n_equal, n_tol, n_declined, n_mismatch, n_inconclusive;
    unsigned done_kind[PROBE_NCASES], need_kind[PROBE_NCASES];
    double derive_ms, probe_ms;
    int f1;                             /* an F3DEX 1.x build: its own encoding of the cases (probe_case_make_f1) with these opcodes */
    struct probe_f1ops f1ops;
    int f3;                             /* an F3D build: its own encoding of the cases (probe_case_make_f3) */
    struct probe_f3ops f3ops;
    int rec_equal;
    const char *first_diff, *incon_why;
    char note[200];
    char first_report[600];
    /* the latch policy (docs/design.md, "The background validator and the latch policy"): a pair whose probe passed has a candidate build (b, registered with its gate) */
    int pol;                            /* the policy runs for this pair */
    struct hle_gate gate;               /* what the build may run (read by the front-ends' loops) */
    _Atomic int lstate;                 /* LATCH_*: the emulation thread's view of ls.state */
    _Atomic unsigned interval;          /* a latched build: one in this many tasks is validated */
    _Atomic unsigned tasks;             /* graphics tasks of the pair since it became a candidate */
    unsigned tick;                      /* (emulation thread) the sampling count */
    struct latch_state ls;              /* under P.pl, on the validator thread */
    uint64_t t_cand;                    /* when it became a candidate (ns) */
    unsigned stored_strikes, prior_matches, prior_mismatches, prior_numeric;
    int near, open;
    int known;                          /* from ucode_known.c: proven before, never sampled */
    int kept;                           /* latched in an earlier session: not sampled any more once it has KEPT_MATCHES */
    unsigned unclean;
    int loose;                          /* the loose tier (docs/design.md, "The loose tier"): a NONE derivation admitted by the word bound; its cache entries are in the loose section */
    unsigned xreg;                      /* bit DERIVE_REG_* per code region with unexplained or missing words: the region gate (LIGHT: lit tasks never run natively; CLIP: clipped ones) */
    int deflt;                          /* (loose) the default-record arm: a NONE derivation outside the word bound, probed with the family's record as derived */
    int sig;                            /* did is the static data signature (data_sig), not the hash of the whole image: set once the record is known */
    uint64_t last_fd;                   /* the last whole-image hash that matched this pair (the signature is not recomputed for it) */
    int alike;                          /* a pair with nothing to run (NONE, unsupported, a cached failure): texts_alike compares lsig */
    uint64_t lsig;                      /* ... the signature of its live text (ucode_live.c) */
    uint64_t img;                       /* ... and the whole-image hash of its first task */
    unsigned n_alike;                   /* texts taken as this one */
};

static struct {
    int init;
    struct pair pairs[PAIR_MAX];
    unsigned step;                       /* canned tasks per offer */
    int trace, check, force_cache, force_self;
    uint32_t std_sig;
    char why[96];
    struct { uint32_t text, data, len; } note[4];          /* G_LOAD_UCODEs the front-end saw since the last offer (armlet_probe_note_load; a task loads S2DEX and its own text back) */
    unsigned n_note;
    struct latch_cfg lc;                                    /* GfxLatchPolicy */
    int room;                                               /* a netplay room: no trials and no kept verdicts, so that every device makes the same choices: a build is a registered or a known one, or its tasks stay on the JIT */
    int known;                                              /* ucode_known.c is used (not with ARMLET_KNOWN=0) */
    int validator;                                          /* the validator thread runs (the latch policy decides; else ARMLET_PROBE_LATCH latches a pass at once) */
    int latch_now, tol, ltrace;
    int loose, loose_force;                                 /* GfxProbe = loose; ARMLET_PROBE_LOOSE_FORCE (tests: every derived build is loose tier) */
    int deflt;                                              /* the default-record arm is on */
    unsigned force_xreg;                                    /* ARMLET_PROBE_LOOSE_FORCE=<regions> (tests): pretend these regions have unexplained words */
    unsigned loose_words, loose_levels;                     /* GfxProbeLooseWords, GfxProbeLooseShade */
    unsigned loaded_rr;                                     /* (round robin over the loaded candidates) */
} P;

static pthread_mutex_t l_pl = PTHREAD_MUTEX_INITIALIZER;   /* the pairs' latch_state (the validator thread's results; RomClosed) */
static void pol_result(void *owner, const struct val_result *r);

static inline uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* test builds (scripts/build.sh native --tools --hmut=N): deliberate errors in the derived record, which the probe must catch (docs/testing.md) */
#ifdef ARMLET_HLE_MUTATE
#define PMUT(n, ok, bad) (ARMLET_HLE_MUTATE == (n) ? (bad) : (ok))
#else
#define PMUT(n, ok, bad) (ok)
#endif

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define SWZ 0
#else
#define SWZ 3
#endif

static void rd_bytes(const struct armlet_ctx *c, uint32_t addr, uint8_t *out, size_t n)
{
    const uint8_t *r = (const uint8_t *)c->rsp.RDRAM;
    size_t i;
    for (i = 0; i < n; i++)
        out[i] = r[((addr + (uint32_t)i) & 0x7fffff) ^ SWZ];
}

void armlet_probe_init(struct armlet_ctx *c)
{
    const char *path = c->cfg.ucode_cache;
    const char *e;
    memset(&P, 0, sizeof(P));
    if (!c->cfg.probe)
        return;
    P.init = 1;
    P.step = (e = getenv("ARMLET_PROBE_STEP")) && *e ? (unsigned)atoi(e) : 4;       /* (0: derive only, no canned task: a test aid) */
    P.trace = (e = getenv("ARMLET_PROBE_TRACE")) && *e && *e != '0';
    P.check = (e = getenv("ARMLET_PROBE_CHECK")) && *e && *e != '0';
    P.force_cache = (e = getenv("ARMLET_PROBE_FORCE_CACHE")) && *e && *e != '0';       /* tests: the forced (registered) ucodes use the cache too */
    P.force_self = (e = getenv("ARMLET_PROBE_FORCE_SELF")) && *e && *e != '0';         /* tests: a forced (registered) ucode is derived with its own record among the references (its record as registered, EXACT) */
    if (!strcmp(path, "off"))
        path = "";
    P.lc = c->cfg.latch;
    P.latch_now = c->cfg.probe_latch;
    P.known = !((e = getenv("ARMLET_KNOWN")) && *e == '0');
    P.room = !P.latch_now && (e = getenv("N64_NETPLAY")) && *e;
    if (P.room)
        path = "";
    (void)ucache_open(path);
    P.tol = c->cfg.probe_tol;
    P.loose = c->cfg.probe_loose;
    P.loose_force = c->cfg.probe_loose_force;
    P.deflt = c->cfg.probe_default;
    if (P.loose_force && (e = getenv("ARMLET_PROBE_LOOSE_FORCE")) != NULL) {   /* "1", or a list of regions whose gate is to be tested: light, clip */
        if (strstr(e, "light"))
            P.force_xreg |= 1u << DERIVE_REG_LIGHT;
        if (strstr(e, "clip"))
            P.force_xreg |= 1u << DERIVE_REG_CLIP;
    }
    P.loose_words = c->cfg.probe_loose_words;
    P.loose_levels = c->cfg.probe_loose_shade;
    P.ltrace = (e = getenv("ARMLET_LATCH_TRACE")) && *e && *e != '0';
    if (!P.latch_now && !P.room)
        P.validator = armlet_valid_start(&P.lc, pol_result) == 0;
    armlet_log(M64MSG_INFO, "probe on: unknown graphics ucodes are derived and probed (cache %s%s%s%s%s)", ucache_path()[0] ? ucache_path() : "off",
               c->cfg.probe_latch ? ", latching a pass at once (ARMLET_PROBE_LATCH)" : P.validator ? ", latching after background validation" : P.room ? ", a netplay room: only the known ones" : ", no validator: nothing latches",
               c->cfg.probe_force ? ", also the registered ucodes" : "", c->cfg.probe_tol ? ", near-match tolerance" : "", P.loose ? ", the loose tier" : "");
    if (P.loose)
        armlet_log(M64MSG_INFO, "loose tier: a NONE derivation with at most %u unexplained + missing words is probed%s; a latched loose build's shade and vertex colours may differ by %u levels without a strike",
                   P.loose_words, P.deflt ? ", one beyond that with the family's record as derived (the default-record arm)" : "", P.loose_levels);
    if (P.validator)
        armlet_log(M64MSG_INFO, "latch policy: evidence %.1f, %u distinct (NEAR x %.2f, loose x %.2f, default record x %.2f), override x %.2f, NEAR run %u, repeat %.2f, %u strikes, sampling 1/%u .. 1/%u (halving every %u), %u capture slots", P.lc.evidence,
                   P.lc.distinct, P.lc.near_mul, P.lc.loose_mul, P.lc.default_mul, P.lc.override_mul, P.lc.near_run, P.lc.repeat_min, P.lc.strikes, P.lc.sample_first, P.lc.sample_last, P.lc.sample_decay, P.lc.queue);
}

static void store_pol(struct pair *p);

/* stores an entry; the validator thread writes the file */
static void store(const struct ucache_entry *e)
{
    (void)ucache_store(e);
    armlet_valid_kick();
}

void armlet_probe_reset(void)
{
    unsigned i;
    if (P.validator)
        armlet_valid_stop();                        /* first: nothing replays a build any more */
    P.validator = 0;
    for (i = 0; i < PAIR_MAX; i++) {
        struct pair *p = &P.pairs[i];
        if (p->pol) {
            p->open = 0;                            /* (a clean end) */
            if (atomic_load(&p->lstate) != LATCH_DEAD && !P.latch_now && (!p->force || P.force_cache))
                store_pol(p);                       /* (the evidence and the kinds validated this session) */
            armlet_log(M64MSG_INFO, "latch: ucode %016" PRIx64 " data %016" PRIx64 ": %s%s, %u tasks equal, %u different (%u numeric), evidence %.2f, %u distinct, %u strikes", p->tid, p->did,
                       p->ls.state == LATCH_LATCHED ? "latched" : p->ls.state == LATCH_DEAD ? "unlatched for good" : "candidate", p->loose ? " (loose)" : "", p->ls.matches, p->ls.mismatches, p->ls.numeric,
                       p->ls.evidence, p->ls.distinct, p->ls.strikes);
            latch_free(&p->ls);
        }
        if (p->latched && p->b)
            armlet_hle_unregister_dynamic(&p->b->uc);
        if (p->n_alike)
            armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 ": %u more texts taken as this one (the same live text), not derived", p->tid, p->n_alike);
        free(p->b);
    }
    memset(P.pairs, 0, sizeof(P.pairs));
    ucache_close();
}

/* ---- the static data signature (docs/design.md, "The probe and the ucode cache": the pair key) -------------------------------------------------------------------------------------
 * A game's ucode_data buffer may be a saved DMEM image that it rewrites every task (Twisted Edge: 1082 data hashes in 1082 tasks; Gauntlet Legends: 256 in 55 s): keyed by the hash of the
 * whole image no pair ever got its canned tasks. What the derivation reads of the data, and so what can change the record, is the jump table (the whole signed-opcode range) and the overlay
 * descriptors (F3DEX2), or the two handler tables (F3DEX 1.x, F3D): the signature hashes those bytes of the image, as the record of the text's first pair names them. */
static uint64_t fnv_bytes(uint64_t h, const uint8_t *p, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static uint64_t fnv_range(uint64_t h, const uint8_t *data, unsigned len, long lo, long n)
{
    if (lo < 0) {
        n += lo;
        lo = 0;
    }
    if (lo >= (long)len || n <= 0)
        return h;
    if (lo + n > (long)len)
        n = (long)len - lo;
    h = (h ^ (uint64_t)lo) * 0x100000001b3ull;
    return fnv_bytes(h, data + lo, (unsigned)n);
}

static uint64_t data_sig(const uint8_t *data, unsigned len, const struct derive_rec *rec, int fam)
{
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)(fam + 1) * 0x9e3779b97f4a7c15ull;
    if (fam == DERIVE_F3DEX2) {
        long jt = rec->lay[LY_JUMP_TABLE];
        h = fnv_range(h, data, len, jt - 0x100, 0x140);      /* opcodes -128 .. 0x1f: the table's own range (the F3DEX2 opcodes are 0xd7 .. 0xff and 0x00 .. 0x0f); the halfwords of 0x20 .. 0x7f lie over other DMEM state (Twisted Edge rewrites 0x422 .. 0x57f every task) */
        h = fnv_range(h, data, len, rec->lay[LY_DESC_LIGHT], 8);
        h = fnv_range(h, data, len, rec->lay[LY_DESC_CLIP], 8);
    } else if (fam == DERIVE_F3DEX1) {
        h = fnv_range(h, data, len, rec->lay[0], 2 * 0x40);  /* class-0 opcodes 0 .. 0x3f, class-2 0xaf .. 0xbf by op & 0x7f */
        h = fnv_range(h, data, len, rec->lay[1], 2 * 0x40);
    } else {
        h = fnv_range(h, data, len, rec->lay[DERIVE_NF3KNOB], 2 * 0x40);
        h = fnv_range(h, data, len, rec->lay[DERIVE_NF3KNOB + 1], 2 * 0x40);
    }
    return h ? h : 1;
}

/* The pair of a task's (text, data image): by the whole-image hash fd, or by the signature of the image under a pair of the text that has its record. The image is read when needed. */
static struct pair *task_pair(const struct armlet_ctx *c, uint64_t tid, uint64_t fd, uint32_t da, unsigned ds)
{
    static uint8_t img[0x1000];
    int have = 0;
    unsigned i;
    for (i = 0; i < PAIR_MAX; i++)
        if (P.pairs[i].state && !P.pairs[i].loaded && P.pairs[i].tid == tid && (P.pairs[i].did == fd || P.pairs[i].last_fd == fd))
            return &P.pairs[i];
    for (i = 0; i < PAIR_MAX; i++) {
        struct pair *p = &P.pairs[i];
        if (!p->state || p->loaded || p->tid != tid || !p->sig)
            continue;
        if (!have) {
            rd_bytes(c, da, img, ds > sizeof(img) ? sizeof(img) : ds);
            have = 1;
        }
        if (data_sig(img, ds > sizeof(img) ? sizeof(img) : ds, &p->dr.rec, p->dr.family) == p->did) {
            p->last_fd = fd;
            return p;
        }
    }
    return NULL;
}

/* ---- the pair table ---------------------------------------------------------------------------------------------------------------------------------------------------------- */
static struct pair *new_pair(uint64_t tid, uint64_t did)
{
    unsigned i;
    for (i = 0; i < PAIR_MAX; i++)
        if (!P.pairs[i].state) {
            memset(&P.pairs[i], 0, sizeof(P.pairs[i]));
            P.pairs[i].tid = tid;
            P.pairs[i].did = did;
            P.pairs[i].state = PS_NEW;
            P.pairs[i].rec_equal = -1;
            return &P.pairs[i];
        }
    return NULL;
}

int armlet_probe_summary(uint64_t text_id, struct probe_summary *o)
{
    unsigned i;
    for (i = 0; i < PAIR_MAX; i++) {
        const struct pair *p = &P.pairs[i];
        if (p->state && p->tid == text_id) {
            memset(o, 0, sizeof(*o));
            o->outcome = p->state == PS_DONE ? p->outcome : PROBE_OUT_PENDING;
            o->verdict = p->dr.verdict;
            o->family = p->dr.family;
            o->from_cache = p->from_cache;
            o->latched = p->latched;
            o->rec_equal_registered = p->rec_equal;
            o->first_diff = p->first_diff;
            o->n_tasks = p->total;
            o->n_equal = p->n_equal; o->n_tol = p->n_tol; o->n_declined = p->n_declined; o->n_mismatch = p->n_mismatch; o->n_inconclusive = p->n_inconclusive;
            o->tier = p->loose;
            o->default_rec = p->deflt;
            o->n_numeric = p->prior_numeric + p->ls.numeric;
            o->derive_ms = p->derive_ms;
            o->probe_ms = p->probe_ms;
            snprintf(o->note, sizeof(o->note), "%s", p->note);
            return 0;
        }
    }
    return -1;
}

/* ---- the schedule ------------------------------------------------------------------------------------------------------------------------------------------------------------ */
/* An F3DEX 1.x build's opcodes of the commands whose numbers differ between the builds: the class-2 opcode (0xaf .. 0xbf) whose cell of the build's handler table (in its data image) leads to the
 * record's pc; a record pc no opcode leads to leaves the command out of the cases (the front-end would decline it). The other commands have the GBI's numbers. */
static void f1_ops(struct armlet_ctx *c, struct pair *p)
{
    const struct f3dex1_build *b = (const struct f3dex1_build *)p->b->uc.fam_data;
    const struct f3dex_layout *L = f3dex_lay(&b->fx);
    static uint8_t data[0x1000];
    static const int which[6] = { F1PC_half1, F1PC_half2, F1PC_branchz, F1PC_modvtx, F1PC_persp, F1PC_quad };
    uint8_t *dst[6];
    unsigned k, op, n = p->ds < sizeof(data) ? p->ds : sizeof(data);
    memset(&p->f1ops, 0, sizeof(p->f1ops));
    dst[0] = &p->f1ops.half1; dst[1] = &p->f1ops.half2; dst[2] = &p->f1ops.branchz; dst[3] = &p->f1ops.modvtx; dst[4] = &p->f1ops.persp; dst[5] = &p->f1ops.quad;
    rd_bytes(c, p->da, data, n);
    for (k = 0; k < 6; k++) {
        unsigned pc = b->pc[which[k]];
        for (op = 0xaf; op <= 0xbf && pc; op++) {
            unsigned a = L->jt2 + 2 * (op & 0x7f);
            if (a + 2 <= n && ((data[a] << 8 | data[a + 1]) & 0xffc) == pc) {
                *dst[k] = (uint8_t)op;
                break;
            }
        }
    }
    p->f1ops.culldl_off = b->culldl_off;
    p->f1 = 1;
}

/* An F3D build's encodings: the class-2 opcodes (0xb0 .. 0xbf) whose cells of the build's table (in its data image) lead to the record's pcs of the commands whose numbers differ between the builds
 * (the RDPHALF commands, G_PERSPNORMALIZE, Wave Race's quad, GoldenEye's G_TRI4), and from the record the G_VTX encoding, the triangle index scale and the vertex slots */
static void f3_ops(struct armlet_ctx *c, struct pair *p)
{
    const struct f3d_build *b = (const struct f3d_build *)p->b->uc.fam_data;
    static uint8_t data[0x1000];
    static const int which[5] = { F3PC_half1, F3PC_half2, F3PC_persp, F3PC_quad, F3PC_tri4 };
    uint8_t *dst[5];
    unsigned k, op, n = p->ds < sizeof(data) ? p->ds : sizeof(data);
    memset(&p->f3ops, 0, sizeof(p->f3ops));
    dst[0] = &p->f3ops.half1; dst[1] = &p->f3ops.half2; dst[2] = &p->f3ops.persp; dst[3] = &p->f3ops.quad; dst[4] = &p->f3ops.tri4;
    rd_bytes(c, p->da, data, n);
    for (k = 0; k < 5; k++) {
        unsigned pc = b->pc[which[k]];
        for (op = 0xb0; op <= 0xbf && pc; op++) {
            unsigned a = b->lay->jt2 + 2 * (op - 0x80);
            if (a + 2 <= n && ((data[a] << 8 | data[a + 1]) & 0xfff) == pc) {
                *dst[k] = (uint8_t)op;
                break;
            }
        }
    }
    p->f3ops.vtx_wr = b->vtx_wr;
    p->f3ops.vptr_mul = b->vptr_mul == 8 ? 8 : 4;
    p->f3ops.nslots = (uint8_t)(f3d_nslots(b->lay) > 32 ? 32 : f3d_nslots(b->lay) < 4 ? 4 : f3d_nslots(b->lay));
    p->f3ops.flat = !b->tri_wr;
    p->f3 = 1;
}

static void schedule(struct pair *p, unsigned seeds)
{
    static const unsigned random_kinds[] = { PROBE_CLIP, PROBE_ZNEG, PROBE_TRI, PROBE_MIX, PROBE_WILD, PROBE_MISC, PROBE_LIT, PROBE_MTX };
    static const unsigned s2_kinds[] = { PROBE_S2RECT, PROBE_S2LDTX, PROBE_S2BG, PROBE_S2COPY, PROBE_S2MISC };
    const int s2 = p->b && p->b->uc.fam == &f3dex2_fam && p->b->uc.fam_data && ((const struct f3dex2_build *)p->b->uc.fam_data)->ext && ((const struct f3dex2_build *)p->b->uc.fam_data)->ext[0][1] < DERIVE_K_REJ;    /* a build with dialect commands (S2DEX 2.x; the Rej dialect has vertex and triangle code): its own cases; it has no vertex or triangle code */
    const unsigned *kinds = s2 ? s2_kinds : random_kinds, nk = s2 ? 5 : 8;
    unsigned k, s, n = 0;
    for (s = 0; s < (s2 ? 2 * seeds : seeds); s++)
        for (k = 0; k < nk; k++)
            if (n < MAX_TASKS) {
                p->kind[n] = (uint8_t)kinds[k];
                p->seed[n++] = (uint8_t)s;
            }
    for (s = 0; s < 2 && !s2; s++) {                           /* the targeted cases: the reject mask and G_BRANCH_Z (F3DEX 1.x: when the build has it; F3D has none), two variants each */
        p->kind[n] = PROBE_REJ; p->seed[n++] = (uint8_t)s;
        if (!p->f3 && (!p->f1 || p->f1ops.branchz)) {
            p->kind[n] = PROBE_BZ; p->seed[n++] = (uint8_t)s;
        }
    }
    p->total = n;
    memset(p->need_kind, 0, sizeof(p->need_kind));
    for (k = 0; k < n; k++)
        p->need_kind[p->kind[k]]++;
}

/* the near-match tolerance's DMEM part: the colour word of a vertex record (+0x10 .. +0x13 of the slot the table at lay.vtab names) may differ by 2 levels */
static int near_dmem_ok(const struct hle_ucode *u, const uint32_t *dmem, unsigned addr, unsigned na, unsigned nb, int lim)
{
    const struct f3dex2_build *b;
    unsigned i;
    int d = (int)na - (int)nb;
    if (u->fam != &f3dex2_fam || d > lim || d < -lim || !u->fam_data)
        return 0;
    b = (const struct f3dex2_build *)u->fam_data;
    if (!b->lay)
        return 0;
    for (i = 0; i < 32; i++) {
        unsigned a = (b->lay->vtab + 2 * i) & 0xfff;
        unsigned slot = ((const hle_u16a *)dmem)[(a ^ 2) >> 1] & 0xfff;
        if (addr - (slot + 0x10) < 4)
            return 1;
    }
    return 0;
}

#ifdef ARMLET_HLE_MUTATE
/* test builds: the colour of the first vertex slot in the native end state is changed by 1 (352: within the tolerance) or 3 (353: outside it) */
static void perturb_dmem(const struct hle_ucode *u, uint32_t *dmem)
{
    const struct f3dex2_build *b = (const struct f3dex2_build *)u->fam_data;
    unsigned slot = ((const hle_u16a *)dmem)[(b->lay->vtab ^ 2) >> 1] & 0xfff;
    ((uint8_t *)dmem)[(slot + 0x10) ^ 3] += ARMLET_HLE_MUTATE == 352 ? 1 : 3;
}
#endif

/* ---- one canned task -------------------------------------------------------------------------------------------------------------------------------------------------------- */
static PrspNativeSnap g_real, g_pb;

/* The canned task's RDRAM: an 8 MiB anonymous mapping of its own (pages that nobody writes cost nothing), into which the ucode's text, its overlays and its data segment are copied from the
 * game's RDRAM at the addresses the OSTask names; the ring, the matrix stack and the canned data go to addresses that do not collide with them. The game's RDRAM is read, never written. */
static uint32_t *g_priv;

static uint32_t *priv_rdram(void)
{
    if (!g_priv) {
        void *m = mmap(NULL, 0x800000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        g_priv = m == MAP_FAILED ? NULL : (uint32_t *)m;
    }
    return g_priv;
}

static void priv_put(uint32_t addr, const uint8_t *in, size_t n)
{
    uint8_t *r = (uint8_t *)g_priv;
    size_t i;
    for (i = 0; i < n; i++)
        r[((addr + (uint32_t)i) & 0x7fffff) ^ SWZ] = in[i];
}

/* returns HLE_PROBE_*; fills out. The state is as it was when this was called, whatever happens. */
static int run_canned(struct armlet_ctx *c, struct pair *p, unsigned kind, unsigned seed, struct hle_probe_out *out)
{
    static struct probe_case cs;
    static uint8_t buf[0x3000];
    static uint8_t *guard;                              /* ARMLET_PROBE_CHECK=1 (tests): a copy of the game's RDRAM, to show that a canned task does not change it */
    struct hle_probe_opts opts;
    uint32_t ta, da, ds, base, lo, hi, sp_pc;
    int st;

    memset(out, 0, sizeof(*out));
    if (!priv_rdram()) {
        out->status = HLE_PROBE_INCONCLUSIVE;
        out->why = "no memory for the canned tasks' RDRAM";
        return out->status;
    }
    prsp_native_save(&g_real);
    if (P.check) {
        if (!guard)
            guard = (uint8_t *)malloc(0x800000);
        if (guard)
            memcpy(guard, c->rsp.RDRAM, 0x800000);
    }
    if ((g_real.cr[11] & 1) && !(p->b->uc.flags & HLE_F_XBUS_OK)) {   /* (an XBUS build's canned tasks run in that state: its own start-up sets the bit; a fifo build's cannot) */
        out->status = HLE_PROBE_INCONCLUSIVE;
        out->why = "the RDP reads its lists from DMEM (XBUS)";
        return out->status;
    }
    if (g_real.sp_status_timeout != 0x7fff) {
        out->status = HLE_PROBE_INCONCLUSIVE;
        out->why = "the JIT's status poll time-out has dropped";
        return out->status;
    }
    ta = p->ta;
    da = p->da;
    ds = p->ds;
    /* the ring, the canned data and the matrix stack: three blocks at the top of RDRAM, clear of the text with its overlays (3 x 4 KiB) and of the data */
    lo = 0x7a0000;
    hi = 0x7c0000;
    base = 0x7d0000;
    if ((ta + 0x3000 > lo && ta < 0x7e0000) || (da + ds > lo && da < 0x7e0000)) {
        lo = 0x300000;
        hi = 0x320000;
        base = 0x330000;
        if ((ta + 0x3000 > lo && ta < 0x340000) || (da + ds > lo && da < 0x340000)) {
            out->status = HLE_PROBE_INCONCLUSIVE;
            out->why = "the ucode's text or data lies where the canned tasks' ring would be";
            return out->status;
        }
    }
    /* the ucode's text, its overlays behind it and its data, as the game's RDRAM has them now */
    rd_bytes(c, ta, buf, 0x3000);
    priv_put(ta, buf, 0x3000);
    rd_bytes(c, da, buf, ds);
    if (p->loaded)
        memset(buf, 0, 0x180);                          /* (DMEM below 0x180: zeros, as the derivation saw it) */
    priv_put(da, buf, ds);
    if (p->f3)
        probe_case_make_f3(&cs, kind, seed, base, &p->f3ops);
    else if (p->f1)
        probe_case_make_f1(&cs, kind, seed, base, &p->f1ops);
    else
        probe_case_make(&cs, kind, seed, base);
    priv_put(base, cs.mem, PROBE_MEM);

    memcpy(&g_pb, &g_real, sizeof(g_pb));
    g_pb.dmem[0xfe0 >> 2] = base + 0x1200;              /* OSTask.dram_stack: the matrix stack of G_MTX with push, behind the case's data */
    g_pb.dmem[0xfe4 >> 2] = 0x400;
    g_pb.dmem[0xfe8 >> 2] = lo;                         /* OSTask.output_buff, output_buff_size: the ring */
    g_pb.dmem[0xfec >> 2] = hi;
    g_pb.dmem[0xff0 >> 2] = base;                       /* OSTask.data_ptr, data_size */
    g_pb.dmem[0xff4 >> 2] = cs.dl_bytes;
    g_pb.dmem[0xff8 >> 2] = base + 0x1600;              /* the yield area (the canned tasks do not yield) */
    g_pb.dmem[0xfc4 >> 2] = 0;                          /* flags: no yield */
    g_pb.dmem[0xfd0 >> 2] = ta;                         /* OSTask.ucode, ucode_data, ucode_data_size: the game's task's own, or the loaded text with the data image its G_LOAD_UCODE named */
    g_pb.dmem[0xfd8 >> 2] = da;
    g_pb.dmem[0xfdc >> 2] = ds;
    g_pb.cr[4] &= ~3u;                                  /* SP_STATUS: not halted, not broken */
    g_pb.cr[2] = g_pb.cr[3] = 0xff8;                    /* the DMA length registers, as any earlier task leaves them (the lean front-end writes the ring without a DMA and leaves them as they are) */
    g_pb.pc = *c->rsp.SP_PC_REG & 0xfff;                /* the pc the task starts at (the front-end reads the JIT's pc field, the JIT SP_PC) */
    g_pb.has_delay_slot = 0;
    g_pb.branch_target = 0;
    g_pb.sp_status_timeout = 0x7fff;
    memset(g_pb.mfc0_count, 0, sizeof(g_pb.mfc0_count));
    memset(&opts, 0, sizeof(opts));
    opts.tol = c->cfg.probe_tol;
    opts.dmem_ok = c->cfg.probe_tol ? near_dmem_ok : NULL;       /* (the probe itself is as strict for a loose pair as for any other) */
#ifdef ARMLET_HLE_MUTATE
    if (ARMLET_HLE_MUTATE == 352 || ARMLET_HLE_MUTATE == 353)
        opts.perturb = perturb_dmem;
#endif

    sp_pc = *c->rsp.SP_PC_REG;
    armlet_wide_pause(1);                               /* (N64_WIDE: the JIT does not widen) */
    st = armlet_hle_probe_pair(&p->b->uc, &g_pb, &opts, lo, hi, base + 0x1200, base + 0x1600, g_priv, out);
    armlet_wide_pause(0);
    prsp_native_load(&g_real);                          /* the state, the registers, MI_INTR and the status poll bookkeeping as they were; the JIT drops what no longer matches IMEM */
    prsp_native_resync();
    *c->rsp.SP_PC_REG = sp_pc;
    if (P.check && guard && memcmp(guard, c->rsp.RDRAM, 0x800000))
        armlet_log(M64MSG_ERROR, "probe: a canned task changed the game's RDRAM");
    if (P.trace) {                                      /* (development: the restore must give back every byte) */
        static PrspNativeSnap chk;
        prsp_native_save(&chk);
        if (memcmp(chk.dmem, g_real.dmem, sizeof(chk.dmem)) || memcmp(chk.imem, g_real.imem, sizeof(chk.imem)) || memcmp(chk.cr, g_real.cr, sizeof(chk.cr)) || chk.irq != g_real.irq)
            armlet_log(M64MSG_ERROR, "probe: the state after a canned task differs from the one before it");
    }
    /* (what the canned task wrote to the private RDRAM was undone by the sandbox; the next task rewrites the text, data and case it needs) */
    return st;
}

static void finish(struct armlet_ctx *c, struct pair *p);

static void probe_steps(struct armlet_ctx *c, struct pair *p, unsigned max)
{
    unsigned n;
    uint64_t t0 = now_ns();
    if (!p->b)
        return;
    for (n = 0; n < max && p->next < p->total; n++) {
        struct hle_probe_out o;
        unsigned i = p->next++, kind = p->kind[i];
        int st = run_canned(c, p, kind, p->seed[i], &o);
        switch (st) {
        case HLE_PROBE_EQUAL:
            p->n_equal++;
            p->done_kind[kind]++;
            break;
        case HLE_PROBE_TOLERANT:
            p->n_tol++;
            p->done_kind[kind]++;
            break;
        case HLE_PROBE_DECLINED:
            if (o.why && strstr(o.why, "status poll timeout has dropped")) {
                p->n_inconclusive++;
                p->incon_why = o.why;
            }
            else {
                p->n_declined++;
                if (P.trace)
                    armlet_log(M64MSG_INFO, "probe: %016" PRIx64 " %s/%u declined: %s", p->tid, probe_case_names[kind], p->seed[i], o.why ? o.why : "?");
            }
            break;
        case HLE_PROBE_MISMATCH:
            p->n_mismatch++;
            if (!p->first_report[0])
                snprintf(p->first_report, sizeof(p->first_report), "%s/%u:\n%.480s", probe_case_names[kind], p->seed[i], o.report);
            break;
        default:
            p->n_inconclusive++;
            p->incon_why = o.why;
            break;
        }
        if (P.trace && st == HLE_PROBE_MISMATCH)
            armlet_log(M64MSG_INFO, "probe: %016" PRIx64 " %s/%u:\n%.700s", p->tid, probe_case_names[kind], p->seed[i], o.report);
        if (P.trace)
            armlet_log(M64MSG_INFO, "probe: %016" PRIx64 " %s/%u -> %s (native %.0f us, JIT %.0f us, %" PRIu64 " stream bytes)", p->tid, probe_case_names[kind], p->seed[i],
                       st == HLE_PROBE_EQUAL ? "equal" : st == HLE_PROBE_TOLERANT ? "equal within the tolerance" : st == HLE_PROBE_DECLINED ? "declined" : st == HLE_PROBE_MISMATCH ? "DIFFERS" : "inconclusive",
                       o.native_us, o.jit_us, o.stream_len);
    }
    p->probe_ms += (double)(now_ns() - t0) / 1e6;
    if (p->next >= p->total)
        finish(c, p);
}

static int no_lit_build(const struct pair *p)
{
    const struct f3dex2_build *b;
    if (!p->b || p->b->uc.fam != &f3dex2_fam || !p->b->uc.fam_data)
        return 0;
    b = (const struct f3dex2_build *)p->b->uc.fam_data;
    return b->lay && b->lay->no_lit && !b->lay->lit_vtx;
}

/* the pass rule (docs/design.md, "The probe"): no task differs; most of the conclusive ones completed natively; every case kind completed at least once; the two targeted cases completed in every variant */
static int evaluate(struct pair *p, char *why, size_t whysz)
{
    unsigned conclusive = p->n_equal + p->n_tol + p->n_declined + p->n_mismatch, done = p->n_equal + p->n_tol, k;
    if (p->n_mismatch) {
        snprintf(why, whysz, "%u of the canned tasks differ from the JIT", p->n_mismatch);
        return PROBE_OUT_FAIL;
    }
    if (conclusive * 10 < p->total * 6) {
        snprintf(why, whysz, "only %u of %u canned tasks were conclusive (%s)", conclusive, p->total, p->incon_why ? p->incon_why : "the JIT or the ring did not allow the rest");
        return PROBE_OUT_INCONCLUSIVE;
    }
    if (done * 4 < conclusive * 3) {
        snprintf(why, whysz, "the build declined %u of %u canned tasks", p->n_declined, conclusive);
        return PROBE_OUT_FAIL;
    }
    for (k = 0; k < PROBE_NCASES; k++) {
        unsigned need = (k == PROBE_REJ || k == PROBE_BZ) ? p->need_kind[k] : 1;
        if (k == PROBE_LIT && no_lit_build(p))      /* (a build whose lighting is not modelled declines every lit vertex command: F3DEX.Rej 2.06 and what derives from it) */
            continue;
        if (p->need_kind[k] && p->done_kind[k] < need) {
            snprintf(why, whysz, "no canned task of the case \"%s\" completed natively", probe_case_names[k]);
            return PROBE_OUT_FAIL;
        }
    }
    snprintf(why, whysz, "%u canned tasks equal%s", done, p->n_tol ? " (some within the tolerance)" : "");
    return p->n_tol ? PROBE_OUT_PASS_TOL : PROBE_OUT_PASS;
}

/* tier: the section the entry goes to (UC_TIER_*; a loose pair's entries, and the "not admissible" mark of a NONE text in loose mode, go to the loose one) */
static void store_entry(struct pair *p, int probe_result, unsigned tier)
{
    struct ucache_entry e;
    memset(&e, 0, sizeof(e));
    e.text_id = p->tid;
    e.data_id = p->did;
    e.tier = (uint8_t)tier;
    e.verdict = (uint8_t)p->dr.verdict;
    e.family = (uint8_t)p->dr.family;
    e.probe = (uint8_t)probe_result;
    e.primary = (uint16_t)p->dr.primary;
    e.n_equal = (uint16_t)p->n_equal; e.n_tol = (uint16_t)p->n_tol; e.n_declined = (uint16_t)p->n_declined; e.n_mismatch = (uint16_t)p->n_mismatch; e.n_inconclusive = (uint16_t)p->n_inconclusive;
    e.n_x = (uint16_t)(p->dr.n_x > 0xffff ? 0xffff : p->dr.n_x);
    e.xreg = (uint8_t)p->xreg;
    e.uflags = p->deflt ? UC_FL_DEFAULT : 0;
    ucache_from_rec(&e, &p->dr.rec);
    store(&e);
}

/* the code regions with unexplained or missing words, as bits (after a derivation) */
static unsigned xreg_of(const struct derive_result *dr)
{
    unsigned m = 0, r;
    for (r = 0; r < DERIVE_NREG; r++)
        if (dr->n_x_reg[r] || dr->n_xr_reg[r])
            m |= 1u << r;
    return m;
}

/* ---- the latch policy (docs/design.md, "The background validator and the latch policy") ------------------------------------------------------------------------------------------ */
/* the pair's cache entry with its latch state (the record, the verdict and the probe's counts as first_sight / finish stored them). Under l_pl or with the validator stopped. */
static void store_pol(struct pair *p)
{
    struct ucache_entry e;
    unsigned k;
    memset(&e, 0, sizeof(e));
    e.text_id = p->tid;
    e.data_id = p->did;
    e.tier = (uint8_t)p->loose;
    e.verdict = (uint8_t)p->dr.verdict;
    e.family = (uint8_t)p->dr.family;
    e.probe = (uint8_t)(p->outcome == PROBE_OUT_PASS_TOL ? UC_PROBE_PASS_TOL : UC_PROBE_PASS);
    e.primary = (uint16_t)p->dr.primary;
    e.n_equal = (uint16_t)p->n_equal; e.n_tol = (uint16_t)p->n_tol; e.n_declined = (uint16_t)p->n_declined; e.n_mismatch = (uint16_t)p->n_mismatch; e.n_inconclusive = (uint16_t)p->n_inconclusive;
    e.n_x = (uint16_t)(p->dr.n_x > 0xffff ? 0xffff : p->dr.n_x);
    e.xreg = (uint8_t)p->xreg;
    e.uflags = p->deflt ? UC_FL_DEFAULT : 0;
    ucache_from_rec(&e, &p->dr.rec);
    e.latch = (uint8_t)(p->ls.state == LATCH_LATCHED ? UC_LATCH_LATCHED : p->ls.state == LATCH_DEAD ? UC_LATCH_DEAD : UC_LATCH_NONE);
    e.strikes = (uint8_t)(p->ls.strikes > 255 ? 255 : p->ls.strikes);
    e.near = (uint8_t)p->near;
    e.open = (uint8_t)p->open;
    e.unclean = (uint8_t)(p->open ? p->unclean : 0);
    e.matches = p->prior_matches + p->ls.matches;
    e.mismatches = p->prior_mismatches + p->ls.mismatches;
    e.numeric = p->prior_numeric + p->ls.numeric;
    e.evidence_milli = (uint32_t)(p->ls.evidence * 1000.0);
    e.distinct = p->ls.distinct;
    for (k = 0; k < LATCH_KWORDS && k < 5; k++)
        e.kinds[k] = p->ls.kinds[k];
    if (p->known && !p->stored_strikes && !p->ls.strikes)
        return;                                     /* (nothing to add to what is known: new command kinds are validated again in the next session) */
    if ((!p->force || P.force_cache) && !p->experiment)
        store(&e);
}

static void gate_publish(struct pair *p)
{
    unsigned k;
    for (k = 0; k < LATCH_KWORDS; k++)
        atomic_store_explicit(&p->gate.kinds[k], p->ls.kinds[k], memory_order_relaxed);
    atomic_store_explicit(&p->interval, p->known || (p->kept && p->prior_matches + p->ls.matches >= KEPT_MATCHES) ? UINT_MAX : p->kept ? P.lc.sample_last : latch_sample_interval(&p->ls, &P.lc), memory_order_relaxed);
    atomic_store_explicit(&p->gate.dead, p->ls.state == LATCH_DEAD, memory_order_release);
    atomic_store_explicit(&p->gate.latched, p->ls.state == LATCH_LATCHED, memory_order_release);
    atomic_store_explicit(&p->lstate, p->ls.state, memory_order_release);
}

/* A pair's probe passed (or the cache says it did): its build becomes a candidate, or stays latched from an earlier session (ce, with its validated kinds), or is never tried
 * again (unlatched for good). Registers the build: its gate keeps it from running until it latches. */
static void pol_start(struct pair *p, const struct ucache_entry *ce)
{
    unsigned k;
    if (!p->b || p->pol)
        return;
    p->near = p->dr.verdict == DERIVE_NEAR || p->outcome == PROBE_OUT_PASS_TOL || (ce && ce->near);
    if (ce && ce->open && ce->strikes && ce->latch == UC_LATCH_NONE && !P.latch_now) {
        /* the last session that used it ended without RomClosed / PluginShutdown while it was suspended: it may have caused that (a crash); unlatched for good */
        struct ucache_entry d = *ce;
        d.latch = UC_LATCH_DEAD;
        d.open = 0;
        if (!p->force || P.force_cache)
            store(&d);
        snprintf(p->note, sizeof(p->note), "unlatched for good: suspended when an earlier session ended uncleanly");
        armlet_log(M64MSG_WARNING, "latch: ucode %016" PRIx64 " data %016" PRIx64 ": suspended when the last session ended without closing the ROM; unlatched for good", p->tid, p->did);
        return;
    }
    if (ce && ce->latch == UC_LATCH_DEAD) {
        snprintf(p->note, sizeof(p->note), "cached: unlatched for good after %u different tasks", ce->mismatches);
        armlet_log(M64MSG_INFO, "latch: ucode %016" PRIx64 " data %016" PRIx64 ": unlatched for good in an earlier session (%u strikes); not tried again", p->tid, p->did, ce->strikes);
        return;
    }
    if (!P.latch_now && !P.validator && !p->known)
        return;
    if (latch_init(&p->ls, &P.lc, p->near, p->loose, ce ? ce->strikes : 0))
        return;
    p->stored_strikes = ce ? ce->strikes : 0;
    p->prior_matches = ce ? ce->matches : 0;
    p->prior_mismatches = ce ? ce->mismatches : 0;
    p->prior_numeric = ce ? ce->numeric : 0;
    p->ls.deflt = p->deflt;
    if (p->loose) {
        /* the region gate (docs/design.md, "The loose tier"): a kind whose code the derivation could not explain never runs natively (its tasks decline at the gate and go to the JIT, which
         * also validates them); the vertex, triangle and other regions have no kind of their own, there the graded validator is the only safety */
        unsigned x = p->xreg | P.force_xreg;
        if (x & 1u << DERIVE_REG_LIGHT)
            latch_never(&p->ls, LATCH_K_LIT);
        if (x & 1u << DERIVE_REG_CLIP) {
            latch_never(&p->ls, LATCH_K_CLIP);
            latch_never(&p->ls, LATCH_K_NEARCLIP);
        }
        if (x)
            armlet_log(M64MSG_INFO, "latch: ucode %016" PRIx64 " data %016" PRIx64 ": unexplained words in the%s%s%s%s%s%s region%s; %s", p->tid, p->did,
                       x & 1u << DERIVE_REG_INIT ? " init" : "", x & 1u << DERIVE_REG_VTX ? " vertex" : "", x & 1u << DERIVE_REG_TRI ? " triangle" : "", x & 1u << DERIVE_REG_CLIP ? " clip" : "",
                       x & 1u << DERIVE_REG_LIGHT ? " light" : "", x & 1u << DERIVE_REG_OTHER ? " other" : "", (x & (x - 1)) ? "s" : "",
                       x & (1u << DERIVE_REG_LIGHT | 1u << DERIVE_REG_CLIP) ? "the tasks of those kinds stay on the JIT" : "no kind gate covers them");
    }
    p->b->uc.gate = &p->gate;
    if (P.latch_now) {                              /* ARMLET_PROBE_LATCH=1 (tests): latched at once, every command kind, never sampled */
        p->ls.state = LATCH_LATCHED;
        atomic_store(&p->gate.open, 1);
    } else if (ce && ce->latch == UC_LATCH_LATCHED && p->loose && ce->open) {
        /* a loose build that was latched when the last session ended without closing the ROM (a crash it may have caused, or a killed run: the two cannot be told apart): a candidate again,
         * it has to earn its evidence once more rather than run at once */
        armlet_log(M64MSG_WARNING, "latch: ucode %016" PRIx64 " data %016" PRIx64 ": a loose build latched when the last session ended uncleanly; validating it again before it runs", p->tid, p->did);
    } else if (ce && ce->latch == UC_LATCH_LATCHED && ce->open && ce->unclean + 1 >= UNCLEAN_MAX) {
        armlet_log(M64MSG_WARNING, "latch: ucode %016" PRIx64 " data %016" PRIx64 ": the last %u sessions with this build ended without closing the ROM; validating it again before it runs", p->tid, p->did, ce->unclean + 1u);
        p->prior_matches = 0;
    } else if (ce && ce->latch == UC_LATCH_LATCHED) {
        p->kept = !p->known;
        p->unclean = ce->open ? ce->unclean + 1u : 0;
        p->ls.state = LATCH_LATCHED;                /* (latched in an earlier session: native at once, under the gate and the sampling, which starts again at its first rate) */
        p->ls.evidence = ce->evidence_milli / 1000.0;
        p->ls.distinct = ce->distinct;
        p->ls.post = ce->matches < P.lc.resume ? ce->matches : P.lc.resume;     /* (the matches of the earlier sessions count towards the sampling decay, up to `resume`) */
        for (k = 0; k < LATCH_KWORDS && k < 5; k++)
            p->ls.kinds[k] = ce->kinds[k];
    }
    p->open = 1;                                    /* the session marker: cleared by the store at RomClosed */
    if (!P.latch_now)
        store_pol(p);
    if (armlet_hle_register_dynamic(&p->b->uc)) {
        latch_free(&p->ls);
        p->b->uc.gate = NULL;
        return;
    }
    p->latched = 1;                                 /* (registered) */
    p->pol = 1;
    p->t_cand = now_ns();
    gate_publish(p);
    {   /* (its dead DMEM ranges, in the form of tools/equiv's EXTRA_MASKS: a test of a game with a derived build needs them on both sides) */
        char m[600];
        size_t n = 0;
        for (k = 0; k < p->b->uc.n_dead && n + 24 < sizeof(m); k++)
            n += (size_t)snprintf(m + n, sizeof(m) - n, "%s%x-%x", k ? "," : "", p->b->uc.dead[k].lo, p->b->uc.dead[k].hi);
        m[n] = 0;
        armlet_log(M64MSG_INFO, "latch: masks %016" PRIx64 ":%s", p->b->uc.id, m);
    }
    armlet_log(M64MSG_INFO, "latch: ucode %016" PRIx64 " data %016" PRIx64 " \"%s\": %s%s", p->tid, p->did, p->b->name,
               P.latch_now ? "latched at once (ARMLET_PROBE_LATCH)" : p->known ? "known: native under the gate" : p->ls.state == LATCH_LATCHED ? "latched in an earlier session: native under the gate, sampled" :
               p->near ? "a NEAR candidate: validating real tasks" : "a candidate: validating real tasks", p->deflt ? " (loose tier, default record)" : p->loose ? " (loose tier)" : "");
}

/* the validator's outcome for a pair (validator thread) */
static void pol_result(void *owner, const struct val_result *r)
{
    struct pair *p = (struct pair *)owner;
    int ev = LATCH_EV_NONE;
    pthread_mutex_lock(&l_pl);
    if (!p->pol || p->ls.state == LATCH_DEAD) {
        pthread_mutex_unlock(&l_pl);
        return;
    }
    if (P.ltrace)
        armlet_log(M64MSG_INFO, "latch: %016" PRIx64 " %s fp %016" PRIx64 " (%.0f us)%s%s%s", p->tid,
                   r->outcome == VAL_MATCH ? (r->tol ? "equal (tolerance)" : "equal") : r->outcome == VAL_MISMATCH ? "DIFFERS" : r->outcome == VAL_DECLINED ? "declined" : r->outcome == VAL_INCONCLUSIVE ? "inconclusive" : "without the build",
                   r->fp, r->replay_us, r->why ? ": " : "", r->why ? r->why : "", r->outcome == VAL_MISMATCH && r->report ? r->report : "");
    if (r->outcome == VAL_MATCH) {
        ev = latch_match(&p->ls, &P.lc, r->fp, r->hist);
        if (ev == LATCH_EV_LATCH)
            armlet_log(M64MSG_INFO, "latch: ucode %016" PRIx64 " data %016" PRIx64 " LATCHED after %u equal tasks (evidence %.2f, %u distinct) in %.2f s, %u graphics tasks of the pair", p->tid, p->did,
                       p->ls.matches, p->ls.evidence, p->ls.distinct, (double)(now_ns() - p->t_cand) / 1e9, atomic_load(&p->tasks));
    } else if (r->outcome == VAL_MISMATCH) {
        ev = latch_mismatch(&p->ls, &P.lc, r->grade);
        if (ev == LATCH_EV_NONE && r->grade == LATCH_G_NUMERIC)
            armlet_log(M64MSG_INFO, "latch: ucode %016" PRIx64 " data %016" PRIx64 ": a real task differs within the loose tolerance (%u so far): kept\n%.700s", p->tid, p->did,
                       p->prior_numeric + p->ls.numeric, P.ltrace && r->report ? r->report : "");
        else
            armlet_log(M64MSG_WARNING, "latch: ucode %016" PRIx64 " data %016" PRIx64 ": a real task differs%s (strike %u): %s\n%.700s", p->tid, p->did,
                       r->grade == LATCH_G_HARD ? " (a hard failure: the task ended otherwise)" : "", p->ls.strikes,
                       ev == LATCH_EV_DEAD ? "UNLATCHED for good" : "suspended, validating again", r->report ? r->report : "");
    } else if (r->outcome == VAL_IRRELEVANT && p->ls.state == LATCH_LATCHED) {
        p->ls.post++;                               /* (a loaded build's sampling decays on the tasks that did not load it too) */
    }
    if (ev != LATCH_EV_DEAD && ev != LATCH_EV_LATCH && ev != LATCH_EV_NONE)
        p->known = p->kept = 0;                     /* (suspended: it has to earn its place again, and is sampled then) */
    gate_publish(p);
    if (ev != LATCH_EV_NONE || (r->outcome == VAL_MATCH && p->ls.state == LATCH_LATCHED && !(p->ls.matches % 32)))
        store_pol(p);
    pthread_mutex_unlock(&l_pl);
}

static int near_dmem_ok(const struct hle_ucode *u, const uint32_t *dmem, unsigned addr, unsigned na, unsigned nb, int lim);

/* arms a capture of the next JIT run for pair p (cand); run: the build the task starts with */
static int pol_arm(struct pair *p, const struct hle_ucode *run)
{
    struct val_target t;
    memset(&t, 0, sizeof(t));
    t.owner = p;
    t.cand = &p->b->uc;
    t.run = run;
    t.tol = P.tol && p->near;
    t.loose_levels = p->loose ? (int)P.loose_levels : 0;
    t.dmem_ok = near_dmem_ok;
    return armlet_valid_arm(&t);                    /* (-1: no free slot, counted) */
}

static void finish(struct armlet_ctx *c, struct pair *p)
{
    char why[200];
    int out = evaluate(p, why, sizeof(why)), pr;
    p->state = PS_DONE;
    p->outcome = out;
    snprintf(p->note, sizeof(p->note), "%s", why);
    armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": %u canned tasks: %u equal, %u within the tolerance, %u declined, %u differ, %u inconclusive -> %s (%s; %.1f ms)", p->tid, p->did,
               p->total, p->n_equal, p->n_tol, p->n_declined, p->n_mismatch, p->n_inconclusive, out == PROBE_OUT_PASS ? "PASS" : out == PROBE_OUT_PASS_TOL ? "PASS (tolerant)" : out == PROBE_OUT_FAIL ? "FAIL" : "inconclusive",
               why, p->probe_ms);
    if (out == PROBE_OUT_FAIL && p->first_report[0])
        armlet_log(M64MSG_INFO, "probe: first difference, case %s", p->first_report);
    pr = out == PROBE_OUT_PASS ? UC_PROBE_PASS : out == PROBE_OUT_PASS_TOL ? UC_PROBE_PASS_TOL : out == PROBE_OUT_FAIL ? UC_PROBE_FAIL : UC_PROBE_NONE;
    if ((!p->force || P.force_cache) && !p->experiment && out != PROBE_OUT_INCONCLUSIVE)
        store_entry(p, pr, (unsigned)p->loose);
#ifdef ARMLET_HLE_MUTATE
    if ((ARMLET_HLE_MUTATE == 440 || ARMLET_HLE_MUTATE == 441 || ARMLET_HLE_MUTATE == 443) && (out == PROBE_OUT_PASS || out == PROBE_OUT_PASS_TOL)) {
        /* test builds: a record that is wrong in a way the probe did not see (the build is remade from it after the probe passed): the validator must catch it on real tasks.
         * 440: the reject mask's near-plane bits (F3DEX2 / F3DEX 1.x / F3D); 441: a wrong G_CULLDL (F3DEX2: its reject mask; F3D: its own mask; F3DEX 1.x: the form);
         * 443: an attribute every task shows (F3DEX2: zex; F3DEX 1.x: NoN; F3D: the clip flag word) */
        const char *why = NULL;
        struct dbuild *nb = (struct dbuild *)calloc(1, sizeof(*nb));
        if (ARMLET_HLE_MUTATE == 443)
            p->dr.family == DERIVE_F3D ? (void)(p->dr.rec.f3[F3F_FV] ^= 1) : p->dr.family == DERIVE_F3DEX1 ? (void)(p->dr.rec.non ^= 1) : (void)(p->dr.rec.zex ^= 1);
        else if (ARMLET_HLE_MUTATE == 440)
            p->dr.rec.reject_mask ^= 0x40;
        else if (p->dr.family == DERIVE_F3D)
            p->dr.rec.culldl_mask ^= 0x8f8f;
        else if (p->dr.family == DERIVE_F3DEX1)
            p->dr.rec.culldl_off = !p->dr.rec.culldl_off;
        else
            p->dr.rec.reject_mask ^= 0x4000;
        if (nb && !dbuild_make(nb, p->tid, &p->dr, &why)) {
            free(p->b);
            p->b = nb;
            armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 ": test build %d: the record is changed after the probe passed", p->tid, ARMLET_HLE_MUTATE);
        } else
            free(nb);
    }
#endif
    (void)c;
    if (out == PROBE_OUT_PASS || out == PROBE_OUT_PASS_TOL)
        pol_start(p, NULL);
    else if (!p->latched) {
        free(p->b);
        p->b = NULL;
    }
}

/* ---- first sight --------------------------------------------------------------------------------------------------------------------------------------------------------------- */
static void start_probe(struct armlet_ctx *c, struct pair *p, const char *src)
{
    unsigned seeds = c->cfg.probe_seeds ? c->cfg.probe_seeds : 3;
    if (p->b && p->b->uc.fam == &f3dex1_fam)
        f1_ops(c, p);
    else if (p->b && p->b->uc.fam == &f3d_fam)
        f3_ops(c, p);
    schedule(p, seeds);
    p->state = PS_PROBING;
    armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": derived %s%s (%s, primary %s, %.1f ms), probing with %u canned tasks, %u per graphics task", p->tid, p->did,
               derive_verdict_name(p->dr.verdict), p->deflt ? " (loose tier, default record)" : p->loose ? " (loose tier)" : "", src, derive_refs[p->dr.primary].name, p->derive_ms, p->total, P.step);
}

static void read_text(const struct armlet_ctx *c, uint32_t ta, uint32_t *text)
{
    unsigned i;
    for (i = 0; i < 1024; i++)
        text[i] = *(const uint32_t *)((const uint8_t *)c->rsp.RDRAM + ((ta + 4 * i) & 0x7ffffc));
}

/* An entry of this text whose static data signature is this image's, without a derivation (the entry's own record says which bytes of the image matter): a known microcode, or what
 * earlier sessions stored. A build the cache knows to be wrong is not run because it is known. Returns 0 with *e and the signature. */
static int find_entry(struct pair *p, const uint8_t *data, unsigned ds, struct ucache_entry *e)
{
    struct derive_rec r;
    struct ucache_entry own;
    unsigned i;
    for (i = 0; P.known && i < ucode_known_n; i++) {
        memcpy(e, ucode_known[i], sizeof(*e));
        if (e->text_id != p->tid)
            continue;
        ucache_to_rec(e, &r);
        if (data_sig(data, ds, &r, e->family) != e->data_id)
            continue;
        if (ucache_get(e->text_id, e->data_id, &own) == 0 && (own.latch == UC_LATCH_DEAD || own.strikes)) {
            *e = own;
            return 0;
        }
        p->known = 1;
        return 0;
    }
    for (i = 0; ucache_nth(p->tid, i, e) == 0; i++) {
        ucache_to_rec(e, &r);
        if (data_sig(data, ds, &r, e->family) == e->data_id)
            return 0;
    }
    return -1;
}

static void first_sight(struct armlet_ctx *c, struct pair *p, const struct armlet_ucode_id *u, uint64_t did, uint32_t da, unsigned ds)
{
    uint32_t text[1024], ta = p->ta, i;
    static uint8_t data[0x1000], ext[0x2000];
    struct derive_in in;
    struct ucache_entry ce_copy;
    const struct ucache_entry *ce = ucache_get(p->tid, did, &ce_copy) == 0 ? &ce_copy : NULL;
    uint64_t t0;
    const char *why = NULL;
    int derived = 0;

    (void)u;
    if (!ce && !p->force && !P.loose_force) {
        rd_bytes(c, da, data, ds);
        if (p->loaded)
            memset(data, 0, 0x180);
        if (find_entry(p, data, ds, &ce_copy) == 0) {
            struct pair *q;
            ce = &ce_copy;
            p->sig = 1;
            p->last_fd = did;
            p->did = did = ce->data_id;
            for (q = P.pairs; q < P.pairs + PAIR_MAX; q++)   /* (as below: this image is one of a pair there is) */
                if (q != p && q->state && !q->loaded && !p->loaded && q->tid == p->tid && q->did == did) {
                    q->last_fd = p->last_fd;
                    memset(p, 0, sizeof(*p));
                    return;
                }
        }
    }
    if (P.room && !p->known) {
        p->state = PS_DONE;
        p->outcome = PROBE_OUT_NO_CANDIDATE;
        snprintf(p->note, sizeof(p->note), "not a known one: on the JIT in a netplay room");
        armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": %s", p->tid, p->did, p->note);
        return;
    }
    read_text(c, ta, text);
    if (!ce || (p->force && !P.force_cache)) {
        /* not known under the hash of the whole image: derive now (the first pair of a text also tells which bytes of the image matter), and look the pair up again under the static data
         * signature, the key every pair ends with; a game that rewrites its data image per task finds its pair here from the second task on (task_pair) */
        rd_bytes(c, da, data, ds);
        if (p->loaded)
            memset(data, 0, 0x180);                         /* a loaded text: DMEM below 0x180 is not loaded; zeros, as in the canned tasks */
        {
            size_t el = 0x2000;
            if (ta + 0x3000 > 0x800000)
                el = ta + 0x1000 < 0x800000 ? 0x800000 - (ta + 0x1000) : 0;
            rd_bytes(c, ta + 0x1000, ext, el);
            memset(&in, 0, sizeof(in));
            in.text = text;
            in.data = data;
            in.data_len = ds;
            in.ext = ext;
            in.ext_len = el;
            in.family = DERIVE_AUTO;
            if (p->force && !P.force_self) {                /* leave the registered build's own record out of the references: its record must come out as derived */
                uint64_t lk = derive_fnv_words(text, 0xf48 / 4);
                unsigned r;
                for (r = 0; r < derive_n_recs; r++)
                    if (derive_recs[r].load_key == lk)
                        in.exclude_recs |= 1ull << r;
            }
            t0 = now_ns();
            if (derive_run(&in, &p->dr)) {
                p->state = PS_DONE;
                p->outcome = PROBE_OUT_NO_CANDIDATE;
                snprintf(p->note, sizeof(p->note), "the derivation failed (no memory?)");
                return;
            }
            p->derive_ms = (double)(now_ns() - t0) / 1e6;
            p->xreg = xreg_of(&p->dr);
            derived = 1;
        }
        if (p->dr.primary >= 0) {                       /* (a loaded text too: its data image's loaded part is hashed otherwise, and it changes between sessions in NBA Jam 2000) */
            uint64_t sig = data_sig(data, ds, &p->dr.rec, p->dr.family);
            p->sig = 1;
            p->last_fd = did;
            if (sig != did) {
                struct pair *q;
                p->did = did = sig;
                for (q = P.pairs; q < P.pairs + PAIR_MAX; q++)   /* (a pair of this text under the same signature exists: this image is one of its; the new pair is dropped) */
                    if (q != p && q->state && !q->loaded && q->tid == p->tid && q->did == sig) {
                        q->last_fd = p->last_fd;
                        memset(p, 0, sizeof(*p));
                        return;
                    }
                if (!p->force || P.force_cache)
                    ce = ucache_get(p->tid, did, &ce_copy) == 0 ? &ce_copy : NULL;
            }
        }
    }
    if (P.loose_force) {                                /* (tests: the pair lives in the loose section whatever it derives) */
        p->loose = 1;
        ce = ucache_get_t(p->tid, did, UC_TIER_LOOSE, &ce_copy) == 0 ? &ce_copy : NULL;
    } else if (P.loose && ce && ce->verdict == DERIVE_NONE) {
        /* the strict section knows the text as NONE: the loose section may hold its admission (a probed loose pair, or the "not admissible" mark); without one the text is derived again */
        if (ucache_get_t(p->tid, did, UC_TIER_LOOSE, &ce_copy) == 0)
            p->loose = 1;
        else
            ce = NULL;
    }
    if (!derived)
        p->dr.family = DERIVE_F3DEX2;
    if (ce && (!p->force || P.force_cache)) {
        /* seen before (this tool version, these references): the verdict and the probe's result are in the cache */
        p->from_cache = 1;
        p->dr.verdict = ce->verdict;
        p->dr.family = ce->family;
        p->dr.primary = ce->primary;
        p->dr.n_x = ce->n_x;
        p->xreg = ce->xreg;
        p->deflt = (ce->uflags & UC_FL_DEFAULT) != 0;
        ucache_to_rec(ce, &p->dr.rec);
        p->n_equal = ce->n_equal; p->n_tol = ce->n_tol; p->n_declined = ce->n_declined; p->n_mismatch = ce->n_mismatch; p->n_inconclusive = ce->n_inconclusive;
        p->total = (unsigned)(ce->n_equal + ce->n_tol + ce->n_declined + ce->n_mismatch + ce->n_inconclusive);
        if (ce->verdict == DERIVE_NONE && !(p->loose && ce->probe != UC_PROBE_NONE)) {
            p->state = PS_DONE;
            p->outcome = PROBE_OUT_NO_CANDIDATE;
            snprintf(p->note, sizeof(p->note), "cached: the derivation says %s (%s)%s", derive_verdict_name(ce->verdict), derive_family_name(ce->family), p->loose ? ", not admitted to the loose tier" : "");
            armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": %s", p->tid, p->did, p->note);
            return;
        }
        if (ce->probe == UC_PROBE_FAIL || ce->probe == UC_PROBE_UNSUPPORTED) {
            p->state = PS_DONE;
            p->outcome = ce->probe == UC_PROBE_FAIL ? PROBE_OUT_FAIL : PROBE_OUT_UNSUPPORTED;
            snprintf(p->note, sizeof(p->note), "cached: the probe %s", ce->probe == UC_PROBE_FAIL ? "failed" : "found the build unsupported");
            armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": %s", p->tid, p->did, p->note);
            return;
        }
        if (p->force) {
            const struct hle_ucode *reg = dbuild_registered(p->dr.rec.load_key);
            if (reg) {
                struct derive_rec rr;
                dbuild_rec_of(reg, &rr);
                p->rec_equal = dbuild_rec_equal(&p->dr.rec, &rr, &p->first_diff);
            }
        }
        {
            struct dbuild *b = (struct dbuild *)calloc(1, sizeof(*b));
            if (!b)
                return;
            if (dbuild_make(b, p->tid, &p->dr, &why)) {
                free(b);
                p->state = PS_DONE;
                p->outcome = PROBE_OUT_UNSUPPORTED;
                snprintf(p->note, sizeof(p->note), "cached record unusable: %s", why);
                return;
            }
            p->b = b;
        }
        if (ce->probe == UC_PROBE_PASS || ce->probe == UC_PROBE_PASS_TOL) {
            p->state = PS_DONE;
            p->outcome = ce->probe == UC_PROBE_PASS ? PROBE_OUT_PASS : PROBE_OUT_PASS_TOL;
            snprintf(p->note, sizeof(p->note), "cached: the probe passed");
            armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": cached, derived %s, probe passed", p->tid, p->did, derive_verdict_name(ce->verdict));
            pol_start(p, ce);
            return;
        }
        start_probe(c, p, "from the cache");
        return;
    }
    if (!derived) {                                     /* (a forced pair that takes nothing from the cache: derived now) */
        rd_bytes(c, da, data, ds);
        if (p->loaded)
            memset(data, 0, 0x180);
        {
            size_t el = 0x2000;
            if (ta + 0x3000 > 0x800000)
                el = ta + 0x1000 < 0x800000 ? 0x800000 - (ta + 0x1000) : 0;
            rd_bytes(c, ta + 0x1000, ext, el);
            memset(&in, 0, sizeof(in));
            in.text = text;
            in.data = data;
            in.data_len = ds;
            in.ext = ext;
            in.ext_len = el;
            in.family = DERIVE_AUTO;
            if (p->force && !P.force_self) {
                uint64_t lk = derive_fnv_words(text, 0xf48 / 4);
                unsigned r;
                for (r = 0; r < derive_n_recs; r++)
                    if (derive_recs[r].load_key == lk)
                        in.exclude_recs |= 1ull << r;
            }
            t0 = now_ns();
            if (derive_run(&in, &p->dr)) {
                p->state = PS_DONE;
                p->outcome = PROBE_OUT_NO_CANDIDATE;
                snprintf(p->note, sizeof(p->note), "the derivation failed (no memory?)");
                return;
            }
            p->derive_ms = (double)(now_ns() - t0) / 1e6;
            p->xreg = xreg_of(&p->dr);
        }
    }
    if (p->dr.verdict == DERIVE_NONE && c->cfg.probe_none_x && p->dr.n_x + p->dr.n_xr[2] <= c->cfg.probe_none_x) {
        p->experiment = 1;                              /* an experiment (ARMLET_PROBE_NONE_X): the record is as derived, the verdict stays NONE, nothing is cached */
        armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 ": the derivation says NONE (%u unexplained, %u missing words); probing it anyway (ARMLET_PROBE_NONE_X)", p->tid, p->dr.n_x, p->dr.n_xr[2]);
    } else if (p->dr.verdict == DERIVE_NONE && P.loose && p->dr.primary >= 0 && !p->dr.knob_trouble &&
               PMUT(456, p->dr.n_x + p->dr.n_xr[2] <= P.loose_words && p->dr.aligned_num * 2 >= p->dr.aligned_den, 1)) {
        /* the loose tier (docs/design.md, "The loose tier"): a NONE derivation that is close (few unexplained or missing words; the family explains at least half of the image, the
         * derivation's own floor: overlay slack, padding and reference features the text lacks are unaligned too, Chameleon Twist 2's 2.05 is 82 % aligned with 2 unexplained words;
         * no conflicting constant) is probed and validated like a NEAR one; the verdict stays NONE and everything about the pair goes to the loose section of the cache */
        p->loose = 1;
        armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": the derivation says NONE (%u unexplained, %u missing words, %u of %u aligned): admitted to the loose tier", p->tid, p->did,
                   p->dr.n_x, p->dr.n_xr[2], p->dr.aligned_num, p->dr.aligned_den);
    } else if (p->dr.verdict == DERIVE_NONE && P.loose && P.deflt && p->dr.primary >= 0 && !p->dr.knob_trouble && PMUT(459, p->dr.aligned_num * 2 >= p->dr.aligned_den, 1)) {
        /* the default-record arm (docs/design.md, "The loose tier"): the derivation always yields a record (the handler pcs mapped by opcode through the text's own jump table, the layout knobs
         * the aligned code confirms, the primary reference's for the rest) however many words it cannot explain; when the family explains at least half of the image that record is tried as it
         * is: the probe decides (another microcode fails every canned task: Blast Corps' 2f41, 26 of 26), a pass latches at default_mul times the evidence, under the region gate */
        p->loose = 1;
        p->deflt = 1;
        armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": the derivation says NONE (%u unexplained, %u missing words, %u of %u aligned): beyond the loose bound, trying the %s record as derived (default-record arm)",
                   p->tid, p->did, p->dr.n_x, p->dr.n_xr[2], p->dr.aligned_num, p->dr.aligned_den, derive_family_name(p->dr.family));
    } else if (p->dr.verdict == DERIVE_NONE) {
        p->state = PS_DONE;
        p->outcome = PROBE_OUT_NO_CANDIDATE;
        snprintf(p->note, sizeof(p->note), "the derivation says %s (%s family, %u of %u words aligned%s)", derive_verdict_name(p->dr.verdict), derive_family_name(p->dr.family), p->dr.aligned_num, p->dr.aligned_den,
                 P.loose ? "; not admitted to the loose tier" : "");
        armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": %s (%.1f ms); no probe", p->tid, p->did, p->note, p->derive_ms);
        if (!p->force || P.force_cache) {
            p->dr.primary = p->dr.primary < 0 ? 0 : p->dr.primary;
            store_entry(p, UC_PROBE_NONE, UC_TIER_STRICT);
            if (P.loose)
                store_entry(p, UC_PROBE_NONE, UC_TIER_LOOSE);   /* (the mark: not admissible, no derivation next time either) */
        }
        return;
    }
    {
        struct dbuild *b = (struct dbuild *)calloc(1, sizeof(*b));
        if (!b)
            return;
        /* test builds: deliberate errors in the record (the probe has to fail) */
        p->dr.rec.reject_mask = PMUT(340, p->dr.rec.reject_mask, p->dr.rec.reject_mask ^ 0xc0);
        p->dr.rec.bz_z = (uint8_t)PMUT(341, p->dr.rec.bz_z, !p->dr.rec.bz_z);
        p->dr.rec.bz_w = (uint8_t)PMUT(354, p->dr.rec.bz_w, !p->dr.rec.bz_w);
        p->dr.rec.pc[PC_TRI1] = PMUT(342, p->dr.rec.pc[PC_TRI1], p->dr.rec.pc[PC_TRI1] + 8);
        p->dr.rec.zex = (uint8_t)PMUT(343, p->dr.rec.zex, !p->dr.rec.zex);
        p->dr.rec.lay[LY_OUT_BYTES] = PMUT(344, p->dr.rec.lay[LY_OUT_BYTES], p->dr.rec.lay[LY_OUT_BYTES] - 8);
        /* (S2DEX: the continuation pc of LDTX_RECT, the output buffer size, the pipe sync of the Safe build, the handlers from 0x184 on 8 bytes lower as in the 2.06 text) */
        p->dr.rec.pc[PC_LDTX_RECT] = PMUT(400, p->dr.rec.pc[PC_LDTX_RECT], p->dr.rec.pc[PC_LDTX_RECT] + 8);
        p->dr.rec.lay[LY_OUT_BYTES] = PMUT(401, p->dr.rec.lay[LY_OUT_BYTES], p->dr.rec.lay[LY_OUT_BYTES] + 8);
        p->dr.rec.lay[LY_PIPE_SYNC] = PMUT(402, p->dr.rec.lay[LY_PIPE_SYNC], !p->dr.rec.lay[LY_PIPE_SYNC]);
        for (i = 0; i < p->dr.rec.n_ext; i++)
            if (p->dr.rec.ext[i].pc >= 0x184)
                p->dr.rec.ext[i].pc = PMUT(403, p->dr.rec.ext[i].pc, p->dr.rec.ext[i].pc - 8);
        if (p->dr.family == DERIVE_F3DEX1) {          /* (F3DEX 1.x: the near-plane bits of the reject mask, the NoN and LX attributes, G_TRI1's pc + 8, the vertex table 2 lower (the 0.95 place), the G_CULLDL form) */
            p->dr.rec.reject_mask = PMUT(404, p->dr.rec.reject_mask, p->dr.rec.reject_mask ^ 0x40);
            p->dr.rec.non = (uint8_t)PMUT(405, p->dr.rec.non, !p->dr.rec.non);
            p->dr.rec.f1pc[F1PC_tri1] = PMUT(406, p->dr.rec.f1pc[F1PC_tri1], p->dr.rec.f1pc[F1PC_tri1] + 8);
            p->dr.rec.lay[18] = PMUT(407, p->dr.rec.lay[18], p->dr.rec.lay[18] - 2);
            p->dr.rec.dlx = (uint8_t)PMUT(408, p->dr.rec.dlx, !p->dr.rec.dlx);
            p->dr.rec.culldl_off = (uint8_t)PMUT(409, p->dr.rec.culldl_off, !p->dr.rec.culldl_off);
        }
        if (p->dr.family == DERIVE_F3D) {             /* (F3D: the near-plane bits of the reject mask, Pilotwings' clip flag word, G_TRI1's pc + 8, the class-2 table 2 lower (the 2.0H place), the triangle index
                                                         scale, the G_CULLDL mask, the stale flag of G_POPMTX, the G_MOVEWORD table 2 lower, Wave Race's triangle code, the loop form) */
            p->dr.rec.reject_mask = PMUT(410, p->dr.rec.reject_mask, p->dr.rec.reject_mask ^ 0x40);
            p->dr.rec.f3[F3F_FV] = (uint8_t)PMUT(411, p->dr.rec.f3[F3F_FV], !p->dr.rec.f3[F3F_FV]);
            p->dr.rec.f3pc[F3PC_tri1] = PMUT(412, p->dr.rec.f3pc[F3PC_tri1], p->dr.rec.f3pc[F3PC_tri1] + 8);
            p->dr.rec.lay[DERIVE_NF3KNOB + 1] = PMUT(413, p->dr.rec.lay[DERIVE_NF3KNOB + 1], p->dr.rec.lay[DERIVE_NF3KNOB + 1] - 2);
            p->dr.rec.f3[F3F_VPTR_MUL] = (uint8_t)PMUT(414, p->dr.rec.f3[F3F_VPTR_MUL], p->dr.rec.f3[F3F_VPTR_MUL] ^ 12);
            p->dr.rec.culldl_mask = PMUT(415, p->dr.rec.culldl_mask, p->dr.rec.culldl_mask ^ 0x8f8f);
            p->dr.rec.f3[F3F_POPMTX_STALE] = (uint8_t)PMUT(416, p->dr.rec.f3[F3F_POPMTX_STALE], !p->dr.rec.f3[F3F_POPMTX_STALE]);
            p->dr.rec.lay[14] = PMUT(417, p->dr.rec.lay[14], p->dr.rec.lay[14] - 2);
            p->dr.rec.f3[F3F_TRI_WR] = (uint8_t)PMUT(418, p->dr.rec.f3[F3F_TRI_WR], !p->dr.rec.f3[F3F_TRI_WR]);
            p->dr.rec.f3[F3F_GP_END] = (uint8_t)PMUT(419, p->dr.rec.f3[F3F_GP_END], !p->dr.rec.f3[F3F_GP_END]);
            if (p->dr.rec.lay[DERIVE_NF3KNOB + 2])      /* (G_TRI4's table one byte off: GoldenEye) */
                p->dr.rec.lay[DERIVE_NF3KNOB + 2] = PMUT(420, p->dr.rec.lay[DERIVE_NF3KNOB + 2], p->dr.rec.lay[DERIVE_NF3KNOB + 2] + 1);
        }
        if (p->force) {
            const struct hle_ucode *reg = dbuild_registered(p->dr.rec.load_key);
            if (reg) {
                struct derive_rec rr;
                dbuild_rec_of(reg, &rr);
                p->rec_equal = dbuild_rec_equal(&p->dr.rec, &rr, &p->first_diff);
                armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 ": the derived record %s the registered one (%s)%s%s", p->tid, p->rec_equal ? "equals" : "DIFFERS from", reg->name,
                           p->rec_equal ? "" : ", first field: ", p->rec_equal ? "" : p->first_diff);
            }
        }
        if (dbuild_make(b, p->tid, &p->dr, &why)) {
            free(b);
            p->state = PS_DONE;
            p->outcome = PROBE_OUT_UNSUPPORTED;
            snprintf(p->note, sizeof(p->note), "derived %s, but no build can be made of it: %s", derive_verdict_name(p->dr.verdict), why);
            armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": %s; no probe", p->tid, p->did, p->note);
            if ((!p->force || P.force_cache) && !p->experiment)
                store_entry(p, UC_PROBE_UNSUPPORTED, (unsigned)p->loose);
            return;
        }
        p->b = b;
    }
    start_probe(c, p, "derived");
}

static pthread_mutex_t l_note = PTHREAD_MUTEX_INITIALIZER;  /* the notes: written by the front-ends on the emulation thread and from the validator's replays, read by offer_locked */

void armlet_probe_note_load(uint32_t text, uint32_t data, uint32_t len)
{
    unsigned i;
    if (!P.init)
        return;
    text &= 0x7ffff8;
    data &= 0x7ffff8;
    pthread_mutex_lock(&l_note);
    for (i = 0; i < P.n_note; i++)
        if (P.note[i].text == text && P.note[i].data == data)
            break;
    if (i == P.n_note && P.n_note < sizeof(P.note) / sizeof(P.note[0])) {
        P.note[P.n_note].text = text;
        P.note[P.n_note].data = data;
        P.note[P.n_note++].len = len;
    }
    pthread_mutex_unlock(&l_note);
}

/* takes one note out (the last), or returns 0 */
static int take_note(uint32_t *text, uint32_t *data, uint32_t *len)
{
    int got = 0;
    pthread_mutex_lock(&l_note);
    if (P.n_note) {
        P.n_note--;
        *text = P.note[P.n_note].text;
        *data = P.note[P.n_note].data;
        *len = P.note[P.n_note].len;
        got = 1;
    }
    pthread_mutex_unlock(&l_note);
    return got;
}

/* A text loaded by G_LOAD_UCODE (armlet_probe_note_load): a pair of its own, keyed by its load key (the identity loaded_build looks a build up by) and its data image. Registered: only with ARMLET_PROBE_FORCE.
 * Returns 1 when it derived a new pair (enough work for this graphics task). */
static int offer_loaded(struct armlet_ctx *c, uint32_t ta, uint32_t da, uint32_t ds)
{
    uint64_t key, did;
    struct pair *p;
    int registered;
    if (!ds || ds > 0x1000)
        ds = ds ? 0x1000 : 0x800;
    ds = (ds + 3) & ~3u;
    if (ta + 0x1000 > 0x800000 || da + ds > 0x800000)
        return 0;
    key = armlet_ucode_hash((const unsigned char *)c->rsp.RDRAM, ta, 0xf48);
    registered = dbuild_registered(key) != NULL;
    if (registered && !c->cfg.probe_force)
        return 0;
    {
        unsigned i;
        for (i = 0; i < PAIR_MAX; i++)                  /* one pair per loaded text: its data image is not what names it (the bytes in front of the loaded part change from task to task in Kirby 64), and a latched loaded build is not bound to one */
            if (P.pairs[i].state && P.pairs[i].loaded && P.pairs[i].tid == key)
                return 0;
    }
    did = armlet_ucode_hash((const unsigned char *)c->rsp.RDRAM, da + 0x180, ds > 0x180 ? ds - 0x180 : 0);   /* (the part the command loads) */
    p = new_pair(key, did);
    if (!p)
        return 0;
    p->force = registered;
    p->loaded = 1;
    p->ta = ta;
    p->da = da;
    p->ds = ds;
    armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " (loaded by G_LOAD_UCODE from %08x, data %08x)", key, ta, da);
    first_sight(c, p, NULL, did, da, ds);
    return 1;
}

static void offer_locked(struct armlet_ctx *c, const struct armlet_ucode_id *u);

/* Texts that are one build with different words behind its code (game variables linked after the text, inside the 4 KiB the id covers: a frame counter at 0xf08 in Super Robot
 * Spirits, seven at 0xee0 .. 0xf84 in Heiwa Pachinko World 64, six floats at 0xfcc .. 0xfe8 in Blast Corps' level select): a new id on nearly every task. A text whose live part
 * (ucode_live.c) is that of a pair with nothing to run, with the same data image, gets that pair's verdict without a derivation (~40 ms each on the rgdsplus), a pair or a
 * cache entry. */
static uint64_t live_sig(const struct armlet_ctx *c, uint32_t ta, uint32_t da, uint32_t ds)
{
    struct armlet_live l;
    armlet_ucode_live((const unsigned char *)c->rsp.RDRAM, ta, da, ds, armlet_dmem32(c, ARMLET_TASK_UCODE_BOOT), armlet_dmem32(c, ARMLET_TASK_UCODE_BOOT_SIZE), &l);
    return armlet_ucode_live_sig((const unsigned char *)c->rsp.RDRAM, ta, &l);
}

static int texts_alike(const struct armlet_ctx *c, uint64_t tid, uint32_t ta, uint64_t did, uint32_t da, uint32_t ds)
{
    uint64_t sig = 0;
    int have = 0;
    unsigned i;
    for (i = 0; i < PAIR_MAX; i++) {
        struct pair *p = &P.pairs[i];
        if (!p->alike || p->img != did)
            continue;
        if (!have) {
            sig = live_sig(c, ta, da, ds);
            have = 1;
        }
        if (sig == p->lsig) {
            if (!p->n_alike++)
                armlet_log(M64MSG_INFO, "probe: ucode %016" PRIx64 " data %016" PRIx64 ": the live text of ucode %016" PRIx64 ", taken as that one (%s); texts like it are not logged",
                           tid, p->did, p->tid, p->note);
            return 1;
        }
    }
    return 0;
}

void armlet_probe_offer(struct armlet_ctx *c, const struct armlet_ucode_id *u)
{
    if (!P.init)
        return;
    if (armlet_hle_fe_trylock())                    /* (the validator is replaying: the derivation and the canned tasks wait for a later task) */
        return;
    offer_locked(c, u);
    armlet_hle_fe_unlock();
}

static void offer_locked(struct armlet_ctx *c, const struct armlet_ucode_id *u)
{
    uint32_t da, ds;
    uint64_t did;
    struct pair *p;
    int registered;
    unsigned i;

    {   /* (one derivation per graphics task; the notes of the same texts come again with the next tasks) */
        uint32_t nt, nd, nl;
        while (take_note(&nt, &nd, &nl))
            if (offer_loaded(c, nt, nd, nl)) {
                pthread_mutex_lock(&l_note);
                P.n_note = 0;
                pthread_mutex_unlock(&l_note);
                return;
            }
    }
    for (i = 0; i < PAIR_MAX; i++)                      /* the loaded texts' canned tasks run on whatever graphics task comes, before the task's own */
        if (P.pairs[i].loaded && P.pairs[i].state == PS_PROBING && P.step) {
            probe_steps(c, &P.pairs[i], P.step);
            return;
        }
    registered = armlet_hle_find(u->id) != NULL;
    if (registered && !c->cfg.probe_force)
        return;
    ds = armlet_dmem32(c, ARMLET_TASK_UCODE_DATA_SIZE);
    if (!ds || ds > 0x1000)
        ds = ds ? 0x1000 : 0x800;
    ds = (ds + 3) & ~3u;
    da = armlet_dmem32(c, ARMLET_TASK_UCODE_DATA) & 0x7ffffc;
    if (da + ds > 0x800000)
        return;
    did = armlet_ucode_hash((const unsigned char *)c->rsp.RDRAM, da, ds);
    p = task_pair(c, u->id, did, da, ds);
    if (!p) {
        uint32_t ta = armlet_dmem32(c, ARMLET_TASK_UCODE) & 0x7ffffc;
        if (!registered && texts_alike(c, u->id, ta, did, da, ds))
            return;
        p = new_pair(u->id, did);
        if (!p)
            return;                                     /* (more pairs than the table holds: the rest are not probed) */
        p->force = registered;
        p->ta = ta;
        p->da = da;
        p->ds = ds;
        first_sight(c, p, u, did, da, ds);
        if (p->state == PS_DONE && !p->force && (p->outcome == PROBE_OUT_NO_CANDIDATE || p->outcome == PROBE_OUT_UNSUPPORTED || p->outcome == PROBE_OUT_FAIL)) {
            p->alike = 1;
            p->lsig = live_sig(c, ta, da, ds);
            p->img = did;
        }
        return;                                         /* (the first canned tasks run on the next graphics task: the derivation took long enough for this one) */
    }
    if (p->state == PS_PROBING && P.step)
        probe_steps(c, p, P.step);
}

int armlet_probe_run_registered(struct armlet_ctx *c, const struct hle_ucode *u)
{
    static struct pair p;
    struct dbuild *b = (struct dbuild *)calloc(1, sizeof(*b));
    unsigned i, bad = 0;
    if (!b)
        return -1;
    b->uc = *u;
    memset(&p, 0, sizeof(p));
    p.b = b;
    p.tid = u->id;
    p.ta = armlet_dmem32(c, ARMLET_TASK_UCODE) & 0x7ffffc;
    p.da = armlet_dmem32(c, ARMLET_TASK_UCODE_DATA) & 0x7ffffc;
    p.ds = armlet_dmem32(c, ARMLET_TASK_UCODE_DATA_SIZE);
    if (!p.ds || p.ds > 0x1000)
        p.ds = p.ds ? 0x1000 : 0x800;
    if (u->fam == &f3dex1_fam)
        f1_ops(c, &p);
    else if (u->fam == &f3d_fam)
        f3_ops(c, &p);
    schedule(&p, c->cfg.probe_seeds ? c->cfg.probe_seeds : 3);
    for (i = 0; i < p.total; i++) {
        struct hle_probe_out o;
        int st = run_canned(c, &p, p.kind[i], p.seed[i], &o);
        if (st == HLE_PROBE_MISMATCH)
            bad++;
    }
    free(b);
    return (int)bad;
}

/* the pair of the task in DMEM (task_pair), or NULL */
static struct pair *task_pair_now(struct armlet_ctx *c, uint64_t tid)
{
    uint32_t da, ds;
    uint64_t fd;
    ds = armlet_dmem32(c, ARMLET_TASK_UCODE_DATA_SIZE);
    if (!ds || ds > 0x1000)
        ds = ds ? 0x1000 : 0x800;
    ds = (ds + 3) & ~3u;
    da = armlet_dmem32(c, ARMLET_TASK_UCODE_DATA) & 0x7ffffc;
    if (da + ds > 0x800000)
        return NULL;
    fd = armlet_ucode_hash((const unsigned char *)c->rsp.RDRAM, da, ds);
    return task_pair(c, tid, fd, da, ds);
}

/* a loaded text's pair in the given latch state (round robin), or NULL */
static struct pair *loaded_pair(int state)
{
    unsigned i;
    for (i = 0; i < PAIR_MAX; i++) {
        struct pair *p = &P.pairs[(P.loaded_rr + i) % PAIR_MAX];
        if (p->loaded && p->pol && atomic_load_explicit(&p->lstate, memory_order_acquire) == state) {
            P.loaded_rr = (P.loaded_rr + i + 1) % PAIR_MAX;
            return p;
        }
    }
    return NULL;
}

/* the build a task of ucode u starts with when a loaded text is validated in it: a registered build, or a latched derived one */
static const struct hle_ucode *host_build(const struct armlet_ucode_id *u)
{
    const struct hle_ucode *h = armlet_hle_find(u->id);
    if (h && h->gate && !atomic_load_explicit(&h->gate->latched, memory_order_acquire))
        h = NULL;                                   /* (a host that is itself only a candidate: its loaded texts are not validated in its tasks) */
    return h && (h->fam == &f3dex2_fam || h->fam == &f3dex1_fam) ? h : NULL;
}

bool armlet_probe_gate(struct armlet_ctx *c, const struct armlet_ucode_id *u)
{
    unsigned i;
    struct pair *p = NULL, *lp;
    int st;
    if (!P.init)
        return true;
    if (P.validator && armlet_det())
        armlet_valid_drain();                       /* (tests: the earlier tasks' results are in before this task's choice) */
    for (i = 0; i < PAIR_MAX; i++)
        if (P.pairs[i].state && !P.pairs[i].loaded && P.pairs[i].tid == u->id && (P.pairs[i].pol || P.pairs[i].force))
            break;
    if (i < PAIR_MAX) {
        p = task_pair_now(c, u->id);
        if (!p || !p->pol)
            return false;                           /* (another data image, or a forced ucode before its build is a candidate: as an unknown ucode, the JIT) */
        atomic_fetch_add_explicit(&p->tasks, 1, memory_order_relaxed);
        st = atomic_load_explicit(&p->lstate, memory_order_acquire);
        if (st == LATCH_CAND) {
            if (P.validator)
                (void)pol_arm(p, &p->b->uc);        /* every task the validator has room for, until the build latches */
            return false;
        }
        if (st != LATCH_LATCHED)
            return false;                           /* (unlatched for good: the JIT) */
        if (P.validator && ++p->tick >= atomic_load_explicit(&p->interval, memory_order_relaxed)) {
            /* a latched build's sample: this task runs on the JIT and is validated, when the validator is idle; else it runs natively and the next one is the sample
             * (N64_ARMLET_DET=1, tests: to the JIT either way, so which tasks run natively depends only on the task count) */
            if (pol_arm(p, &p->b->uc) == 0 || armlet_det()) {
                p->tick = 0;
                return false;
            }
        }
        return true;
    }
    /* a task of another ucode: a latched loaded text is sampled in the tasks that may load it */
    if (P.validator && (lp = loaded_pair(LATCH_LATCHED)) != NULL) {
        const struct hle_ucode *h = host_build(u);
        if (h && ++lp->tick >= atomic_load_explicit(&lp->interval, memory_order_relaxed) && (pol_arm(lp, h) == 0 || armlet_det())) {
            lp->tick = 0;
            return false;
        }
    }
    return true;
}

void armlet_probe_declined(struct armlet_ctx *c, const struct armlet_ucode_id *u)
{
    const char *why = armlet_hle_last_why();
    struct pair *lp;
    unsigned i;
    if (!P.init || !P.validator || !why)
        return;
    if (why == hle_gate_why) {                      /* a latched build met a command kind it has not run in a validated task: the JIT runs the task, the validator takes it */
        for (i = 0; i < PAIR_MAX; i++)
            if (P.pairs[i].pol && !P.pairs[i].loaded && P.pairs[i].tid == u->id && atomic_load(&P.pairs[i].lstate) == LATCH_LATCHED) {
                pol_arm(&P.pairs[i], &P.pairs[i].b->uc);
                return;
            }
        if ((lp = loaded_pair(LATCH_LATCHED)) != NULL && host_build(u))
            pol_arm(lp, host_build(u));
        return;
    }
    /* a task that declined at the G_LOAD_UCODE of a text that is a candidate: the validator takes it (the JIT runs it anyway) */
    if ((!strcmp(why, "G_LOAD_UCODE of another ucode") || !strcmp(why, "an earlier task with these pointers loaded another ucode")) && (lp = loaded_pair(LATCH_CAND)) != NULL && host_build(u))
        pol_arm(lp, host_build(u));
    (void)c;
}

#endif
