/*
 * Joey64 interpolation P2 (developer only, INTERP_TRACE=1 builds, N64_INTERP=1): one generated frame between two real ones
 * for a game drawn by a native F3D front-end at half the VI rate (Super Mario 64 (USA): 30 new images a second).
 *
 * The real frames are untouched: the game's RDRAM, the RSP, the real task's RDP stream and the emulated VI are never written.
 *
 * Real task (emulation thread, f3d.c hooks while itp_live):
 * - every RDRAM block the front-end will read (each executed command's DL bytes and the next 320, each class-0 operand, the
 *   matrix stack, the task header's ranges) is copied, the first time it is marked, into a snapshot slot of its own at the same
 *   address (64-byte blocks): only what the replay reads is copied, before the task's own writes reach it;
 * - each vertex load is recorded with the modelview and projection it is transformed with (read from DMEM), the render state
 *   of its first triangle, its triangle count, the vertex source, the target (as P0's matcher keys a draw);
 * - the texture loads in the task's RDP words (rdp.cpp) mark the blocks the second RDP will read; they are copied the same way.
 * Task end: the slot goes to the worker (newest wins; a slot still waiting is dropped).
 *
 * Worker thread:
 * - matching against the previous real frame (P0's automatic matcher, ported: key buckets, world-space cost, the ambiguity
 *   rule, no determinant flips, cost limit 0.6; rotations up to 90 degrees blend, larger ones are snapped, as decided in P1);
 *   a scene cut (P0's scene_cut) or no camera: no generated frame;
 * - the camera: the inverse view (eye and orientation) blended at t = 0.5 (slerp + lerp); objects: model = mv x view^-1
 *   blended (slerp, scale and translation lerp); unmatched objects keep their model under the blended camera; the camera's own
 *   draws (the level) take the blended view; ortho draws (HUD) stay as they are;
 * - the task replayed on the snapshot through the same front-end (armlet_hle_dx_run, under the front-end lock, as the
 *   validator replays), each vertex load's matrices replaced; a vertex load the real run did not make (the list took another
 *   path) drops the frame;
 * - its RDP stream and the texture blocks go to the second parallel-RDP (rdp.cpp itp_gpu_submit), drawn into its own RDRAM.
 * Present (rdp.cpp): on the VI where a new image appears, the generated frame is scanned out from the second RDP's RDRAM,
 * and the real image on the next VI; when it is not ready the real image goes out on time (dropped, never waited for).
 *
 * N64_INTERP_IDENT=1: weight 1.0 (no matrix changes) and the generated stream compared byte for byte with the real one, the
 * snapshot's unmarked blocks poisoned: proves the copy covers every byte the replay reads.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifdef JOEY64_INTERP_TRACE
#if defined(__ANDROID__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <math.h>
#include <pthread.h>
#ifdef __ANDROID__
#include <sched.h>
#endif
#include <stdatomic.h>
#include <stdio.h>
#include <dlfcn.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "armlet.h"
#include "hle_internal.h"
#include "probe.h"
#include "../interp_gen.h"
#include "../interp_cadence.h"
#include "../interp_trace.h"

#define ITP_INFO 3
#define RD_SIZE 0x800000u
#define BLK 64u
#define NBLK (RD_SIZE / BLK)
#define NSLOT 14            /* filling, waiting and running, each with the tasks its picture is made of (MAXPART); a slot costs what it holds */
#define MAXPART 3
#define MAXU 4096

int itp_on;
__thread int itp_live;
void *itp_shadow_dx;

static int g_ident;             /* N64_INTERP_IDENT=1 */
static double g_t = 0.5;
static uint64_t g_seq;          /* real tasks recorded */
static _Atomic unsigned g_gen;  /* reset generation */
static _Atomic uint64_t g_real_seq[8];

/* ---- one recorded real frame ---- */
struct unit {
    uint32_t k0, vsrc, tris, nv;
    uint64_t state, mvw;        /* render state hash at the first triangle; the exactly-loaded modelview's words hash (0: composed) */
    uint32_t cimg;              /* the colour image drawn into */
    double hw;                  /* the modelview's own w, 1 in most games; taken out for the match, put back in the replay */
    double mv[16], pj[16];
    /* worker */
    double model[16], world[3], eye_z, scr[2], det;
    uint64_t key, loose;        /* loose: the key without the render state, for sprites whose texture changes */
    int ortho, stat, used;
    int shape;                  /* its vertices are not the usual 16-byte ones: flat_take leaves them */
    double sub[16];
};

#define MAXCLIP 128
struct rec {
    struct unit *u;
    unsigned n, overflow;
    uint32_t cimg[8], cimg_fmt[8];
    unsigned ncimg;
    double proj0[16];
    int nproj;
    uint32_t clip[MAXCLIP][2];  /* the scissor commands in order */
    unsigned nclip;
};

#define ITP_PATH_LIMIT 1024
struct path_step { uint32_t pc; unsigned depth, taken, vertices; };
struct slot {
    struct path_step path[ITP_PATH_LIMIT];
    unsigned path_n;
    _Atomic int state;          /* 0 free, 1 filling, 2 pending, 3 running */
    uint64_t seq;
    uint64_t previous;          /* written and queried on the emulation thread, read by the worker */
    uint64_t after, last;       /* the task before this picture's first, and its last one */
    struct slot *pre[MAXPART];  /* the flat tasks this picture began with */
    struct slot *tail[ITP_MAX_TAIL]; /* the tasks that went on drawing where it stopped, naming no target */
    unsigned npre, ntail;
    uint32_t cimg;              /* the target it ended on */
    unsigned own_n;             /* its own draws; the tail's come after them */
    unsigned gen;
    uint64_t scissor;           /* itp_scissor() when the task began */
    PrspNativeSnap s0;
    const struct hle_ucode *uc;
    uint8_t *rdram;             /* 8 MiB, only the marked blocks meaningful */
    uint8_t *mark;              /* NBLK / 8 bits */
    uint8_t *tmark;             /* the same for tex: a texture loaded again is listed once */
    uint32_t *blocks, nblocks;  /* every block copied (for re-poisoning) */
    uint32_t *tex, ntex;        /* the texture blocks for the second RDP */
    struct rec r;
    struct wide_replay *wide;   /* what N64_WIDE went by when the task began (wide_replay.h), made only with N64_WIDE on */
    int has_wide;
    uint8_t *real;              /* N64_INTERP_IDENT: the real stream, normalised */
    size_t real_n, real_cap;
};

static struct slot g_slot[NSLOT];
static uint32_t w_prev_clip[MAXCLIP][2];
static unsigned w_prev_nclip, w_clip;
static const struct rec *w_cur_rec;
static int path_enabled;
static int path_lock;
static int replay_culls, path_trace;
static unsigned path_locked;
static struct slot *path_replay;
static unsigned path_at, path_changed, path_point;
static struct slot *g_fill;     /* the slot the running real task records into */
static int g_init_ok;

/* recording state (emulation thread) */
static uint64_t r_comb, r_oml, r_omh, r_geom, r_tex, r_timg;
static uint64_t r_mvw;
static uint32_t r_cimg;
static struct unit *r_cur;      /* the last vertex load (its triangles follow) */
static uint32_t t_addr, t_siz, t_w; /* the RDP's texture image */
static struct hle_stream r_rs;  /* ident: the real stream normaliser */
static uint8_t *r_raw;
static size_t r_raw_n, r_raw_cap;

/* worker */
static pthread_t w_th;
static pthread_mutex_t w_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t w_cv = PTHREAD_COND_INITIALIZER;
static struct hle_dx w_dx;
static struct unit *w_prev;     /* the previous real frame's units (owned by the worker) */
static unsigned w_prev_n, w_prev_gen;
static uint64_t w_prev_seq;
static double w_prev_view[16], w_prev_proj0[16];
static int w_prev_has_view, w_prev_nproj;
static uint32_t w_prev_fmt;
static struct unit *w_cur_units;    /* the replay's substitution table */
static unsigned w_cur_n, w_k, w_diverged, w_first_miss, w_next_gap;

/* statistics (worker and emulation thread; read for the log only) */
static _Atomic uint64_t s_tasks, s_dropped_busy, s_no_slot, s_jobs, s_no_prev, s_cut, s_no_cam, s_diverged, s_declined, s_submitted,
    s_gpu_fail, s_exact, s_mismatch, s_matched, s_unmatched, s_snapped, s_loose, s_follow, s_static, s_units, s_copy_bytes, s_job_ns, s_job_max_ns,
    s_wait_ns, s_resets, s_own_w;

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static uint64_t fnv(uint64_t h, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++) {
        h ^= (v >> (8 * i)) & 0xff;
        h *= 0x100000001b3ull;
    }
    return h;
}

/* ---- matrices: row vectors (v' = v M), 4x4 row-major doubles ---- */
static void mmul(const double *a, const double *b, double *o)
{
    double r[16];
    int i, j, k;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            double s = 0;
            for (k = 0; k < 4; k++)
                s += a[4 * i + k] * b[4 * k + j];
            r[4 * i + j] = s;
        }
    memcpy(o, r, sizeof(r));
}

static double det3(const double *m)
{
    return m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
}

static int inv_affine(const double *m, double *o)
{
    double d = det3(m), inv[9];
    int r, c;
    if (fabs(d) < 1e-9)
        return 0;
    inv[0] = (m[5] * m[10] - m[6] * m[9]) / d;
    inv[1] = -(m[1] * m[10] - m[2] * m[9]) / d;
    inv[2] = (m[1] * m[6] - m[2] * m[5]) / d;
    inv[3] = -(m[4] * m[10] - m[6] * m[8]) / d;
    inv[4] = (m[0] * m[10] - m[2] * m[8]) / d;
    inv[5] = -(m[0] * m[6] - m[2] * m[4]) / d;
    inv[6] = (m[4] * m[9] - m[5] * m[8]) / d;
    inv[7] = -(m[0] * m[9] - m[1] * m[8]) / d;
    inv[8] = (m[0] * m[5] - m[1] * m[4]) / d;
    for (r = 0; r < 3; r++) {
        for (c = 0; c < 3; c++)
            o[4 * r + c] = inv[3 * r + c];
        o[4 * r + 3] = 0;
    }
    for (c = 0; c < 3; c++)
        o[12 + c] = -(m[12] * inv[c] + m[13] * inv[3 + c] + m[14] * inv[6 + c]);
    o[15] = 1;
    return 1;
}

/* an affine matrix as rotation (quaternion), per-row scale (the sign of a mirror on row 2) and translation */
struct dec { double q[4], s[3], t[3]; };

static void decompose(const double *m, struct dec *d)
{
    double r[3][3], tr;
    int i;
    for (i = 0; i < 3; i++) {
        double l = sqrt(m[4 * i] * m[4 * i] + m[4 * i + 1] * m[4 * i + 1] + m[4 * i + 2] * m[4 * i + 2]);
        if (l < 1e-12)
            l = 1e-12;
        d->s[i] = l;
        r[i][0] = m[4 * i] / l;
        r[i][1] = m[4 * i + 1] / l;
        r[i][2] = m[4 * i + 2] / l;
        d->t[i] = m[12 + i];
    }
    /* Gram-Schmidt: rows 0 and 1, row 2 their cross product (a mirror goes into the sign of s[2]) */
    {
        double dp = r[1][0] * r[0][0] + r[1][1] * r[0][1] + r[1][2] * r[0][2], l, c[3];
        for (i = 0; i < 3; i++)
            r[1][i] -= dp * r[0][i];
        l = sqrt(r[1][0] * r[1][0] + r[1][1] * r[1][1] + r[1][2] * r[1][2]);
        if (l < 1e-12)
            l = 1e-12;
        for (i = 0; i < 3; i++)
            r[1][i] /= l;
        c[0] = r[0][1] * r[1][2] - r[0][2] * r[1][1];
        c[1] = r[0][2] * r[1][0] - r[0][0] * r[1][2];
        c[2] = r[0][0] * r[1][1] - r[0][1] * r[1][0];
        if (c[0] * r[2][0] + c[1] * r[2][1] + c[2] * r[2][2] < 0)
            d->s[2] = -d->s[2];
        for (i = 0; i < 3; i++)
            r[2][i] = c[i];
    }
    tr = r[0][0] + r[1][1] + r[2][2];
    if (tr > 0) {
        double s = sqrt(tr + 1.0) * 2;
        d->q[0] = 0.25 * s;
        d->q[1] = (r[1][2] - r[2][1]) / s;
        d->q[2] = (r[2][0] - r[0][2]) / s;
        d->q[3] = (r[0][1] - r[1][0]) / s;
    } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
        double s = sqrt(1.0 + r[0][0] - r[1][1] - r[2][2]) * 2;
        d->q[0] = (r[1][2] - r[2][1]) / s;
        d->q[1] = 0.25 * s;
        d->q[2] = (r[1][0] + r[0][1]) / s;
        d->q[3] = (r[2][0] + r[0][2]) / s;
    } else if (r[1][1] > r[2][2]) {
        double s = sqrt(1.0 + r[1][1] - r[0][0] - r[2][2]) * 2;
        d->q[0] = (r[2][0] - r[0][2]) / s;
        d->q[1] = (r[1][0] + r[0][1]) / s;
        d->q[2] = 0.25 * s;
        d->q[3] = (r[2][1] + r[1][2]) / s;
    } else {
        double s = sqrt(1.0 + r[2][2] - r[0][0] - r[1][1]) * 2;
        d->q[0] = (r[0][1] - r[1][0]) / s;
        d->q[1] = (r[2][0] + r[0][2]) / s;
        d->q[2] = (r[2][1] + r[1][2]) / s;
        d->q[3] = 0.25 * s;
    }
}

static void compose(const struct dec *d, double *m)
{
    double w = d->q[0], x = d->q[1], y = d->q[2], z = d->q[3], r[3][3];
    int i;
    /* the inverse of decompose's conversion (r[i][j] row i of the rotation) */
    r[0][0] = 1 - 2 * (y * y + z * z);
    r[0][1] = 2 * (x * y + w * z);
    r[0][2] = 2 * (x * z - w * y);
    r[1][0] = 2 * (x * y - w * z);
    r[1][1] = 1 - 2 * (x * x + z * z);
    r[1][2] = 2 * (y * z + w * x);
    r[2][0] = 2 * (x * z + w * y);
    r[2][1] = 2 * (y * z - w * x);
    r[2][2] = 1 - 2 * (x * x + y * y);
    for (i = 0; i < 3; i++) {
        m[4 * i] = r[i][0] * d->s[i];
        m[4 * i + 1] = r[i][1] * d->s[i];
        m[4 * i + 2] = r[i][2] * d->s[i];
        m[4 * i + 3] = 0;
        m[12 + i] = d->t[i];
    }
    m[15] = 1;
}

/* the rotation between two affine matrices, degrees */
static double rot_deg(const double *a, const double *b)
{
    struct dec da, db;
    double dp;
    decompose(a, &da);
    decompose(b, &db);
    dp = fabs(da.q[0] * db.q[0] + da.q[1] * db.q[1] + da.q[2] * db.q[2] + da.q[3] * db.q[3]);
    if (dp > 1)
        dp = 1;
    return 2 * acos(dp) * 180.0 / M_PI;
}

static void blend(const double *a, const double *b, double t, double *o)
{
    struct dec da, db, dr;
    double dp, th, sa, sb;
    int i;
    decompose(a, &da);
    decompose(b, &db);
    dp = da.q[0] * db.q[0] + da.q[1] * db.q[1] + da.q[2] * db.q[2] + da.q[3] * db.q[3];
    if (dp < 0) {
        for (i = 0; i < 4; i++)
            db.q[i] = -db.q[i];
        dp = -dp;
    }
    if (dp > 0.9995) {
        sa = 1 - t;
        sb = t;
    } else {
        th = acos(dp);
        sa = sin((1 - t) * th) / sin(th);
        sb = sin(t * th) / sin(th);
    }
    {
        double l = 0;
        for (i = 0; i < 4; i++) {
            dr.q[i] = sa * da.q[i] + sb * db.q[i];
            l += dr.q[i] * dr.q[i];
        }
        l = sqrt(l);
        for (i = 0; i < 4; i++)
            dr.q[i] /= l;
    }
    for (i = 0; i < 3; i++) {
        dr.s[i] = da.s[i] + (db.s[i] - da.s[i]) * t;
        dr.t[i] = da.t[i] + (db.t[i] - da.t[i]) * t;
    }
    compose(&dr, o);
}

/* the camera between two views: the inverse views (eye, orientation) blended, inverted back */
static int blend_view(const double *va, const double *vb, double t, double *o)
{
    double ia[16], ib[16], ic[16];
    if (!inv_affine(va, ia) || !inv_affine(vb, ib))
        return 0;
    blend(ia, ib, t, ic);
    return inv_affine(ic, o);
}

/* ---- slots ---- */
static int slot_init(struct slot *s)
{
    void *m = mmap(NULL, RD_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED)
        return 0;
    s->rdram = (uint8_t *)m;
    if (g_ident)
        memset(s->rdram, 0xa5, RD_SIZE);        /* the poison an unmarked read finds; without the check a slot costs only what it holds */
    s->mark = (uint8_t *)calloc(NBLK / 8, 1);
    s->tmark = (uint8_t *)calloc(NBLK / 8, 1);
    s->blocks = (uint32_t *)malloc(NBLK * sizeof(uint32_t));
    s->tex = (uint32_t *)malloc(NBLK * sizeof(uint32_t));
    s->r.u = (struct unit *)malloc(MAXU * sizeof(struct unit));
    return s->mark && s->tmark && s->blocks && s->tex && s->r.u;
}

static void *worker(void *arg);

void itp_init(void)
{
    static int done;
    const char *e;
    int i;
    if (done)
        return;
    done = 1;
    e = getenv("N64_INTERP");
    if (!e || e[0] != '1')
        return;
    g_ident = (e = getenv("N64_INTERP_IDENT")) && e[0] == '1';
    path_trace = getenv("N64_INTERP_CONTROL") && getenv("N64_P2_PATH_TRACE");
    path_lock = path_trace && !g_ident && getenv("N64_P2_CULL_CURRENT") && getenv("N64_P2_FRACTION");
    /* Identity and the camera-only diagnostic must replay their original paths. */
    e = getenv("N64_INTERP_CONTROL") ? getenv("N64_P2_REPLAY_CULLS") : NULL;
    replay_culls = !g_ident && !path_lock && (!e || *e != '0');
    path_enabled = replay_culls || path_trace;
    if (g_ident)
        g_t = 1.0;
    for (i = 0; i < NSLOT; i++)
        if (!slot_init(&g_slot[i])) {
            armlet_log(ITP_INFO, "interp: no memory for the snapshot slots: off");
            return;
        }
    w_dx.cpu = hle_dx_cpu_new();
    w_dx.dmem = (uint32_t *)calloc(1024, 4);
    w_dx.imem = (uint32_t *)calloc(1024, 4);
    w_dx.st.keep = 8u << 20;
    w_dx.st.plain = !g_ident;    /* the identity check compares it */
    w_prev = (struct unit *)malloc(MAXU * sizeof(struct unit));
    w_cur_units = NULL;
    if (!w_dx.cpu || !w_dx.dmem || !w_dx.imem || !w_prev || pthread_create(&w_th, NULL, worker, NULL)) {
        armlet_log(ITP_INFO, "interp: worker not started: off");
        return;
    }
    /* The worker's replays go through the same front-ends as the real tasks, which share their statics: the real tasks must
     * take the front-end lock too (off unless a validator turned it on; armlet_det waits for a replay rather than going to
     * the JIT, so the emulation stays the same). */
    armlet_hle_fe_enable(1);
    g_init_ok = 1;
    itp_on = 1;
    armlet_log(ITP_INFO, "interp: on (P2 developer build): t %.2f%s", g_t, g_ident ? ", identity check (N64_INTERP_IDENT=1)" : "");
}

int itp_started(void)
{
    return g_init_ok;
}

void itp_pause(int pause)
{
    if (!g_init_ok || itp_on == !pause)
        return;
    itp_on = 1;
    itp_reset(pause ? "paused by the display" : "taken up again by the display");
    itp_on = !pause;
}

void itp_reset(const char *why)
{
    if (!itp_on)
        return;
    atomic_fetch_add(&g_gen, 1);
    /* A pending worker can still finish. Its sequence must never match after a reset. */
    for (unsigned j = 0; j < 8; ++j)
        atomic_store(&g_real_seq[j], 0);
    atomic_fetch_add(&s_resets, 1);
    armlet_log(ITP_INFO, "interp: history reset (%s)", why ? why : "?");
}

/* ---- recording (emulation thread) ---- */
static inline void mark_blk(struct slot *s, uint32_t b)
{
    if (s->mark[b >> 3] & (1u << (b & 7)))
        return;
    s->mark[b >> 3] |= (uint8_t)(1u << (b & 7));
    s->blocks[s->nblocks++] = b;
}

static const uint8_t *w_mark;   /* the replayed slot's marks (under the front-end lock) */
int itp_shadow_has(uint32_t addr)
{
    const uint32_t b = (addr & 0x7fffff) / BLK;
    return w_mark && w_mark[b >> 3] >> (b & 7) & 1;
}

static const uint8_t *g_live;   /* the live RDRAM (prsp_native_view) */

void itp_mark(uint32_t addr, uint32_t len)
{
    struct slot *s = g_fill;
    uint32_t a, e, b;
    if (!s || !len)
        return;
    a = addr & 0x7fffff;
    e = a + len;
    if (e > RD_SIZE)
        e = RD_SIZE;
    for (b = a / BLK; b * BLK < e; b++) {
        if (s->mark[b >> 3] & (1u << (b & 7)))
            continue;
        mark_blk(s, b);
        memcpy(s->rdram + b * BLK, g_live + b * BLK, BLK);
    }
}

static void tex_mark(uint32_t addr, uint32_t len)
{
    struct slot *s = g_fill;
    uint32_t a, e, b;
    if (!s || !len)
        return;
    if (len > 0x40000)
        len = 0x40000;
    a = addr & 0x7fffff;
    e = a + len + BLK;
    if (e > RD_SIZE)
        e = RD_SIZE;
    for (b = a / BLK; b * BLK < e; b++) {
        if (!(s->mark[b >> 3] & (1u << (b & 7)))) {
            mark_blk(s, b);
            memcpy(s->rdram + b * BLK, g_live + b * BLK, BLK);
        }
        if (!(s->tmark[b >> 3] & (1u << (b & 7)))) {
            s->tmark[b >> 3] |= (uint8_t)(1u << (b & 7));
            s->tex[s->ntex++] = b;
        }
    }
}

void itp_task_begin(int fresh_gfx, uint32_t sp_pc)
{
    struct slot *s = NULL;
    PrspNativeView v;
    int i, expect = 0;
    g_fill = NULL;
    itp_live = 0;
    if (!itp_on || !fresh_gfx)
        return;
    for (i = 0; i < NSLOT; i++)
        if (atomic_compare_exchange_strong(&g_slot[i].state, &expect, 1)) {
            s = &g_slot[i];
            break;
        } else
            expect = 0;
    if (!s) {
        atomic_fetch_add(&s_no_slot, 1);
        return;
    }
    prsp_native_view(&v);
    g_live = (const uint8_t *)v.rdram;
    prsp_native_save(&s->s0);
    s->s0.pc = sp_pc & 0xfff;
    /* the blocks of the slot's last use: poisoned again (ident) or just unmarked */
    for (i = 0; i < (int)s->nblocks; i++) {
        uint32_t b = s->blocks[i];
        s->mark[b >> 3] = 0;
        if (g_ident)
            memset(s->rdram + b * BLK, 0xa5, BLK);
    }
    for (i = 0; i < (int)s->ntex; i++)
        s->tmark[s->tex[i] >> 3] = 0;
    s->nblocks = s->ntex = 0;
    s->r.n = s->r.overflow = s->r.ncimg = s->r.nclip = 0;
    s->r.nproj = 0;
    s->real_n = 0;
    s->uc = NULL;
    s->gen = atomic_load(&g_gen);
    s->scissor = itp_scissor();
    itp_tex_begin(s->gen);
    s->path_n = 0;
    s->has_wide = 0;
    g_fill = s;
    r_comb = r_oml = r_omh = r_geom = r_tex = r_timg = 0;
    r_mvw = 0;
    r_cimg = 0;
    r_cur = NULL;
    r_raw_n = 0;
    itp_live = 1;
    /* the task header's ranges: the boot's microcode DMAs, the matrix stack (a pop may read what an earlier task pushed) */
    {
        const uint32_t *dm = s->s0.dmem;
        itp_mark(dm[0xfc8 >> 2], dm[0xfcc >> 2]);       /* boot */
        itp_mark(dm[0xfd0 >> 2], 0x1000);              /* ucode text */
        itp_mark(dm[0xfd8 >> 2], dm[0xfdc >> 2] ? dm[0xfdc >> 2] : 0x800);     /* ucode data */
        itp_mark(dm[0xfe0 >> 2], dm[0xfe4 >> 2] ? dm[0xfe4 >> 2] : 0x400);     /* the matrix stack */
        itp_mark(dm[0xff0 >> 2], 0x140);               /* the display list's first block */
    }
}

void itp_wide_begin(void)
{
    if (g_fill)
        g_fill->has_wide = armlet_wide_replay_take(&g_fill->wide);
}

void itp_rec_restart(void)
{
    if (!g_fill)
        return;
    g_fill->r.n = g_fill->r.ncimg = g_fill->r.nclip = 0;
    r_comb = r_oml = r_omh = r_geom = r_tex = r_timg = 0;
    r_mvw = 0;
    r_cimg = 0;
    r_cur = NULL;
}

void itp_rec_vtx(uint32_t cmd_addr, uint32_t vsrc, unsigned nv, const double mv[16], const double pj[16])
{
    struct slot *s = g_fill;
    struct unit *u;
    if (!s)
        return;
    if (s->r.n >= MAXU) {
        s->r.overflow = 1;
        r_cur = NULL;
        return;
    }
    u = &s->r.u[s->r.n++];
    u->k0 = cmd_addr;
    u->vsrc = vsrc;
    u->nv = nv;
    u->tris = 0;
    u->shape = 0;
    u->state = 0;
    u->mvw = r_mvw;
    u->cimg = r_cimg;
    u->hw = 1;
    memcpy(u->mv, mv, sizeof(u->mv));
    memcpy(u->pj, pj, sizeof(u->pj));
    r_cur = u;
}

void itp_rec_shape(void)
{
    if (g_fill && r_cur)
        r_cur->shape = 1;
}

void itp_rec_cmd(unsigned kind, uint32_t a, uint32_t b, uint64_t hash)
{
    struct slot *s = g_fill;
    if (!s)
        return;
    switch (kind) {
    case ITP_K_MTX_LOAD:
        r_mvw = hash;
        break;
    case ITP_K_MTX_MUL:
    case ITP_K_POP:
        r_mvw = 0;
        break;
    case ITP_K_TRI:
        if (r_cur) {
            if (!r_cur->tris) {
                uint64_t h = 0xcbf29ce484222325ull;
                h = fnv(h, r_comb);
                h = fnv(h, r_oml);
                h = fnv(h, r_omh);
                h = fnv(h, r_geom);
                h = fnv(h, r_timg);
                h = fnv(h, r_tex);
                r_cur->state = h;
            }
            r_cur->tris += a;
        }
        break;
    case ITP_K_STATE:          /* a: which (0 combine, 1 oml, 2 omh, 3 geom set, 4 geom clear, 5 texture), b / hash: the value */
        switch (a) {
        case 0: r_comb = hash; break;
        case 1:
        case 2: {               /* set other mode: the field (shift, length in w0) replaced, as P0's matcher keeps it */
            uint32_t sh = (b >> 8) & 31, ln = b & 31;
            uint64_t msk = (((uint64_t)1 << ln) - 1) << sh;
            uint64_t *om = a == 1 ? &r_oml : &r_omh;
            *om = (*om & ~msk) | (uint32_t)hash;
            break;
        }
        case 3: r_geom |= b; break;
        case 4: r_geom &= ~(uint64_t)b; break;
        case 5: r_tex = hash; break;
        }
        break;
    case ITP_K_TIMG:
        r_timg = a;
        break;
    case ITP_K_CIMG:
        a &= 0xffffff;      /* as the RDP takes it: Pokemon Snap sends 803da800, and the VI's origin has no such bits */
        r_cimg = a;
        if (s->r.ncimg < 8) {
            s->r.cimg[s->r.ncimg] = a;
            s->r.cimg_fmt[s->r.ncimg++] = b;
        }
        break;
    case ITP_K_PROJ:
        break;
    case ITP_K_CLIP:
        if (s->r.nclip < MAXCLIP) {
            s->r.clip[s->r.nclip][0] = a;
            s->r.clip[s->r.nclip][1] = b;
        }
        s->r.nclip++;
        break;
    }
}

/* the real task's RDP words: texture loads mark the blocks the second RDP reads; ident keeps the stream */
void itp_rdp_words(const uint32_t *w, unsigned n)
{
    unsigned op;
    if (!g_fill || n < 2)
        return;
    if (g_ident) {
        unsigned i;
        for (i = 0; i < n; i++) {
            if (r_raw_n + 4 > r_raw_cap) {
                r_raw_cap = r_raw_cap ? r_raw_cap * 2 : 1u << 20;
                r_raw = (uint8_t *)realloc(r_raw, r_raw_cap);
                if (!r_raw)
                    abort();
            }
            r_raw[r_raw_n++] = (uint8_t)(w[i] >> 24);
            r_raw[r_raw_n++] = (uint8_t)(w[i] >> 16);
            r_raw[r_raw_n++] = (uint8_t)(w[i] >> 8);
            r_raw[r_raw_n++] = (uint8_t)w[i];
        }
    }
    op = (w[0] >> 24) & 0x3f;
    switch (op) {
    case 0x3d:                  /* set texture image */
        t_addr = w[1] & 0xffffff;
        t_siz = (w[0] >> 19) & 3;
        t_w = (w[0] & 0x3ff) + 1;
        break;
    case 0x34:                  /* load tile */
    case 0x30: {                /* load TLUT */
        uint32_t tl = (w[0] & 0xfff) >> 2, th = (w[1] & 0xfff) >> 2, row = (t_w << t_siz) >> 1;
        if (th < tl)
            th = tl;
        uint32_t length = (th - tl + 1) * row;
        /* The texture image width is the row stride. A palette load can
           specify width 1 but read 256 entries in its only row. */
        if (t_siz && getenv("N64_P2_TEX_SPAN")) {
            const uint32_t sl = (w[0] >> 14) & 1023, sh = (w[1] >> 14) & 1023;
            const uint32_t pixels = ((sh - sl) & 4095) + 1;
            const uint32_t last = ((th - tl) * t_w + sl + pixels) << (t_siz - 1);
            if (last > length) {
                static unsigned logged[2];
                if (!logged[op == 0x30]++)
                    armlet_log(ITP_INFO, "interp: texture span op=%x stride=%u previous=%u extended=%u",
                               op, row, length, last);
                length = last;
            }
        }
        tex_mark(t_addr + tl * row, length);
        break;
    }
    case 0x33: {                /* load block */
        uint32_t sl = (w[0] >> 12) & 0xfff, tl = w[0] & 0xfff, sh = (w[1] >> 12) & 0xfff, siz = t_siz ? t_siz : 1;
        if (sh < sl)
            sh = sl;
        tex_mark(t_addr + (((tl * t_w + sl) << siz) >> 1), ((sh - sl + 1) << siz) >> 1);
        break;
    }
    }
}

static _Atomic int s_hold;
void itp_choose_hold(int hold)
{
    atomic_store(&s_hold, hold);
}

int itp_nohold(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("N64_INTERP_NOHOLD");
        v = e && e[0] == '1' && !g_ident;
    }
    return v && !atomic_load(&s_hold);
}

static struct slot *g_pending;
/* A picture drawn by two tasks (Paper Mario: one clears and draws a flat layer, the next the scene, into the same image). A flat
 * task waits here for the next one. A scene into its image takes it along: its commands go in front of the scene's in every
 * generated picture, and the scene's history is the scene before it. Anything else, and it was a picture of its own. */
static struct slot *g_pre[MAXPART];     /* flat tasks waiting for their scene */
static uint32_t g_pre_cimg[MAXPART];
static unsigned g_npre;
static struct slot *g_scene;            /* a scene waiting for its tail: only in a game whose last picture had one */
static unsigned g_tails, g_tails_due;   /* tasks with no target since the last scene, and how many the picture before it had */
static _Atomic uint64_t s_two;
static int two_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("N64_P2_TWO_TASKS");
        v = !(e && e[0] == '0');
    }
    return v && !g_ident;
}
static int pj_flat(const double *pj);
static int rec_flat(const struct rec *r)
{
    unsigned i;
    for (i = 0; i < r->n; i++) {
        const struct unit *u = &r->u[i];
        if (u->tris && (!pj_flat(u->pj) || fabs(u->mv[3]) + fabs(u->mv[7]) + fabs(u->mv[11]) > 1e-6))
            return 0;           /* (a perspective the CPU multiplied into the model matrix counts too) */
    }
    return 1;
}
/* A flat task that draws only into targets at most half as wide as the last scene's makes a texture (Jet Force Gemini and Mickey's Speedway draw each
 * shadow, 64 wide, in a task of its own), not a picture: it is no part of the next one and does not end the history. The scene reads the texture
 * from its own copy of RDRAM. */
static unsigned g_scene_w, g_side;
static int side_picture(const struct rec *r)
{
    unsigned i;
    if (!two_on() || !g_scene_w || !r->ncimg || r->ncimg > 8)
        return 0;
    for (i = 0; i < r->ncimg; i++)
        if (((r->cimg_fmt[i] & 0x3ff) + 1) * 2 > g_scene_w)
            return 0;
    return rec_flat(r);
}
static void let_go(struct slot *s)
{
    unsigned i;
    for (i = 0; i < s->npre; i++)
        atomic_store(&s->pre[i]->state, 0);
    for (i = 0; i < s->ntail; i++)
        atomic_store(&s->tail[i]->state, 0);
    s->npre = s->ntail = 0;
    atomic_store(&s->state, 0);
}
/* A picture whose tasks have all been recorded, for the worker. */
static void queue(struct slot *s)
{
    static struct itp_history history;
    s->previous = itp_link(&history, s->gen, s->after, s->seq, s->last);
    pthread_mutex_lock(&w_mx);
    if (g_pending) {
        let_go(g_pending);         /* the worker is behind: the older one is dropped */
        atomic_fetch_add(&s_dropped_busy, 1);
    }
    atomic_store(&s->state, 2);
    g_pending = s;
    pthread_cond_signal(&w_cv);
    pthread_mutex_unlock(&w_mx);
}
static uint32_t g_real_bytes[8];
static uint32_t g_real_cimg[8];  /* the colour images real tasks drew last, and which task (the present matches the generated frame to it) */
uint64_t itp_real_seq_for(uint32_t addr)
{
    unsigned j;
    for (j = 0; j < 8; j++)
        if (g_real_cimg[j] == addr)
            return atomic_load(&g_real_seq[j]);
    return 0;
}

uint64_t itp_real_at(uint32_t origin, uint32_t *addr)
{
    unsigned j, best = 8;
    for (j = 0; j < 8; j++)
        if (g_real_cimg[j] && origin >= g_real_cimg[j] && origin - g_real_cimg[j] < g_real_bytes[j] * 480 &&
            (best == 8 || g_real_cimg[j] > g_real_cimg[best]))
            best = j;
    if (best == 8)
        return 0;
    *addr = g_real_cimg[best];
    return atomic_load(&g_real_seq[best]);
}

/* the tasks a front-end gave up, counted by its reason */
static void note_declined(const char *why)
{
    static struct { char why[72]; unsigned n; } r[8];
    unsigned i;
    for (i = 0; i < 8 && r[i].n && strncmp(r[i].why, why, sizeof(r[i].why) - 1); i++)
        ;
    if (i == 8)
        return;
    if (!r[i].n)
        snprintf(r[i].why, sizeof(r[i].why), "%s", why);
    if (++r[i].n == 1 || r[i].n % 200 == 0)
        armlet_log(ITP_INFO, "interp: declined by the front-end: %u x \"%s\" (ucode %08x%08x)", r[i].n, r[i].why,
                   (unsigned)(itr_offer_id >> 32), (unsigned)itr_offer_id);
}

void itp_task_end(int native, const char *why)
{
    struct slot *s = g_fill;
    g_fill = NULL;
    itp_live = 0;
    if (!s)
        return;
    atomic_fetch_add(&s_tasks, 1);
    s->uc = native ? armlet_hle_find(itr_offer_id) : NULL;
    if (!native || !s->uc || s->r.overflow) {
        static unsigned jit, over;
        unsigned n = native ? ++over : ++jit;
        itp_tex_end(0);
        atomic_store(&s->state, 0);
        atomic_fetch_add(&g_gen, 1);
        for (unsigned j = 0; j < 8; ++j)
            atomic_store(&g_real_seq[j], 0);
        atomic_fetch_add(&s_resets, 1);
        if (n <= 2 || n % 200 == 0)
            armlet_log(ITP_INFO, "interp: not recorded, %s: %u (ucode %08x%08x)", native ? "overflow" : "task on the JIT", n,
                       (unsigned)(itr_offer_id >> 32), (unsigned)itr_offer_id);
        if (!native && why)
            note_declined(why);
        return;
    }
    if (side_picture(&s->r)) {
        unsigned n = ++g_side;
        itp_tex_end(0);
        atomic_store(&s->state, 0);
        if (n == 1 || n == 100 || n % 2000 == 0)
            armlet_log(ITP_INFO, "interp: small pictures drawn on the side (shadows and the like), not the screen's: %u", n);
        return;
    }
    s->seq = ++g_seq;
    s->after = s->seq - 1;
    s->last = s->seq;
    itp_tex_end(s->seq);
    s->npre = s->ntail = 0;
    {
        unsigned i, j;
        for (i = 0; i < s->r.ncimg; i++) {
            for (j = 0; j < 8 && g_real_cimg[j] && g_real_cimg[j] != s->r.cimg[i]; j++)
                ;
            if (j == 8)
                j = (unsigned)(s->seq % 8);
            g_real_cimg[j] = s->r.cimg[i];
            g_real_bytes[j] = (((s->r.cimg_fmt[i] & 0x3ff) + 1) << ((s->r.cimg_fmt[i] >> 19) & 3)) >> 1;
            atomic_store(&g_real_seq[j], s->seq);
        }
    }
    if (g_ident) {
        size_t i;
        hle_stream_reset(&r_rs, s->uc);
        for (i = 0; i < r_raw_n; i++) {
            struct hle_stream *q = &r_rs;
            uint8_t byte = r_raw[i];
            if (q->cmd_pos == q->cmd_end) {
                unsigned op = byte & 0x3f;
                q->cmd_pos = 0;
                q->cmd_end = q->size ? q->size(byte) : hle_rdp_cmd_size(op);
                q->ignore_from = hle_rdp_w1_ignored(op) ? 4 : ~0u;
            }
            if (q->cmd_pos >= q->ignore_from && q->cmd_pos < q->ignore_from + 4)
                byte = 0;
            q->cmd_pos++;
            if (s->real_n == s->real_cap) {
                s->real_cap = s->real_cap ? s->real_cap * 2 : 1u << 20;
                s->real = (uint8_t *)realloc(s->real, s->real_cap);
                if (!s->real)
                    abort();
            }
            s->real[s->real_n++] = byte;
        }
    }
    atomic_fetch_add(&s_copy_bytes, (uint64_t)s->nblocks * BLK);
    if (!two_on()) {
        queue(s);
        return;
    }
    if (!s->r.ncimg) {                          /* it draws on where the task before it stopped */
        ++g_tails;
        if (g_scene && g_scene->gen == s->gen && g_scene->last == s->seq - 1 && g_scene->ntail < ITP_MAX_TAIL) {
            g_scene->tail[g_scene->ntail++] = s;
            g_scene->last = s->seq;
            if (g_tails >= g_tails_due) {
                struct slot *whole = g_scene;
                g_scene = NULL;
                queue(whole);
            }
        } else
            atomic_store(&s->state, 0);         /* not expected: the next picture waits for its own */
        return;
    }
    if (g_scene) {                              /* fewer than the last one had */
        struct slot *whole = g_scene;
        g_scene = NULL;
        queue(whole);
    }
    if (rec_flat(&s->r)) {
        if (g_npre == MAXPART) {                /* flat ones in a row: the first was a picture */
            struct slot *first = g_pre[0];
            memmove(g_pre, g_pre + 1, sizeof(g_pre) - sizeof(g_pre[0]));
            memmove(g_pre_cimg, g_pre_cimg + 1, sizeof(g_pre_cimg) - sizeof(g_pre_cimg[0]));
            --g_npre;
            queue(first);
        }
        g_pre[g_npre] = s;
        g_pre_cimg[g_npre++] = r_cimg;
        return;
    }
    {
        unsigned i, j;
        for (i = 0; i < g_npre; i++) {
            struct slot *pre = g_pre[i];
            for (j = 0; j < s->r.ncimg && s->r.cimg[j] != g_pre_cimg[i]; j++)
                ;
            if (j < s->r.ncimg && pre->gen == s->gen) {
                if (!s->npre)
                    s->after = pre->seq - 1;
                s->pre[s->npre++] = pre;
            } else
                atomic_store(&pre->state, 0);   /* a picture of its own; the numbers end the history */
        }
        g_npre = 0;
        s->cimg = r_cimg;
        g_scene_w = (s->r.cimg_fmt[s->r.ncimg - 1] & 0x3ff) + 1;
        g_tails_due = g_tails;
        g_tails = 0;
        if (g_tails_due)
            g_scene = s;
        else
            queue(s);
    }
}

/* ---- worker ---- */
/* Many games keep the camera in the projection (P1 = camera x lens) and only model matrices in the modelview. Such a matrix splits exactly:
 * column 3 is the camera's z axis (times -1 and guPerspective's scale), columns 0 and 1 its x and y axes times the lens' two scales, column 2 the
 * z axis times the depth scale plus the depth offset. The camera then blends as a camera (turn and position) and the lens as five numbers. */
struct lens { double x, y, z, off, w, sx, sy; };     /* sx, sy: the lens is off centre, columns 0 and 1 carry that much of the z axis */
#define MAXPJ 8
static int pj_camera;                           /* this frame's camera is in the projection (N64_P2_LENS=0 turns the rule off) */
static double cur_pj[MAXPJ][16], prev_pj[MAXPJ][16], sub_pj[MAXPJ][16];
static unsigned cur_npj, prev_npj;
static signed char pj_of[MAXU];
static uint64_t st_lens, st_lens_blend, st_lens_cut;

static int lens_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("N64_P2_LENS");
        v = !(e && e[0] == '0');
    }
    return v;
}

static int shift_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("N64_P2_LENS_SHIFT");
        v = !(e && e[0] == '0');
    }
    return v;
}

static int split_pj(const double *m, double *v, struct lens *l)
{
    double n[3] = { 0, 0, 0 }, d01 = 0, d02 = 0, d12 = 0;
    const int col[3] = { 0, 1, 3 };
    int i, j;
    for (j = 0; j < 3; j++) {
        for (i = 0; i < 3; i++)
            n[j] += m[4 * i + col[j]] * m[4 * i + col[j]];
        n[j] = sqrt(n[j]);
        if (!(n[j] > 1e-5) || !isfinite(n[j]))
            return 0;
    }
    l->x = n[0];
    l->y = n[1];
    l->w = -n[2];
    for (i = 0; i < 4; i++) {
        v[4 * i] = m[4 * i] / l->x;
        v[4 * i + 1] = m[4 * i + 1] / l->y;
        v[4 * i + 2] = m[4 * i + 3] / l->w;
        v[4 * i + 3] = i == 3;
    }
    for (i = 0; i < 3; i++) {
        d01 += v[4 * i] * v[4 * i + 1];
        d02 += v[4 * i] * v[4 * i + 2];
        d12 += v[4 * i + 1] * v[4 * i + 2];
    }
    l->sx = l->sy = 0;
    if (shift_on() && (fabs(d02) > 0.02 || fabs(d12) > 0.02) && fabs(d02) < 0.7 && fabs(d12) < 0.7) {
        /* the picture's centre is not the camera's (F-Zero X looks from a shifted window): the part along the z axis is the lens' */
        l->sx = d02 * n[0];
        l->sy = d12 * n[1];
        l->x = sqrt(n[0] * n[0] - l->sx * l->sx);
        l->y = sqrt(n[1] * n[1] - l->sy * l->sy);
        d01 = d02 = d12 = 0;
        for (i = 0; i < 4; i++) {
            v[4 * i] = (m[4 * i] - l->sx * v[4 * i + 2]) / l->x;
            v[4 * i + 1] = (m[4 * i + 1] - l->sy * v[4 * i + 2]) / l->y;
        }
        for (i = 0; i < 3; i++)
            d01 += v[4 * i] * v[4 * i + 1];
    }
    if (fabs(d01) > 0.02 || fabs(d02) > 0.02 || fabs(d12) > 0.02)
        return 0;                               /* sheared: not a camera and a lens */
    if (det3(v) < 0) {
        l->x = -l->x;
        for (i = 0; i < 4; i++)
            v[4 * i] = -v[4 * i];
    }
    l->z = m[2] * v[2] + m[6] * v[6] + m[10] * v[10];
    l->off = m[14] - l->z * v[14];
    return 1;
}

static int pj_has_camera(const double *m)
{
    return fabs(m[3]) + fabs(m[7]) + fabs(m[15]) > 1e-4;
}

/* the distinct perspective projections of a frame in draw order; the first is the scene's */
static unsigned list_pj(const struct unit *u, unsigned n, double out[MAXPJ][16], signed char *of)
{
    unsigned i, k, c = 0;
    for (i = 0; i < n; i++) {
        if (of)
            of[i] = -1;
        if (fabs(u[i].pj[15]) > 0.5 && fabs(u[i].pj[11]) + fabs(u[i].pj[3]) + fabs(u[i].pj[7]) < 1e-6)
            continue;
        for (k = c; k-- > 0;)
            if (!memcmp(out[k], u[i].pj, sizeof(out[k])))
                break;
        if (k == ~0u) {
            if (c == MAXPJ)
                continue;
            k = c++;
            memcpy(out[k], u[i].pj, sizeof(out[k]));
        }
        if (of)
            of[i] = (signed char)k;
    }
    return c;
}

/* 0: the same shot; else scene_cut's reasons */
static int lens_cut(const double *a, const double *b)
{
    double va[16], vb[16], ia[16], ib[16], d = 0;
    struct lens la, lb;
    int i;
    if (!split_pj(a, va, &la) || !split_pj(b, vb, &lb))
        return 4;
    if (rot_deg(va, vb) > 60)
        return 2;
    if (!inv_affine(va, ia) || !inv_affine(vb, ib))
        return 3;
    for (i = 0; i < 3; i++)
        d += (ia[12 + i] - ib[12 + i]) * (ia[12 + i] - ib[12 + i]);
    if (sqrt(d) > 2000)
        return 3;
    if (fabs(lb.y / lb.x - la.y / la.x) > 0.05 * fabs(la.y / la.x))
        return 4;
    return fabs(la.x / lb.x - 1) > 0.25 ? 5 : 0;
}

static void blend_projections(double t)
{
    unsigned k;
    for (k = 0; k < cur_npj; k++) {
        double va[16], vb[16], v[16];
        const double *a = k < prev_npj ? prev_pj[k] : NULL, *b = cur_pj[k];
        struct lens la, lb, l;
        int i;
        memcpy(sub_pj[k], b, sizeof(sub_pj[k]));
        if (!a || !memcmp(a, b, sizeof(sub_pj[k])) || lens_cut(a, b) || !split_pj(a, va, &la) || !split_pj(b, vb, &lb) || !blend_view(va, vb, t, v))
            continue;
        l.x = la.x + (lb.x - la.x) * t;
        l.y = la.y + (lb.y - la.y) * t;
        l.z = la.z + (lb.z - la.z) * t;
        l.w = la.w + (lb.w - la.w) * t;
        l.off = la.off + (lb.off - la.off) * t;
        l.sx = la.sx + (lb.sx - la.sx) * t;
        l.sy = la.sy + (lb.sy - la.sy) * t;
        for (i = 0; i < 4; i++) {
            sub_pj[k][4 * i] = v[4 * i] * l.x + v[4 * i + 2] * l.sx;
            sub_pj[k][4 * i + 1] = v[4 * i + 1] * l.y + v[4 * i + 2] * l.sy;
            sub_pj[k][4 * i + 2] = v[4 * i + 2] * l.z + (i == 3 ? l.off : 0);
            sub_pj[k][4 * i + 3] = v[4 * i + 2] * l.w;
        }
        st_lens_blend++;
    }
}

static void derive(struct unit *u, const double *vinv)
{
    double c[4], mp[16];
    int i;
    u->ortho = fabs(u->pj[15]) > 0.5 && fabs(u->pj[11]) < 1e-6 && fabs(u->pj[3]) + fabs(u->pj[7]) < 1e-6;
    u->eye_z = u->mv[14];
    u->det = det3(u->mv);
    mmul(u->mv, u->pj, mp);
    for (i = 0; i < 4; i++)
        c[i] = mp[12 + i];
    if (pj_camera && !u->ortho)
        u->eye_z = c[3] / sqrt(u->pj[3] * u->pj[3] + u->pj[7] * u->pj[7] + u->pj[11] * u->pj[11]);     /* the depth along the camera's own axis */
    if (fabs(c[3]) > 1e-6) {
        u->scr[0] = c[0] / c[3];
        u->scr[1] = c[1] / c[3];
    } else
        u->scr[0] = u->scr[1] = 0;
    if (vinv) {
        mmul(u->mv, vinv, u->model);
        for (i = 0; i < 3; i++)
            u->world[i] = u->model[12 + i];
    }
    u->used = 0;
}

static double pair_cost(const struct unit *a, const struct unit *b)
{
    double za = fabs(a->eye_z) > 50 ? fabs(a->eye_z) : 50, d = 0;
    int i;
    for (i = 0; i < 3; i++)
        d += (a->world[i] - b->world[i]) * (a->world[i] - b->world[i]);
    return sqrt(d) / za;
}

/* A modelview can carry its scale in w (SM64 hacks with worlds past 32768 units: m[15] = 0.375, the rows and the translation scaled alike).
 * The same place with w = 1 is the matrix over m[15]: everything below works on that, itp_shadow_vtx multiplies it back. */
static void unit_w(struct unit *u)
{
    const double w = u->mv[15];
    if (w == 1 || fabs(w) < 1e-4 || fabs(u->mv[3]) + fabs(u->mv[7]) + fabs(u->mv[11]) > 1e-6)
        return;
    u->hw = w;
    for (int i = 0; i < 16; i++)
        u->mv[i] /= w;
    atomic_fetch_add(&s_own_w, 1);
}

static int find_camera(struct unit *u, unsigned n, uint64_t *cam, double *view)
{
    if (lens_on()) {
        unsigned k;
        for (k = 0; k < n && fabs(u[k].pj[15]) > 0.5 && fabs(u[k].pj[11]) + fabs(u[k].pj[3]) + fabs(u[k].pj[7]) < 1e-6; k++)
            ;
        if (k < n && pj_has_camera(u[k].pj)) {
            struct lens l;
            double v[16];
            if (split_pj(u[k].pj, v, &l)) {     /* the modelviews are the models' places in the world */
                memset(view, 0, 16 * sizeof(double));
                view[0] = view[5] = view[10] = view[15] = 1;
                *cam = 0xffffffffffffffffull;
                return 2;
            }
        }
    }
    /* the most common exactly-loaded modelview among perspective draws, at least 3 (SM64's level geometry) */
    unsigned i, j, best = 0;
    uint64_t bw = 0;
    for (i = 0; i < n; i++) {
        unsigned c = 0;
        if (!u[i].mvw || u[i].ortho)
            continue;
        /* A preceding orthographic draw was never counted as a candidate. */
        if (i && !u[i - 1].ortho && u[i].mvw == u[i - 1].mvw)
            continue;
        for (j = 0; j < n; j++)
            c += u[j].mvw == u[i].mvw && !u[j].ortho;
        if (c > best) {
            best = c;
            bw = u[i].mvw;
        }
    }
    if (best < 3)
        return 0;
    for (i = 0; i < n; i++)
        if (!u[i].ortho && u[i].mvw == bw) {
            memcpy(view, u[i].mv, 16 * sizeof(double));
            break;
        }
    *cam = bw;
    return 1;
}

static int scene_cut(const double *va, const double *vb, const double *pa, const double *pb, uint32_t fa, uint32_t fb)
{
    double ia[16], ib[16], d = 0, ra, rb;
    int i;
    if (fa != fb)
        return 1;
    if (rot_deg(va, vb) > 60)
        return 2;
    if (inv_affine(va, ia) && inv_affine(vb, ib)) {
        for (i = 0; i < 3; i++)
            d += (ia[12 + i] - ib[12 + i]) * (ia[12 + i] - ib[12 + i]);
        if (sqrt(d) > 2000)
            return 3;
    }
    if (pa && pb && pa[0] != 0 && pb[0] != 0) {
        ra = pa[5] / pa[0];
        rb = pb[5] / pb[0];
        if (fabs(ra - rb) > 0.05 * (fabs(ra) > 1e-6 ? fabs(ra) : 1e-6))
            return 4;
        if (fabs(pa[0] / pb[0] - 1) > 0.25)
            return 5;
    }
    return 0;
}

static int vsrc_in(const struct unit *u, unsigned n, uint32_t v)
{
    unsigned i;
    for (i = 0; i < n; i++)
        if (u[i].vsrc == v)
            return 1;
    return 0;
}

static uint64_t unit_key(const struct unit *u, int vsrc_shared, uint32_t cimg_ord)
{
    uint64_t h = 0xcbf29ce484222325ull;
    h = fnv(h, u->state);
    h = fnv(h, cimg_ord);
    h = fnv(h, u->nv);
    h = fnv(h, u->tris);
    h = fnv(h, vsrc_shared ? u->vsrc : 0xffffffffu);
    h = fnv(h, (uint64_t)u->ortho);
    return h;
}

/* A sprite (one quad) turning to another texture has no unit of the same state in the previous frame: matched without it, the
 * texture is the new one at the blended place. Left at its own pose under the blended camera, one that moves with the camera
 * (Mario Kart 64's racers) shakes sideways in every turn. 0: not a sprite. */
static uint64_t loose_key(const struct unit *u, int vsrc_shared, uint32_t cimg_ord)
{
    struct unit k = *u;
    if (u->nv != 4 || u->tris != 2)
        return 0;
    k.state = 0;
    return unit_key(&k, vsrc_shared, cimg_ord);
}

static int loose_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("N64_P2_SPRITE_TEX");
        on = !(e && *e == '0');
    }
    return on;
}

static int follow_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("N64_P2_FOLLOW");
        on = !(e && *e == '0');
    }
    return on;
}

static uint32_t cimg_ord(const struct rec *r, uint32_t cimg)
{
    unsigned i;
    for (i = 0; i < r->ncimg; i++)
        if (r->cimg[i] == cimg)
            return i << 24 | (r->cimg_fmt[i] & 0xfff000) >> 12;   /* the order among the task's targets and its format, not the address */
    return 0xffffffffu;
}

/* ---- flat backgrounds ----
 * The orthographic draws before a picture's first perspective one are its backdrop: a sky of tiles scrolled by the projection's
 * or the modelview's translation, or one whose corners stay and whose texture coordinates scroll. Held at the real pose they
 * stand still under a turning camera, so they are blended too. A draw is taken as the previous picture's when its state,
 * triangles, vertex positions and matrices but for the translation are the same: anything else stays as it was drawn. Flat
 * draws after the first perspective one (the HUD) are never touched. */
#define FLATMAX 128
#define FLATVTX 32
#define FLAT_TEXEL 512          /* s10.5: a texture coordinate moving 16 texels or more has wrapped round, or is another part of the sheet */
struct flat { uint32_t addr, nv, v[FLATVTX * 4]; double pos[2], step[2]; int stepped, wrote; };
static struct flat fl_cur[FLATMAX], fl_prev[FLATMAX];
static unsigned fl_n, fl_prev_n;
static double fl_pj[FLATMAX][16];
static int fl_match[FLATMAX];
static uint64_t st_own;
static uint64_t st_flat, st_flat_moved, st_flat_tex, st_flat_edge;

static int flat_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("N64_P2_FLAT");
        v = !(e && e[0] == '0');
    }
    return v && !g_ident;
}

static int pj_flat(const double *pj)
{
    return fabs(pj[15]) > 0.5 && fabs(pj[11]) < 1e-6 && fabs(pj[3]) + fabs(pj[7]) < 1e-6;
}

/* the backdrop's draws and the vertices as the game wrote them, before a replay blends any */
static void flat_take(struct slot *s)
{
    unsigned i;
    fl_n = 0;
    if (!flat_on())
        return;
    for (i = 0; i < s->r.n && i < FLATMAX && pj_flat(s->r.u[i].pj); i++) {
        const struct unit *u = &s->r.u[i];
        struct flat *f = &fl_cur[i];
        f->addr = u->vsrc & 0x7fffff;
        f->nv = !u->shape && u->nv <= FLATVTX && !(f->addr & 3) && f->addr + u->nv * 16 <= RD_SIZE ? u->nv : 0;
        f->stepped = f->wrote = 0;
        memcpy(f->v, s->rdram + f->addr, f->nv * 16);
    }
    fl_n = i;
}

static void flat_keep(void)
{
    memcpy(fl_prev, fl_cur, fl_n * sizeof(fl_cur[0]));
    fl_prev_n = fl_n;
}

static int same_but_place(const double *a, const double *b)
{
    int i;
    for (i = 0; i < 16; i++)
        if (i != 12 && i != 13 && fabs(a[i] - b[i]) > 1e-4 * (fabs(a[i]) > 1e-3 ? fabs(a[i]) : 1e-3) + 1e-9)
            return 0;
    return 1;
}

static void flat_restore(struct slot *s, struct flat *f)
{
    if (f->wrote)
        memcpy(s->rdram + f->addr, f->v, f->nv * 16);
    f->wrote = 0;
}

/* the scrolled texture coordinates of draw i, between previous draw j's and its own */
static void flat_texture(struct slot *s, unsigned i, const struct flat *p, double t)
{
    struct flat *f = &fl_cur[i];
    uint32_t v[FLATVTX * 4];
    unsigned k, moved = 0;
    int ds0 = 0, dt0 = 0;
    for (k = 0; k < f->nv; k++) {
        const uint32_t a = p->v[4 * k + 2], b = f->v[4 * k + 2];
        const int ds = (int16_t)(b >> 16) - (int16_t)(a >> 16), dt = (int16_t)b - (int16_t)a;
        if (!k) {
            ds0 = ds;
            dt0 = dt;
        }
        if (abs(ds) >= FLAT_TEXEL || abs(dt) >= FLAT_TEXEL || abs(ds - ds0) > 2 || abs(dt - dt0) > 2)
            return;                             /* not one sheet sliding */
        moved |= ds || dt;
    }
    if (!moved)
        return;
    /* the same vertices drawn again as something else later on must stay */
    for (k = fl_n; k < s->r.n; k++) {
        const uint32_t a = s->r.u[k].vsrc & 0x7fffff;
        if (a < f->addr + f->nv * 16 && f->addr < a + s->r.u[k].nv * 16)
            return;
    }
    memcpy(v, f->v, f->nv * 16);
    for (k = 0; k < f->nv; k++) {
        const uint32_t a = p->v[4 * k + 2], b = f->v[4 * k + 2];
        const int s0 = (int16_t)(a >> 16), s1 = (int16_t)(b >> 16), t0 = (int16_t)a, t1 = (int16_t)b;
        v[4 * k + 2] = (uint32_t)(uint16_t)(int16_t)lround(s0 + (s1 - s0) * t) << 16 | (uint16_t)(int16_t)lround(t0 + (t1 - t0) * t);
    }
    memcpy(s->rdram + f->addr, v, f->nv * 16);
    f->wrote = 1;
    st_flat_tex++;
}

static int flat_step_ok(const struct flat *f, const struct flat *p)
{
    int i;
    for (i = 0; i < 2; i++) {
        const double d = fabs(f->step[i]);
        /* over 10 pixels of 320 it must carry on the last picture's move: a scroll that wraps round jumps once */
        if (d > 0.5 || (d > 0.0625 && !(p->stepped && fabs(f->step[i] - p->step[i]) <= 0.0625 + 0.5 * fabs(p->step[i]))))
            return 0;
    }
    return 1;
}

static void flat_blend(struct slot *s, double t)
{
    struct unit *c = s->r.u;
    unsigned i, j, k, moved = 0;
    static uint8_t done[FLATMAX];
    if (!fl_n)
        return;
    st_flat++;
    for (i = 0; i < fl_n; i++) {
        struct flat *f = &fl_cur[i];
        const uint32_t ord = cimg_ord(&s->r, c[i].cimg);
        double m[16], best = 1e30;
        flat_restore(s, f);
        fl_match[i] = -1;
        f->stepped = 0;
        done[i] = 0;
        memcpy(fl_pj[i], c[i].pj, sizeof(fl_pj[i]));
        mmul(c[i].mv, c[i].pj, m);
        f->pos[0] = m[12] / m[15];
        f->pos[1] = m[13] / m[15];
        if (!f->nv || !c[i].tris)
            continue;
        for (j = 0; j < fl_prev_n && j < w_prev_n; j++) {
            const struct unit *p = &w_prev[j];
            const struct flat *q = &fl_prev[j];
            double d;
            if (q->nv != f->nv || p->tris != c[i].tris || p->state != c[i].state || p->cimg != ord || !same_but_place(p->mv, c[i].mv) ||
                !same_but_place(p->pj, c[i].pj))
                continue;
            for (k = 0; k < f->nv; k++)
                if (q->v[4 * k] != f->v[4 * k] || (q->v[4 * k + 1] ^ f->v[4 * k + 1]) >> 16)
                    break;
            if (k < f->nv)
                continue;
            d = fabs(f->pos[0] - q->pos[0]) + fabs(f->pos[1] - q->pos[1]) + 1e-6 * abs((int)i - (int)j);
            if (d < best) {
                best = d;
                fl_match[i] = (int)j;
            }
        }
        if (fl_match[i] < 0)
            continue;
        f->step[0] = f->pos[0] - fl_prev[fl_match[i]].pos[0];
        f->step[1] = f->pos[1] - fl_prev[fl_match[i]].pos[1];
        f->stepped = 1;
        if (!flat_step_ok(f, &fl_prev[fl_match[i]])) {
            fl_match[i] = -1;
            continue;
        }
        for (k = 12; k < 14; k++)
            c[i].sub[k] = w_prev[fl_match[i]].mv[k] + (c[i].mv[k] - w_prev[fl_match[i]].mv[k]) * t;
        moved |= memcmp(c[i].sub, c[i].mv, sizeof(c[i].mv)) != 0;
        flat_texture(s, i, &fl_prev[fl_match[i]], t);
    }
    /* each projection once: the tiles just scrolled in have no previous draw, but move with the others */
    for (i = 0; i < fl_n; i++) {
        double shift[2] = { 0, 0 }, lo[2] = { 1e30, 1e30 }, hi[2] = { -1e30, -1e30 };
        const double *from = NULL;
        unsigned uses = 0, known = 0;
        int agree = 1, edge = 0;
        if (done[i])
            continue;
        for (j = i; j < fl_n; j++) {
            double m[16];
            if (memcmp(c[j].pj, c[i].pj, sizeof(c[i].pj)))
                continue;
            done[j] = 1;
            uses++;
            if (fl_match[j] >= 0) {
                const double *q = w_prev[fl_match[j]].pj;
                agree &= !from || !memcmp(from, q, sizeof(c[i].pj));
                from = q;
                known++;
            }
            mmul(c[j].mv, c[j].pj, m);
            for (k = 0; k < fl_cur[j].nv; k++) {
                const double x = (int16_t)(fl_cur[j].v[4 * k] >> 16), y = (int16_t)fl_cur[j].v[4 * k], z = (int16_t)(fl_cur[j].v[4 * k + 1] >> 16);
                int a;
                for (a = 0; a < 2; a++) {
                    const double e = (x * m[a] + y * m[4 + a] + z * m[8 + a] + m[12 + a]) / m[15];
                    lo[a] = e < lo[a] ? e : lo[a];
                    hi[a] = e > hi[a] ? e : hi[a];
                }
            }
        }
        if (!from || !agree || known * 4 < uses || !memcmp(from, c[i].pj, sizeof(c[i].pj)))
            continue;
        for (k = 0; k < 2; k++) {
            shift[k] = (from[12 + k] - c[i].pj[12 + k]) * (1 - t);
            if (known == uses)
                continue;
            /* a row or column of tiles was dropped at one side: go back only as far as the ones drawn still reach the edge */
            if (shift[k] > 0 && lo[k] <= -0.99 && lo[k] + shift[k] / c[i].pj[15] > -1) {
                shift[k] = lo[k] < -1 ? (-1 - lo[k]) * c[i].pj[15] : 0;
                edge = 1;
            } else if (shift[k] < 0 && hi[k] >= 0.99 && hi[k] + shift[k] / c[i].pj[15] < 1) {
                shift[k] = hi[k] > 1 ? (1 - hi[k]) * c[i].pj[15] : 0;
                edge = 1;
            }
        }
        st_flat_edge += (unsigned)edge;
        for (j = i; j < fl_n; j++)
            if (!memcmp(c[j].pj, c[i].pj, sizeof(c[i].pj)))
                for (k = 0; k < 2; k++)
                    fl_pj[j][12 + k] = c[j].pj[12 + k] + shift[k];
        moved = 1;
    }
    st_flat_moved += moved;
}

/* The single worker owns this plan only during one run_job. A new job
 * always plans point zero. All later fractions use the same two poses. */
static double batch_view[16];
static int batch_match[MAXU];
static uint8_t posed[MAXU];        /* 1: paired and in its place, 2: turned too far */

/* ---- draws alike that move with something ----
 * A kart's four wheels are the same draw four times. By place alone each is paired with the nearest wheel of the previous
 * picture, and a kart that moves about its own length between two pictures has another wheel standing there, or two as near:
 * the wheels then run ahead of the body. A draw that both pictures have once is paired for certain, so its motion is known.
 * Draws alike near one are tried with that motion too, and take it when they fit clearly better that way as a group: things
 * that stand still while a kart passes them (coins, posts) fit best where they were and are left to the match by place. */
struct lead { unsigned cur, whole, weak; double m[16]; };    /* whole: the first lead it moves in one piece with */
static struct lead fw_lead[MAXU];
static int fw_ref[MAXU], fw_pick[2][MAXU];
static uint16_t fw_np[MAXU], fw_nc[MAXU];
static int fw_one[MAXU];
static uint64_t fw_pk[MAXU], fw_ck[MAXU], fw_mv[MAXU];     /* what the searches below read, side by side: a unit is large. 0: a flat one */

/* how many units have each key, and the last of them */
struct count { uint64_t key; uint16_t n; uint16_t last; };
#define COUNTS (4 * MAXU)
static struct count *count_of(struct count *t, uint64_t key)
{
    unsigned at = (unsigned)((key * 0x9e3779b97f4a7c15ull) >> 50);
    while (t[at].n && t[at].key != key)
        at = (at + 1) & (COUNTS - 1);
    return &t[at];
}

static void count_all(struct count *t, const uint64_t *key, unsigned n)
{
    unsigned i;
    memset(t, 0, COUNTS * sizeof(*t));
    for (i = 0; i < n; i++)
        if (key[i]) {
            struct count *e = count_of(t, key[i]);
            e->key = key[i];
            e->n++;
            e->last = (uint16_t)i;
        }
}
static unsigned fw_leads;
static int fw_carry[MAXU];         /* no partner in the previous picture, but it moves with this lead (-1: none) */

/* a paired draw at t; one that turned too far for its turn to be known (a wheel) keeps its own, its place is still between the two */
static void pose_between(const struct unit *a, const struct unit *b, double t, double *m)
{
    int k;
    if (rot_deg(a->model, b->model) <= 90) {
        blend(a->model, b->model, t, m);
        return;
    }
    memcpy(m, b->model, 16 * sizeof(*m));
    for (k = 12; k < 15; k++)
        m[k] = a->model[k] + (b->model[k] - a->model[k]) * t;
}

static double point_cost(const double *a, const struct unit *b, double z)
{
    double d = 0;
    int k;
    for (k = 0; k < 3; k++)
        d += (a[k] - b->world[k]) * (a[k] - b->world[k]);
    return sqrt(d) / (fabs(z) > 50 ? fabs(z) : 50);
}

static void moved_by(const double *w, const double *m, double *o)
{
    int k;
    for (k = 0; k < 3; k++)
        o[k] = w[0] * m[k] + w[1] * m[4 + k] + w[2] * m[8 + k] + m[12 + k];
}

static int own_drawn(unsigned i);
/* Draws under the very same matrix are one thing: one without a pair (a wheel's picture, another texture for every turn of it)
 * takes the pair of the one that has it (the point the wheel hangs on). */
static int same_mv(const struct unit *c, unsigned a, unsigned b)
{
    return fw_mv[a] == fw_mv[b] && !memcmp(c[a].mv, c[b].mv, sizeof(c[a].mv));
}

static void same_carry(const struct unit *c, unsigned i, unsigned from)
{
    if (fw_carry[from] >= 0 && fw_carry[i] < 0 && batch_match[i] < 0 && !c[i].ortho && !c[i].stat && !own_drawn(i) && same_mv(c, i, from))
        fw_carry[i] = fw_carry[from];
}

static void hash_mv(const struct unit *c, unsigned n)
{
    unsigned i, k;
    for (i = 0; i < n; i++) {
        uint64_t h = 0, w;
        for (k = 0; k < 16; k++) {
            memcpy(&w, &c[i].mv[k], sizeof(w));
            h = (h ^ w) * 0x9e3779b97f4a7c15ull;
            h ^= h >> 32;
        }
        fw_mv[i] = h;
    }
}

static unsigned same_thing(struct unit *c, unsigned n)
{
    unsigned i, d, count = 0;
    for (i = 1; i < n; i++)
        same_carry(c, i, i - 1);
    for (i = n; i-- > 1;)
        same_carry(c, i - 1, i);
    for (i = 0; i < n; i++) {
        int found = -1;
        if (fw_carry[i] >= 0)
            continue;
        if (batch_match[i] >= 0 || c[i].ortho || c[i].stat)
            continue;
        for (d = 1; d < n && found < 0 && (d <= i || i + d < n); d++) {     /* the nearest in the list first */
            if (d <= i && batch_match[i - d] >= 0 && same_mv(c, i, i - d))
                found = batch_match[i - d];
            else if (i + d < n && batch_match[i + d] >= 0 && same_mv(c, i, i + d))
                found = batch_match[i + d];
        }
        if (found >= 0) {
            batch_match[i] = found;
            count++;
        }
    }
    return count;
}

/* a draw without a partner, carried along with its lead: from where the lead's motion says it was, turning about its own place */
static int carry_pose(const struct unit *u, const struct lead *l, const double *at, double t, double *m)
{
    double inv[16], a[16], b[16], q[16];
    int k;
    if (!inv_affine(l->m, inv))
        return 0;
    memcpy(b, u->model, sizeof(b));
    if (at)
        for (k = 0; k < 3; k++)
            b[12 + k] = at[0] * u->model[k] + at[1] * u->model[4 + k] + at[2] * u->model[8 + k] + u->model[12 + k];
    mmul(b, inv, a);
    blend(a, b, t, q);
    if (at)
        for (k = 0; k < 3; k++)
            q[12 + k] -= at[0] * q[k] + at[1] * q[4 + k] + at[2] * q[8 + k];
    memcpy(m, q, sizeof(q));
    return 1;
}

/* ---- draws in world coordinates that the game writes anew every picture ----
 * A kart's shadow lies on the road's own triangles: it is drawn under the bare camera, its place is in its vertices. Drawn as
 * they are, it runs half a step ahead of its kart. Its vertices tell where it was: when that place, carried along with the
 * lead next to it, is where it is now, it moves with that lead. */
struct own { double c[3]; uint64_t h; };        /* h: the vertices' places hashed, 0: not such a draw */
static struct own ow_cur[MAXU], ow_prev[MAXU];
static uint8_t ow_new[MAXU], ow_gone[MAXU];

static void own_take(const struct slot *s, const struct unit *u, unsigned n, struct own *o)
{
    static const double one[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    unsigned i, k, a;
    double view[16];
    uint64_t cam = 0;
    const int kind = find_camera((struct unit *)u, n, &cam, view);
    for (i = 0; i < n; i++) {
        const unsigned size = u[i].shape ? 10 : 16;
        const uint32_t at = u[i].vsrc & 0x7fffff;
        uint64_t h = 0xcbf29ce484222325ull;
        o[i].h = 0;
        if (!kind || !u[i].tris || !u[i].nv || u[i].nv > 32 || (at & 1) || at + u[i].nv * size > RD_SIZE ||
            (kind == 2 ? memcmp(u[i].mv, one, sizeof(one)) : !u[i].mvw || u[i].mvw != cam))
            continue;
        o[i].c[0] = o[i].c[1] = o[i].c[2] = 0;
        for (k = 0; k < u[i].nv; k++)
            for (a = 0; a < 3; a++) {
                const int16_t v = *(const int16_t *)(s->rdram + ((at + k * size + 2 * a) ^ 2));
                h = (h ^ (uint16_t)v) * 0x100000001b3ull;
                o[i].c[a] += v;
            }
        for (a = 0; a < 3; a++)
            o[i].c[a] /= u[i].nv;
        o[i].h = h ? h : 1;
    }
}

static int own_drawn(unsigned i)
{
    return ow_cur[i].h != 0;
}

static double dist3(const double *a, const double *b)
{
    return sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

static void own_follow(const struct unit *c, unsigned n, unsigned pn)
{
    static struct count t[COUNTS];
    static uint64_t h[MAXU];
    unsigned i, j, k;
    /* what both pictures have in the same place stands still: the level */
    for (j = 0; j < pn; j++)
        h[j] = ow_prev[j].h;
    count_all(t, h, pn);
    for (i = 0; i < n; i++)
        ow_new[i] = ow_cur[i].h && !count_of(t, ow_cur[i].h)->n;
    for (i = 0; i < n; i++)
        h[i] = ow_cur[i].h;
    count_all(t, h, n);
    for (j = 0; j < pn; j++)
        ow_gone[j] = ow_prev[j].h && !count_of(t, ow_prev[j].h)->n;
    for (i = 0; i < n; i++) {
        double near = 0.3, step, w[3];
        int l = -1;
        if (!ow_new[i])
            continue;
        for (k = 0; k < fw_leads; k++) {
            const double d = point_cost(ow_cur[i].c, &c[fw_lead[k].cur], c[fw_lead[k].cur].eye_z);
            if (!fw_lead[k].weak && d < near) {
                near = d;
                l = (int)k;
            }
        }
        if (l < 0)
            continue;
        moved_by(ow_cur[i].c, fw_lead[l].m, w);
        step = dist3(w, ow_cur[i].c);
        for (j = 0; j < pn && fw_carry[i] < 0; j++)
            if (ow_gone[j]) {
                moved_by(ow_prev[j].c, fw_lead[l].m, w);
                if (dist3(w, ow_cur[i].c) < 0.25 * step)
                    fw_carry[i] = l;
            }
    }
    /* the other pieces of the same shadow */
    for (i = 1; i < n; i++)
        if (ow_new[i] && fw_carry[i] < 0 && ow_new[i - 1] && fw_carry[i - 1] >= 0 && c[i].state == c[i - 1].state)
            fw_carry[i] = fw_carry[i - 1];
    for (i = n; i-- > 1;)
        if (ow_new[i - 1] && fw_carry[i - 1] < 0 && ow_new[i] && fw_carry[i] >= 0 && c[i].state == c[i - 1].state)
            fw_carry[i - 1] = fw_carry[i];
    for (i = 0; i < n; i++)
        st_own += ow_new[i] && fw_carry[i] >= 0;
}

/* A draw both pictures have once, under the matrix of one that has look-alikes: a wheel's picture at this turn, which the
 * previous picture may have had on another kart's wheel. */
static int among_many(const struct unit *c, unsigned n, unsigned i)
{
    unsigned k;
    for (k = i; k-- && !memcmp(c[k].mv, c[i].mv, sizeof(c[i].mv));)
        if (fw_np[k] > 1 || fw_nc[k] > 1)
            return 1;
    for (k = i + 1; k < n && !memcmp(c[k].mv, c[i].mv, sizeof(c[i].mv)); k++)
        if (fw_np[k] > 1 || fw_nc[k] > 1)
            return 1;
    return 0;
}

static void follow_match(struct unit *p, unsigned pn, struct unit *c, unsigned n)
{
    static uint8_t taken[MAXU], done[MAXU];
    static struct count prev[COUNTS], cur[COUNTS];
    unsigned i, j, k, leads = 0;
    int way;
    for (j = 0; j < pn; j++)
        fw_pk[j] = p[j].ortho ? 0 : p[j].key | 1;
    for (i = 0; i < n; i++)
        fw_ck[i] = c[i].ortho ? 0 : c[i].key | 1;
    count_all(prev, fw_pk, pn);
    count_all(cur, fw_ck, n);
    for (i = 0; i < n; i++) {
        const struct count *e;
        fw_ref[i] = -1;
        fw_np[i] = fw_nc[i] = 0;
        done[i] = 0;
        if (c[i].ortho || c[i].stat)
            continue;
        e = count_of(prev, fw_ck[i]);
        fw_np[i] = e->n;
        fw_one[i] = e->last;
        fw_nc[i] = e->n == 1 ? count_of(cur, fw_ck[i])->n : 0;
    }
    for (i = 0; i < n; i++) {
        const int one = fw_one[i];
        const unsigned nc = fw_nc[i];
        double inv[16];
        if (c[i].ortho || c[i].stat || fw_np[i] != 1)
            continue;
        if (nc == 1 && pair_cost(&p[one], &c[i]) > 0.6)
            fw_np[i] = 2;                       /* close by and fast: too far to be taken alone, not with what it is part of */
        if (nc != 1 || (p[one].det > 0) != (c[i].det > 0) || pair_cost(&p[one], &c[i]) > 0.6 ||
            rot_deg(p[one].model, c[i].model) > 90 || !inv_affine(p[one].model, inv))
            continue;
        if (leads && !memcmp(c[fw_lead[leads - 1].cur].mv, c[i].mv, sizeof(c[i].mv)))
            continue;                           /* another piece of the same thing */
        fw_lead[leads].cur = i;
        fw_lead[leads].weak = among_many(c, n, i);
        mmul(inv, c[i].model, fw_lead[leads].m);
        for (j = 0; j < leads; j++) {
            double w[3];
            if (fw_lead[j].whole != j)
                continue;
            moved_by(p[one].world, fw_lead[j].m, w);
            if (point_cost(w, &c[i], c[i].eye_z) <= 0.002 + 0.1 * pair_cost(&p[one], &c[i]))
                break;
        }
        fw_lead[leads].whole = j;
        leads++;
    }
    fw_leads = leads;
    if (!leads)
        return;
    for (i = 0; i < n; i++) {
        unsigned weak;
        if (fw_np[i] < 2)
            continue;
        for (weak = 0; weak < 2 && fw_ref[i] < 0; weak++) {
            double best = 0.6;
            for (k = 0; k < leads; k++) {
                const double d = point_cost(c[fw_lead[k].cur].world, &c[i], c[i].eye_z);
                if (fw_lead[k].weak == weak && d < best) {
                    best = d;
                    fw_ref[i] = (int)k;
                }
            }
        }
    }
    for (i = 0; i < n; i++) {
        double sum[2] = { 0, 0 };
        unsigned fit[2] = { 0, 0 };
        unsigned whole;
        if (fw_ref[i] < 0 || done[i])
            continue;
        whole = fw_lead[fw_ref[i]].whole;
        for (way = 0; way < 2; way++) {         /* 0: where they were, 1: carried along */
            memset(taken, 0, pn);
            for (k = i; k < n; k++) {
                double best = 0.6, step, to[3];
                int at = -1;
                if (fw_ref[k] < 0 || fw_lead[fw_ref[k]].whole != whole || fw_ck[k] != fw_ck[i])
                    continue;
                done[k] = 1;
                for (j = 0; j < pn; j++) {
                    double w[3], d;
                    if (fw_pk[j] != fw_ck[k] || p[j].used || taken[j])
                        continue;
                    if (way)
                        moved_by(p[j].world, fw_lead[fw_ref[k]].m, w);
                    else
                        memcpy(w, p[j].world, sizeof(w));
                    d = point_cost(w, &c[k], p[j].eye_z);
                    if (d < best) {
                        best = d;
                        at = (int)j;
                    }
                }
                if (at >= 0)
                    taken[at] = 1;
                fw_pick[way][k] = at;
                /* how well it fits, against how far the thing moved: one new in the picture fits neither way */
                moved_by(c[k].world, fw_lead[fw_ref[k]].m, to);
                step = point_cost(to, &c[k], c[k].eye_z);
                fit[way] += best <= 0.25 * step;
                sum[way] += best < step ? best : step;
            }
        }
        if (fit[1] < fit[0] || (fit[1] == fit[0] && sum[1] >= 0.5 * sum[0]))
            continue;
        for (k = i; k < n; k++) {
            const int at = fw_ref[k] >= 0 && fw_lead[fw_ref[k]].whole == whole && fw_ck[k] == fw_ck[i] ? fw_pick[1][k] : -1;
            double w[3], z;
            if (fw_ref[k] < 0 || fw_lead[fw_ref[k]].whole != whole || fw_ck[k] != fw_ck[i])
                continue;
            if (at < 0) {
                fw_carry[k] = fw_ref[k];        /* the previous picture didn't draw this one: with the others all the same */
                continue;
            }
            z = p[at].eye_z;
            moved_by(p[at].world, fw_lead[fw_ref[k]].m, w);
            /* no nearer for having been carried along: not a part of it */
            if (point_cost(w, &c[k], z) > 0.5 * point_cost(p[at].world, &c[k], z))
                continue;
            if ((p[at].det > 0) != (c[k].det > 0)) {
                fw_carry[k] = fw_ref[k];        /* drawn mirrored now (a wheel seen from its other side) */
                p[at].used = 1;
                continue;
            }
            batch_match[k] = at;
            p[at].used = 1;
        }
    }
}

static int reblend(struct slot *s)
{
    double camera[16];
    if (!blend_view(w_prev_view, batch_view, g_t, camera))
        return 0;
    blend_projections(g_t);
    for (unsigned i = 0; i < s->r.n; ++i) {
        struct unit *u = &s->r.u[i];
        int j = batch_match[i];
        if (u->ortho)
            memcpy(u->sub, u->mv, sizeof(u->sub));
        else if (fw_carry[i] >= 0) {
            double m[16];
            if (!carry_pose(u, &fw_lead[fw_carry[i]], ow_cur[i].h ? ow_cur[i].c : NULL, g_t, m))
                return 0;
            mmul(m, camera, u->sub);
        } else if (u->stat)
            memcpy(u->sub, camera, sizeof(u->sub));
        else if (j < 0)
            mmul(u->model, camera, u->sub);
        else {
            double m[16];
            if ((unsigned)j >= w_prev_n) return 0;
            pose_between(&w_prev[j], u, g_t, m);
            mmul(m, camera, u->sub);
        }
    }
    flat_blend(s, g_t);
    return 1;
}

static int projection_midpoint(const double *, const double *, double *);
static double fraction_pj[16];
static const double *fraction_source;

/* Keep only scalar camera step magnitudes. No changes to acceptance. */
static void trace_projection_step(const double *a, const double *b, unsigned reason,
                                  int fixed, int accepted, unsigned long long job)
{
    double angle=0, norm=0, shift=0;
    for (unsigned j=0; j<4; j++) {
        double aa=0, bb=0, ab=0;
        for (unsigned i=j; i<12; i+=4) {
            aa+=a[i]*a[i]; bb+=b[i]*b[i]; ab+=a[i]*b[i];
        }
        if (!(aa>1e-8 && bb>1e-8 && isfinite(aa) && isfinite(bb) && isfinite(ab))) {
            armlet_log(ITP_INFO,"interp: invalid axis job=%llu",job);
            return;
        }
        double cos_theta=ab/sqrt(aa*bb);
        angle=fmax(angle,acos(fmin(1.,fmax(-1.,cos_theta)))*180/M_PI);
        norm=fmax(norm,fabs(aa-bb)/aa);
        shift=fmax(shift,fabs(a[12+j]-b[12+j])/sqrt(aa));
    }
    armlet_log(ITP_INFO,"interp: axes job=%llu reason=%u fixed=%d strict=%d angle=%.5f norm=%.7f shift=%.5f canonical=%d",
        job,reason,fixed,accepted,angle,norm,shift,fabs(b[3])+fabs(b[7])+fabs(b[15]) < 1e-5);
}

/* Private rotating-lens control. For larger rotations require much smaller
 * scale changes and translation, and a noncanonical camera on both ends. */
static int six_degree_step(const double *a,const double *b)
{
    if (!(fabs(a[3])+fabs(a[7])+fabs(a[15])>=1e-5 &&
          fabs(b[3])+fabs(b[7])+fabs(b[15])>=1e-5)) return 0;
    for (int j=0;j<4;j++) {
        double aa=0,bb=0,ab=0;
        for (int i=j;i<12;i+=4) {
            aa+=a[i]*a[i]; bb+=b[i]*b[i]; ab+=a[i]*b[i];
        }
        if (!(aa>1e-8 && bb>1e-8 && fabs(aa-bb)<aa*.001 &&
              ab>cos(M_PI/30)*sqrt(aa*bb) && fabs(a[12+j]-b[12+j])<128*sqrt(aa)))
            return 0;
    }
    return 1;
}

static int fractional_camera(const double *a, const double *b, int reason, int fixed, double t, double *out)
{
    if (!fixed || !a || !b || (reason != 0 && reason != 4) || !(t > 0 && t < 1) ||
        !memcmp(a,b,16*sizeof(double)) || (!projection_midpoint(a,b,out) &&
        !(getenv("N64_P2_SIX_DEG") && six_degree_step(a,b))))
        return 0;
    for (unsigned i=0;i<16;i++) {
        out[i] = (1-t)*a[i]+t*b[i];
        if (!isfinite(out[i])) return 0;
    }
    return 1;
}

/* Developer only, N64_P2_MTX_TRACE=1: the camera and a few moving draws of every 100th picture, real and generated. */
static void trace_mtx(const char *what, unsigned i, const double *m)
{
    armlet_log(ITP_INFO, "interp: mtx %s %u: %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f / %.2f %.2f %.2f %.4f",
               what, i, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
}
static void trace_matrices(const struct unit *c, unsigned n, const double *view, const double *view_t)
{
    static unsigned pictures;
    unsigned i, shown = 0;
    if (pictures++ % 100 != 50)
        return;
    trace_mtx("view", 0, view);
    trace_mtx("view_t", 0, view_t);
    for (i = 0; i < n && shown < 6; i++) {
        const struct unit *u = &c[i];
        if (u->ortho || u->stat || !u->tris || (i && !memcmp(u->mv, c[i - 1].mv, sizeof(u->mv))))
            continue;
        shown++;
        trace_mtx("real", i, u->mv);
        trace_mtx("made", i, u->sub);
        trace_mtx("model", i, u->model);
        trace_mtx("lens", i, u->pj);
    }
}

/* Developer only, N64_P2_CAM_TRACE=1: why a picture has no camera. Shapes moved by the CPU have new vertices under the same matrices,
 * matrices multiplied by the game beforehand change with the vertices left alone. */
static void trace_no_camera(const struct slot *s)
{
    static uint64_t vh[256];
    static double pm[256][16];
    static unsigned pictures, pn;
    const struct unit *u = s->r.u;
    unsigned i, j, n = s->r.n, m = n < 256 ? n : 256, ortho = 0, loaded = 0, mvs = 0, pjs = 0, vsame = 0, msame = 0, comp = 0, w1 = 0;
    const int log = pictures++ % 100 < 2;
    for (i = 0; i < m; i++) {
        uint64_t h = fnv(0xcbf29ce484222325ull, u[i].vsrc);
        const uint32_t a = u[i].vsrc & 0x7ffffc;
        for (j = 0; j < u[i].nv * 4 && a + 4 * j + 4 <= RD_SIZE; j++)
            h = fnv(h, *(const uint32_t *)(s->rdram + a + 4 * j));
        comp += i < pn;
        vsame += i < pn && h == vh[i];
        msame += i < pn && !memcmp(pm[i], u[i].mv, sizeof(pm[i]));
        vh[i] = h;
        memcpy(pm[i], u[i].mv, sizeof(pm[i]));
        ortho += u[i].ortho != 0;
        loaded += u[i].mvw != 0;
        w1 += fabs(u[i].mv[3]) + fabs(u[i].mv[7]) + fabs(u[i].mv[11]) < 1e-6;
        for (j = 0; j < i && memcmp(u[j].mv, u[i].mv, sizeof(u[i].mv)); j++)
            ;
        mvs += j == i;
        for (j = 0; j < i && memcmp(u[j].pj, u[i].pj, sizeof(u[i].pj)); j++)
            ;
        pjs += j == i;
    }
    pn = m;
    if (!log)
        return;
    armlet_log(ITP_INFO, "interp: no camera: draws %u (first %u looked at) flat %u, exactly loaded %u, affine %u, modelviews %u, projections %u; against the picture before: %u of %u the same vertices, %u the same modelview",
               n, m, ortho, loaded, w1, mvs, pjs, vsame, comp, msame);
    for (i = j = 0; i < m && j < 5; i++) {
        if (i && !memcmp(u[i].mv, u[i - 1].mv, sizeof(u[i].mv)))
            continue;
        j++;
        trace_mtx("draw", i, u[i].mv);
        trace_mtx("lens", i, u[i].pj);
    }
}

/* matches prev -> cur and fills each cur unit's substitution; 0 when no frame can be generated */
static int plan(struct slot *s)
{
    struct unit *c = s->r.u, *p = w_prev;
    unsigned n = s->r.n, pn = w_prev_n, i, j;
    double view[16], vinv[16], view_t[16], *proj0 = NULL;
    uint64_t cam;
    uint32_t fmt = s->r.ncimg ? s->r.cimg_fmt[0] & 0xffffff : 0;
    int have_cam, cut;
    for (i = 0; i < n; i++)
        unit_w(&c[i]);
    for (i = 0; i < n; i++)
        c[i].ortho = fabs(c[i].pj[15]) > 0.5 && fabs(c[i].pj[11]) < 1e-6 && fabs(c[i].pj[3]) + fabs(c[i].pj[7]) < 1e-6;
    have_cam = find_camera(c, n, &cam, view);
    pj_camera = have_cam == 2;
    cur_npj = lens_on() ? list_pj(c, n, cur_pj, pj_of) : 0;
    have_cam = have_cam && inv_affine(view, vinv);
    for (i = 0; i < n; i++)
        derive(&c[i], have_cam ? vinv : NULL);
    if (!have_cam) {
        uint64_t missed = atomic_fetch_add(&s_no_cam, 1);
        static int cam_trace = -1;
        if (cam_trace < 0)
            cam_trace = getenv("N64_P2_CAM_TRACE") != NULL;
        if (cam_trace)
            trace_no_camera(s);
        if (g_ident && (missed < 4 || missed % 60 == 59)) {
            unsigned perspective = 0, loaded = 0, best = 0, ties = 0;
            unsigned win = 0;
            uint64_t selected = 0;
            double candidate[16];
            int found = find_camera(c, n, &selected, candidate);
            for (unsigned k = 0; k < n; k++) {
                if (c[k].ortho) continue;
                perspective++;
                if (!c[k].mvw) continue;
                loaded++;
                unsigned j, count = 1;
                for (j = 0; j < k; j++)
                    if (!c[j].ortho && c[j].mvw == c[k].mvw) break;
                if (j != k) continue;
                for (j = k + 1; j < n; j++)
                    count += !c[j].ortho && c[j].mvw == c[k].mvw;
                if (count > best) { best = count; ties = 1; win = k; }
                else if (count == best) ties++;
            }
            armlet_log(ITP_INFO, "interp: camera miss draws=%u perspective=%u loaded=%u best=%u ties=%u",
                       n, perspective, loaded, best, ties);
            if (best) {
                unsigned skipped = win && c[win-1].ortho && c[win-1].mvw == c[win].mvw;
                armlet_log(ITP_INFO, "interp: camera sample found=%d winner=%d skipped=%u det=%g selectedDet=%g projectionW=%g,%g,%g,%g",
                           found, found && selected == c[win].mvw, skipped,
                           det3(c[win].mv), found ? det3(candidate) : 0.0,
                           c[win].pj[3], c[win].pj[7], c[win].pj[11], c[win].pj[15]);
            }
        }
        return 0;
    }
    for (i = 0; i < n; i++)
        c[i].stat = c[i].mvw == cam;
    if (!w_prev_has_view || w_prev_gen != s->gen || w_prev_seq != s->after) {
        atomic_fetch_add(&s_no_prev, 1);
        return 0;
    }
    for (i = 0; i < n; i++)
        if (!c[i].ortho) {
            proj0 = c[i].pj;
            break;
        }
    cut = scene_cut(w_prev_view, view, !pj_camera && w_prev_nproj ? w_prev_proj0 : NULL, proj0, w_prev_fmt, fmt);
    /* A camera kept in the projection and one kept in the modelviews are poses in different terms: a game that changes between
     * them (Perfect Dark, at some doorways) has no blend for that picture. */
    if (!cut && w_prev_has_view != (pj_camera ? 2 : 1))
        cut = 3;
    if (!cut && pj_camera) {
        st_lens++;
        cut = prev_npj ? lens_cut(prev_pj[0], cur_pj[0]) : 4;
        st_lens_cut += cut != 0;
    }
    if (getenv("N64_INTERP_CONTROL") && getenv("N64_P2_CUT_TRACE") && !g_ident) {
        static unsigned reasons[6], fixed, smooth, changed, eligible;
        double midpoint[16];
        int same = !memcmp(view,w_prev_view,sizeof(view));
        int moving = w_prev_nproj && proj0 && memcmp(w_prev_proj0,proj0,sizeof(midpoint));
        int gentle = moving && projection_midpoint(w_prev_proj0,proj0,midpoint);
        if (moving && getenv("N64_P2_AXIS_TRACE")) {
            static uint64_t logged;
            uint64_t job=atomic_load(&s_jobs);
            if (logged!=job) {
                logged=job;
                trace_projection_step(w_prev_proj0,proj0,cut,same,gentle,(unsigned long long)job);
            }
        }
        fixed += same;
        changed += moving;
        smooth += gentle;
        eligible += (cut==4 || cut==5) && same && gentle;
        reasons[cut]++;
        if (cut || reasons[0]%100==0)
            armlet_log(ITP_INFO,"interp: cut trace job=%llu pass=%u format=%u rotate=%u position=%u ratio=%u scale=%u fixed=%u moving=%u gentle=%u eligible=%u",
                       (unsigned long long)atomic_load(&s_jobs),reasons[0],reasons[1],reasons[2],reasons[3],reasons[4],reasons[5],
                       fixed,changed,smooth,eligible);
    }
    if (!g_ident && getenv("N64_INTERP_CONTROL") && getenv("N64_P2_FRACTION") &&
        fractional_camera(w_prev_nproj ? w_prev_proj0 : NULL,proj0,cut,
                          !memcmp(view,w_prev_view,sizeof(view)),g_t,fraction_pj)) {
        static unsigned blended, recovered;
        recovered += cut==4;
        fraction_source = proj0;
        cut = 0;
        if (++blended%50==0)
            armlet_log(ITP_INFO,"interp: fractional points=%u ratio points=%u",blended,recovered);
    }
    if (cut) {
        atomic_fetch_add(&s_cut, 1);
        return 0;
    }
    if (!blend_view(w_prev_view, view, g_t, view_t))
        return 0;
    memcpy(batch_view, view, sizeof(batch_view));
    blend_projections(g_t);
    /* keys */
    for (i = 0; i < n; i++)
        c[i].key = unit_key(&c[i], vsrc_in(p, pn, c[i].vsrc), cimg_ord(&s->r, c[i].cimg));
    /* the previous frame's keys against this frame (keep_prev stored each unit's target order and format in its cimg) */
    for (i = 0; i < pn; i++)
        p[i].key = unit_key(&p[i], vsrc_in(c, n, p[i].vsrc), p[i].cimg);
    for (i = 0; i < n; i++) {
        batch_match[i] = -1;
        posed[i] = 0;
        fw_carry[i] = -1;
    }
    fw_leads = 0;
    if (follow_on()) {
        hash_mv(c, n);
        own_take(s, c, n, ow_cur);
        follow_match(p, pn, c, n);
        if (fw_leads)
            own_follow(c, n, pn);
        same_thing(c, n);
    }
    for (i = 0; i < n; i++) {
        struct unit *u = &c[i];
        double cost[2] = { 1e30, 1e30 };
        int best = -1, cands = 0;
        if (u->ortho) {
            memcpy(u->sub, u->mv, sizeof(u->sub));
            continue;
        }
        if (fw_carry[i] >= 0) {
            double m[16];
            if (carry_pose(u, &fw_lead[fw_carry[i]], ow_cur[i].h ? ow_cur[i].c : NULL, g_t, m)) {
                mmul(m, view_t, u->sub);
                posed[i] = 1;
                atomic_fetch_add(&s_follow, 1);
                continue;
            }
            fw_carry[i] = -1;
        }
        if (u->stat) {
            memcpy(u->sub, view_t, sizeof(u->sub));
            atomic_fetch_add(&s_static, 1);
            continue;
        }
        if (batch_match[i] >= 0) {
            double m[16];
            pose_between(&p[batch_match[i]], u, g_t, m);
            mmul(m, view_t, u->sub);
            posed[i] = 1;
            atomic_fetch_add(&s_follow, 1);
            continue;
        }
        /* the cheapest unused candidate of the same key, and the second (ambiguity) */
        for (j = 0; j < pn; j++) {
            double k;
            if (p[j].key != u->key || p[j].ortho)
                continue;
            cands++;
            if (p[j].used)
                continue;
            k = pair_cost(&p[j], u);
            if (k < cost[0]) {
                cost[1] = cost[0];
                cost[0] = k;
                best = (int)j;
            } else if (k < cost[1])
                cost[1] = k;
        }
        u->used = -1;
        if (best >= 0 && !(cands > 1 && cost[1] < (cost[0] > 0.02 ? cost[0] : 0.02) * 1.5) && (p[best].det > 0) == (u->det > 0) &&
            cost[0] <= 0.6) {
            if (rot_deg(p[best].model, u->model) <= 90) {
                double m[16];
                p[best].used = 1;
                batch_match[i] = best;
                posed[i] = 1;
                blend(p[best].model, u->model, g_t, m);
                mmul(m, view_t, u->sub);
                atomic_fetch_add(&s_matched, 1);
                continue;
            }
            atomic_fetch_add(&s_snapped, 1);
            posed[i] = 2;
        } else
            atomic_fetch_add(&s_unmatched, 1);
        mmul(u->model, view_t, u->sub);         /* unmatched or snapped: its own pose under the blended camera */
    }
    if (follow_on() && same_thing(c, n))
        for (i = 0; i < n; i++)
            if (batch_match[i] >= 0 && posed[i] != 1) {
                double m[16];
                pose_between(&p[batch_match[i]], &c[i], g_t, m);
                mmul(m, view_t, c[i].sub);
                atomic_fetch_add(&s_follow, 1);
                if (!posed[i])
                    atomic_fetch_sub(&s_unmatched, 1);
            }
    /* second pass, over what the first left: sprites with another texture than in the previous frame */
    for (i = 0; loose_on() && i < pn; i++)
        p[i].loose = p[i].ortho || p[i].used ? 0 : loose_key(&p[i], vsrc_in(c, n, p[i].vsrc), p[i].cimg);
    for (i = 0; loose_on() && i < n; i++) {
        struct unit *u = &c[i];
        double cost[2] = { 1e30, 1e30 }, m[16];
        int best = -1;
        if (u->ortho || u->stat || batch_match[i] >= 0 || fw_carry[i] >= 0 ||
            !(u->loose = loose_key(u, vsrc_in(p, pn, u->vsrc), cimg_ord(&s->r, u->cimg))))
            continue;
        for (j = 0; j < pn; j++) {
            double k;
            if (p[j].loose != u->loose)
                continue;
            k = pair_cost(&p[j], u);
            if (k < cost[0]) {
                cost[1] = cost[0];
                cost[0] = k;
                best = (int)j;
            } else if (k < cost[1])
                cost[1] = k;
        }
        if (best < 0 || cost[0] > 0.6 || cost[1] < (cost[0] > 0.02 ? cost[0] : 0.02) * 1.5 || (p[best].det > 0) != (u->det > 0) ||
            rot_deg(p[best].model, u->model) > 90)
            continue;
        p[best].used = 1;
        p[best].loose = 0;
        batch_match[i] = best;
        blend(p[best].model, u->model, g_t, m);
        mmul(m, view_t, u->sub);
        atomic_fetch_add(&s_loose, 1);
    }
    flat_blend(s, g_t);
    atomic_fetch_add(&s_units, n);
    if (getenv("N64_P2_MTX_TRACE"))
        trace_matrices(c, n, view, view_t);
    return 1;
}

static void keep_prev(struct slot *s)
{
    unsigned i;
    double view[16];
    uint64_t cam;
    memcpy(w_prev, s->r.u, s->r.n * sizeof(struct unit));
    if (follow_on() && !g_ident)
        own_take(s, s->r.u, s->r.n, ow_prev);
    w_prev_n = s->r.n;
    memcpy(w_prev_clip, s->r.clip, sizeof(w_prev_clip));
    w_prev_nclip = s->r.nclip;
    for (i = 0; i < w_prev_n; i++) {
        w_prev[i].used = 0;
        w_prev[i].cimg = cimg_ord(&s->r, w_prev[i].cimg);
    }
    prev_npj = lens_on() ? list_pj(w_prev, w_prev_n, prev_pj, NULL) : 0;
    w_prev_has_view = find_camera(w_prev, w_prev_n, &cam, view);
    if (w_prev_has_view)
        memcpy(w_prev_view, view, sizeof(view));
    w_prev_nproj = 0;
    for (i = 0; i < w_prev_n; i++)
        if (!w_prev[i].ortho) {
            memcpy(w_prev_proj0, w_prev[i].pj, sizeof(w_prev_proj0));
            w_prev_nproj = 1;
            break;
        }
    w_prev_fmt = s->r.ncimg ? s->r.cimg_fmt[0] & 0xffffff : 0;
    w_prev_gen = s->gen;
    w_prev_seq = s->last;
}

/* Private MK64 experiment. Some scenes put camera motion into projection
   while the dominant modelview remains unchanged. Only attempt a midpoint
   on a small continuous step with matching basis lengths. */
static double probe_pj[16];
static const double *probe_current;

/* Diagnostic: only share an unambiguous transform inside one draw target.
 * Never feed a substituted unit back into the match table. */
static unsigned reuse_sibling(struct unit *units, unsigned n, const int *matches, const double *proj)
{
    unsigned changed = 0;
    for (unsigned i = 0; i < n; i++) {
        struct unit *u = units + i;
        if (u->ortho || u->stat || matches[i] >= 0 || memcmp(u->pj, proj, sizeof(u->pj))) continue;
        const struct unit *found = NULL;
        for (unsigned j = 0; j < n; j++) {
            const struct unit *v = units + j;
            if (v->ortho || v->stat || matches[j] < 0 || v->cimg != u->cimg ||
                memcmp(v->pj, proj, sizeof(v->pj)) || memcmp(v->mv, u->mv, sizeof(v->mv))) continue;
            if (found && memcmp(found->sub, v->sub, sizeof(v->sub))) {
                found = NULL;
                break;
            }
            found = v;
        }
        if (found && memcmp(u->sub, found->sub, sizeof(u->sub))) {
            memcpy(u->sub, found->sub, sizeof(u->sub));
            changed++;
        }
    }
    return changed;
}

/* Report projected draw origins and match counts only. Capture no vertex data. */
static void trace_draw_origins(unsigned job)
{
    if (job < 110 || job > 440 || (job % 10 && (job < 180 || job > 190))) return;
    unsigned emitted = 0;
    for (unsigned i = 0; i < w_cur_n && emitted < 12; ++i) {
        const struct unit *u = &w_cur_units[i];
        if (u->ortho || u->stat || !u->tris || memcmp(u->pj,probe_current,sizeof(u->pj))) continue;
        if (fabs(u->scr[0]) > .3 || u->scr[1] > .04 || u->scr[1] < -.85) continue;
        double mid[16], end[16];
        mmul(u->sub, probe_pj, mid);
        mmul(u->mv, u->pj, end);
        if (mid[15] <= 1e-6 || end[15] <= 1e-6) continue;
        unsigned shape = 0, vertex = 0, state = 0;
        double best = 1e30;
        int nearest = -1;
        for (unsigned j = 0; j < w_prev_n; ++j) {
            const struct unit *p = &w_prev[j];
            if (p->ortho || p->stat || p->nv != u->nv || p->tris != u->tris) continue;
            ++shape;
            vertex += p->vsrc == u->vsrc;
            state += p->state == u->state;
            double dx = p->scr[0]-u->scr[0], dy = p->scr[1]-u->scr[1];
            if (dx*dx+dy*dy < best) {
                best = dx*dx+dy*dy;
                nearest = (int)j;
            }
        }
        int j = batch_match[i] >= 0 ? batch_match[i] : nearest;
        armlet_log(ITP_INFO, "interp: draw job=%u i=%u nv=%u tris=%u matches=%u,%u,%u chosen=%d near=%d prevY=%.3f midY=%.3f y=%.3f x=%.3f w=%.3f",
            job, i, u->nv, u->tris, shape, vertex, state, batch_match[i], nearest,
            j>=0 ? 120*(1-w_prev[j].scr[1]) : -999., 120*(1-mid[13]/mid[15]),
            120*(1-u->scr[1]),320*(1+u->scr[0]),end[15]);
        ++emitted;
    }
}

static int projection_midpoint(const double *a, const double *b, double *out)
{
    unsigned i, j;
    if (fabs(b[3]) + fabs(b[7]) + fabs(b[15]) < 1e-5) return 0;
    for (j = 0; j < 4; ++j) {
        double aa = 0, bb = 0, ab = 0;
        for (i = j; i < 12; i += 4) {
            aa += a[i]*a[i];
            bb += b[i]*b[i];
            ab += a[i]*b[i];
        }
        if (!(aa > 1e-8 && bb > 1e-8 && fabs(aa-bb) < aa*0.01 &&
              ab > 0.998*sqrt(aa*bb) && fabs(a[12+j]-b[12+j]) < 512*sqrt(aa)))
            return 0;
    }
    for (i = 0; i < 16; ++i)
        out[i] = (a[i]+b[i])*0.5;
    return 1;
}

unsigned itp_path_event(void *dx, uint32_t pc, unsigned depth, unsigned taken)
{
    if (!path_enabled) return taken;
    if (!dx) {
        struct slot *s = g_fill;
        if (!s) return taken;
        if (s->path_n < ITP_PATH_LIMIT)
            s->path[s->path_n] = (struct path_step){ pc, depth, taken, s->r.n };
        ++s->path_n;
        return taken;
    }
    if (dx != &w_dx || !path_replay) return taken;
    unsigned at = path_at++;
    if (path_changed || at >= path_replay->path_n || at >= ITP_PATH_LIMIT) return taken;
    const struct path_step *p = path_replay->path + at;
    /* Only shadow display-list visibility. Never force depth branches or
       use a decision from a different command or vertex sequence. */
    if ((replay_culls || (path_lock && probe_current)) && !w_diverged && path_replay->path_n <= ITP_PATH_LIMIT &&
        !depth && !p->depth && p->pc == pc && p->vertices == w_k && p->taken != taken) {
        ++path_locked;
        return p->taken;
    }
    if (p->pc != pc || p->depth != depth || p->vertices != w_k || p->taken != taken) {
        path_changed = at + 1;
        if (path_trace)
            armlet_log(ITP_INFO, "interp: path job=%llu point=%u ordinal=%u aligned=%u depth=%u real=%u replay=%u vertices=%u prior_miss=%u",
                       (unsigned long long)atomic_load(&s_jobs), path_point, at,
                       (unsigned)(p->pc == pc && p->depth == depth && p->vertices == w_k),
                       depth, p->taken, taken, w_k, !!w_diverged);
    }
    return taken;
}

/* A game that clips each room to its doorway (Perfect Dark, GoldenEye) moves the clip with the camera: a picture in between, under the next
 * one's clip, misses a strip beside the doorway. The replay takes the rectangle that covers both pictures' clips, for a list of the same
 * length and a clip that moved less than 48 pixels an edge. */
void itp_shadow_clip(uint32_t *w0, uint32_t *w1)
{
    static int on = -1;
    unsigned k = w_clip++, i;
    uint32_t a[4], b[4];
    if (on < 0)
        on = !getenv("N64_P2_CLIP") || atoi(getenv("N64_P2_CLIP"));
    if (!on || g_ident || k >= MAXCLIP || !w_cur_rec || w_prev_nclip != w_cur_rec->nclip || w_prev_nclip > MAXCLIP)
        return;
    if (w_cur_rec->clip[k][0] != *w0 || w_cur_rec->clip[k][1] != *w1 || (w_prev_clip[k][1] ^ *w1) >> 24)
        return;
    for (i = 0; i < 4; i++) {
        a[i] = ((i & 2 ? w_prev_clip[k][1] : w_prev_clip[k][0]) >> (i & 1 ? 0 : 12)) & 0xfff;
        b[i] = ((i & 2 ? *w1 : *w0) >> (i & 1 ? 0 : 12)) & 0xfff;
        if ((a[i] > b[i] ? a[i] - b[i] : b[i] - a[i]) > 48 * 4)
            return;
        if (i & 2 ? a[i] > b[i] : a[i] < b[i])
            b[i] = a[i];
    }
    *w0 = (*w0 & 0xff000000) | b[0] << 12 | b[1];
    *w1 = (*w1 & 0xff000000) | b[2] << 12 | b[3];
}

int itp_shadow_vtx(uint32_t cmd_addr, double mv[16], double pj[16])
{
    struct unit *u;
    if (w_k >= w_cur_n || w_cur_units[w_k].k0 != cmd_addr) {
        if (!w_diverged && getenv("N64_P2_MISS_TRACE")) {
            w_first_miss = w_k;
            w_next_gap = 0;
            for (unsigned j = w_k + 1; j < w_cur_n; ++j)
                if (w_cur_units[j].k0 == cmd_addr) {
                    w_next_gap = j - w_k;
                    break;
                }
        }
        w_diverged = 1;
        w_k++;
        return 0;
    }
    u = &w_cur_units[w_k++];
    if (g_ident)
        return 0;
    const int mid = probe_current && !u->ortho && !memcmp(probe_current, u->pj, sizeof(u->pj));
    // A moving camera and an unmatched sprite can move in opposite directions.
    // Isolate the effect of keeping the sprite's two matrices together.
    if (mid && !u->stat && u->nv == 4 && u->tris == 2 && batch_match[w_k-1] < 0 &&
        getenv("N64_INTERP_CONTROL") && getenv("N64_P2_QUAD_CURRENT")) {
        static unsigned held_quads;
        memcpy(mv, u->mv, sizeof(u->mv));
        memcpy(pj, u->pj, sizeof(u->pj));
        if (++held_quads % 500 == 1)
            armlet_log(ITP_INFO, "interp: held quads=%u", held_quads);
        if (u->hw != 1)
            for (unsigned i = 0; i < 16; i++)
                mv[i] *= u->hw;
        return 1;
    }
    memcpy(mv, u->sub, 16 * sizeof(double));
    if (u->hw != 1)
        for (unsigned i = 0; i < 16; i++)
            mv[i] *= u->hw;
    memcpy(pj, mid ? probe_pj : u->pj, sizeof(u->pj));
    if (!mid && cur_npj && !u->ortho && pj_of[w_k - 1] >= 0)
        memcpy(pj, sub_pj[pj_of[w_k - 1]], sizeof(u->pj));
    if (w_k <= fl_n)
        memcpy(pj, fl_pj[w_k - 1], sizeof(u->pj));
    return 1;
}

static void log_stats(void)
{
    if (st_lens)
        armlet_log(ITP_INFO, "interp: camera in the projection: %llu points planned, %llu cuts, %llu projections blended",
                   (unsigned long long)st_lens, (unsigned long long)st_lens_cut, (unsigned long long)st_lens_blend);
    if (st_flat)
        armlet_log(ITP_INFO, "interp: flat backgrounds: %llu points planned, %llu moved, %llu draws with a sliding texture, %llu stopped at an edge",
                   (unsigned long long)st_flat, (unsigned long long)st_flat_moved, (unsigned long long)st_flat_tex, (unsigned long long)st_flat_edge);
    char line[600];
    uint64_t jobs = atomic_load(&s_jobs);
    snprintf(line, sizeof(line),
             "interp: %llu tasks, %llu jobs: %llu drawn, no history %llu, cut %llu, no camera %llu, diverged %llu, declined %llu, GPU busy/failed %llu, "
             "worker behind %llu, no slot %llu, resets %llu; draws matched %llu, with what they are part of %llu (shadows and the like %llu), unmatched %llu, of them sprites by place %llu, snapped %llu, level %llu of %llu; "
             "%s%.1f KB copied a task, job %.3f ms avg (max %.3f), front-end lock wait %.3f ms avg",
             (unsigned long long)atomic_load(&s_tasks), (unsigned long long)jobs, (unsigned long long)atomic_load(&s_submitted),
             (unsigned long long)atomic_load(&s_no_prev), (unsigned long long)atomic_load(&s_cut), (unsigned long long)atomic_load(&s_no_cam),
             (unsigned long long)atomic_load(&s_diverged), (unsigned long long)atomic_load(&s_declined), (unsigned long long)atomic_load(&s_gpu_fail),
             (unsigned long long)atomic_load(&s_dropped_busy), (unsigned long long)atomic_load(&s_no_slot), (unsigned long long)atomic_load(&s_resets),
             (unsigned long long)atomic_load(&s_matched), (unsigned long long)atomic_load(&s_follow), (unsigned long long)st_own, (unsigned long long)atomic_load(&s_unmatched), (unsigned long long)atomic_load(&s_loose), (unsigned long long)atomic_load(&s_snapped),
             (unsigned long long)atomic_load(&s_static), (unsigned long long)atomic_load(&s_units),
             "", atomic_load(&s_copy_bytes) / 1024.0 / (double)(atomic_load(&s_tasks) ? atomic_load(&s_tasks) : 1),
             atomic_load(&s_job_ns) / 1e6 / (double)(jobs ? jobs : 1), atomic_load(&s_job_max_ns) / 1e6,
             atomic_load(&s_wait_ns) / 1e6 / (double)(jobs ? jobs : 1));
    armlet_log(ITP_INFO, "%s", line);
    if (atomic_load(&s_two))
        armlet_log(ITP_INFO, "interp: pictures drawn by several tasks: %llu", (unsigned long long)atomic_load(&s_two));
    if (atomic_load(&s_own_w))
        armlet_log(ITP_INFO, "interp: draws whose modelview has its own w: %llu", (unsigned long long)atomic_load(&s_own_w));
    if (g_ident)
        armlet_log(ITP_INFO, "interp: identity check: %llu exact, %llu mismatched", (unsigned long long)atomic_load(&s_exact),
                   (unsigned long long)atomic_load(&s_mismatch));
}

/* Match each point against the same two real frames. The previous-frame
 * candidate flags belong to a single matching pass, never to the interval. */
static _Atomic unsigned point_count = 1;
static struct itp_stream replay_streams[5];
/* Only the replay worker writes these. Include failed attempts in the cost. */
static uint64_t stage_plan, stage_shadow, stage_submit;
static int run_tail(struct slot *s, struct itp_stream *p);
static uint8_t *pre_bytes;              /* the flat tasks' commands, in front of this job's pictures */
static size_t pre_size, pre_cap;

void itp_set_points(unsigned count)
{
    atomic_store(&point_count, count <= 5 ? count : 0);
}

static int replay_point(struct slot *s, unsigned index, unsigned count)
{
    uint64_t t1;
    int rc, ok;
    if (index >= count || count > 5 || s->gen != atomic_load(&g_gen))
        return 0;
    g_t = g_ident ? 1.0 : itp_fraction(index, count);
    // Private 30 -> 60 camera forecast. The normal midpoint would be older
    // than the source already displayed. Keep identity comparisons untouched.
    if (!getenv("N64_INTERP_IDENT") && count == 1 && getenv("N64_INTERP_CONTROL") &&
        getenv("N64_P2_PREDICT60") && getenv("N64_INTERP_TARGET") &&
        !strcmp(getenv("N64_INTERP_TARGET"), "60"))
        g_t = 1.5;
    const char *reuse = getenv("N64_P2_PLAN");
    fraction_source = NULL;
    if (getenv("N64_P2_FRACTION")) reuse = NULL;
    static uint64_t first_cost, later_cost;
    static unsigned first_n, later_n;
    const uint64_t plan_start = now_ns();
    if (index && reuse && (*reuse == '1' || *reuse == '2') && getenv("N64_INTERP_CONTROL")) {
        ok = reblend(s);
        if (*reuse == '2') {
            static double reference[MAXU][16];
            static unsigned verified;
            for (unsigned i = 0; i < s->r.n; ++i)
                memcpy(reference[i], s->r.u[i].sub, sizeof(reference[i]));
            for (unsigned i = 0; i < w_prev_n; ++i) w_prev[i].used = 0;
            int full = plan(s);
            int same = ok == full;
            for (unsigned i = 0; same && full && i < s->r.n; ++i)
                same = !memcmp(reference[i], s->r.u[i].sub, sizeof(reference[i]));
            if (!same) {
                armlet_log(ITP_INFO, "interp: plan MISMATCH at point %u", index);
                return 0;
            }
            if (ok && ++verified % 100 == 0)
                armlet_log(ITP_INFO, "interp: plan exact %u", verified);
        }
    } else {
        if (index)
            for (unsigned i = 0; i < w_prev_n; ++i)
                w_prev[i].used = 0;
        ok = plan(s);
    }
    const uint64_t elapsed = now_ns() - plan_start;
    stage_plan += elapsed;
    if (count > 1 && getenv("N64_INTERP_CONTROL")) {
        if (!index) { first_cost += elapsed; ++first_n; }
        else {
            later_cost += elapsed;
            if (++later_n == 300) {
                armlet_log(ITP_INFO, "interp: plan mode=%c first_us=%llu later_us=%llu later_n=300",
                    reuse && *reuse ? *reuse : '0',
                    (unsigned long long)(first_cost / (first_n ? first_n : 1) / 1000),
                    (unsigned long long)(later_cost / later_n / 1000));
                first_cost = later_cost = first_n = later_n = 0;
            }
        }
    }
    if (g_ident)
        ok = 1;                 /* the identity check replays every task (no matrix changes) */
    if (ok) {
        w_cur_units = s->r.u;
        w_cur_n = s->own_n;
        w_cur_rec = &s->r;
        w_clip = 0;
        probe_current = NULL;
        if (fraction_source) {
            probe_current = fraction_source;
            memcpy(probe_pj,fraction_pj,sizeof(probe_pj));
        } else if (!g_ident && count == 1 && g_t == 0.5 && getenv("N64_P2_PROJECTION")) {
            static unsigned jobs, stationary, changes, accepted;
            for (unsigned i = 0; i < w_cur_n; ++i) {
                const struct unit *u = &w_cur_units[i];
                if (u->ortho || !w_prev_nproj) continue;
                const int fixed = !memcmp(w_prev_view, batch_view, sizeof(batch_view));
                const int moving = memcmp(w_prev_proj0, u->pj, sizeof(u->pj)) != 0;
                stationary += fixed;
                changes += moving;
                if (fixed && moving && projection_midpoint(w_prev_proj0, u->pj, probe_pj)) {
                    probe_current = u->pj;
                    accepted++;
                }
                break;
            }
            if (probe_current && getenv("N64_INTERP_CONTROL") && getenv("N64_P2_DRAW_TRACE"))
                trace_draw_origins(jobs+1);
            if (probe_current && getenv("N64_INTERP_CONTROL") && getenv("N64_P2_SIBLING")) {
                static unsigned samples, changed;
                changed += reuse_sibling(w_cur_units, w_cur_n, batch_match, probe_current);
                if (++samples % 50 == 0)
                    armlet_log(ITP_INFO, "interp: sibling samples=%u changed=%u", samples, changed);
            }
            if (++jobs % 100 == 0)
                armlet_log(ITP_INFO, "interp: projection jobs=%u fixed=%u moving=%u accepted=%u",
                           jobs, stationary, changes, accepted);
        }
        w_k = 0;
        w_diverged = 0;
        w_dx.rdram = s->rdram;
        w_dx.cand = s->uc;
        w_dx.st.keep = 8u << 20;
        w_dx.st.plain = !g_ident;    /* the identity check compares it */
        t1 = now_ns();
        armlet_hle_fe_lock();
        atomic_fetch_add(&s_wait_ns, now_ns() - t1);
        path_at = path_changed = path_locked = 0;
        path_point = index;
        path_replay = s;
        itp_shadow_dx = &w_dx;
        w_mark = s->mark;
        armlet_wide_replay_begin(s->has_wide ? s->wide : NULL);
        rc = armlet_hle_dx_run(&w_dx, s->uc, &s->s0);
        armlet_wide_replay_end();
        itp_shadow_dx = NULL;
        path_replay = NULL;
        if (path_locked) {
            if (path_trace)
                armlet_log(ITP_INFO, "interp: visibility job=%llu seq=%llu point=%u locks=%u aligned=%u",
                           (unsigned long long)atomic_load(&s_jobs), (unsigned long long)s->seq, index, path_locked,
                           (unsigned)(!path_changed && path_at == s->path_n && !w_diverged && w_k == w_cur_n));
            if (path_changed || path_at != s->path_n) w_diverged = 1;
        }
        if (path_trace && (path_changed || w_diverged || w_k != w_cur_n ||
                             s->path_n != path_at || s->path_n > ITP_PATH_LIMIT || path_at > ITP_PATH_LIMIT))
            armlet_log(ITP_INFO,"interp: pathcheck job=%llu point=%u expected=%u seen=%u change=%u",
                       (unsigned long long)atomic_load(&s_jobs), index, s->path_n, path_at, path_changed);
        armlet_hle_fe_unlock();
        stage_shadow += now_ns() - t1;
        if (rc != HLE_OK) {
            uint64_t failed = atomic_fetch_add(&s_declined, 1);
            if (g_ident && (failed < 3 || failed % 200 == 199)) {
                unsigned perspective = 0, loaded = 0;
                for (unsigned j = 0; j < w_cur_n; ++j) {
                    perspective += !w_cur_units[j].ortho;
                    loaded += !w_cur_units[j].ortho && !!w_cur_units[j].mvw;
                }
                armlet_log(ITP_INFO, "interp: shadow declined rc=%d, draws %u/%u, perspective %u, loaded %u, reason %.120s",
                           rc, w_k, w_cur_n, perspective, loaded, w_dx.why ? w_dx.why : "unspecified");
            }
            ok = 0;
        } else if (w_diverged || w_k != w_cur_n) {
            if (getenv("N64_INTERP_CONTROL") && getenv("N64_P2_MISS_TRACE"))
                armlet_log(ITP_INFO, "interp: refusal job=%llu point=%u count=%u camera=%u expected=%u seen=%u first=%u gap=%u",
                           (unsigned long long)atomic_load(&s_jobs), index, count,
                           (unsigned)(probe_current != NULL), w_cur_n, w_k,
                           w_diverged ? w_first_miss : w_k, w_diverged ? w_next_gap : 0u);
            atomic_fetch_add(&s_diverged, 1);
            ok = 0;
        }
        if (g_ident && rc == HLE_OK) {
            if (w_dx.st.len == s->real_n && w_dx.st.len <= w_dx.st.keep && !memcmp(w_dx.st.bytes, s->real, s->real_n))
                atomic_fetch_add(&s_exact, 1);
            else {
                uint64_t m = atomic_fetch_add(&s_mismatch, 1);
                ok = 0;
                if (m < 16) {
                    size_t k = 0, lim = w_dx.st.len < s->real_n ? (size_t)w_dx.st.len : s->real_n;
                    while (k < lim && w_dx.st.bytes[k] == s->real[k])
                        k++;
                    armlet_log(ITP_INFO, "interp: identity MISMATCH at task %llu: generated %llu bytes, real %zu, first difference at byte %zu",
                               (unsigned long long)s->seq, (unsigned long long)w_dx.st.len, s->real_n, k);
                }
            }
        }
        if (ok && s->gen == atomic_load(&g_gen)) {
            uint32_t cf[16];
            unsigned i;
            struct itp_stream *p = &replay_streams[index];
            if (!w_dx.st.len || w_dx.st.len > w_dx.st.keep)
                return 0;
            p->size = pre_size + (size_t)w_dx.st.len;
            p->scissor = s->npre ? s->pre[0]->scissor : s->scissor;
            p->first = s->after + 1;
            p->last = s->last;
            p->previous = s->previous;
            static int early;           /* the display can change its mind during a job */
            /* Also when the real picture waits: its first swap needs one point, not all three or five of them. */
            static int all = -1;
            if (all < 0) all = getenv("N64_P2_HOLD_ALL") != NULL; /* dev: the hold gets them all at once, as before */
            if (!index) early = itp_nohold() || (count > 1 && !all);
            const int own = count > 1 || early || pre_size || s->ntail;
            if (own) {
                if (p->capacity < p->size) {
                    void *larger = realloc(p->data, p->size);
                    if (!larger) return 0;
                    p->data = (uint8_t *)larger;
                    p->capacity = p->size;
                }
                memcpy(p->data, pre_bytes, pre_size);
                memcpy(p->data + pre_size, w_dx.st.bytes, (size_t)w_dx.st.len);
                if (s->ntail && !run_tail(s, p))
                    return 0;
                if (early) {
                    if (index) {
                        itp_gpu_append(p, index, s->seq);
                        return 1;
                    }
                } else if (index + 1 < count) return 1;
            }
            for (i = 0; i < s->r.ncimg; i++) {
                cf[2 * i] = s->r.cimg[i];
                cf[2 * i + 1] = s->r.cimg_fmt[i];
            }
            /* Retain any owned buffer at this position when the budget shrinks. */
            struct itp_stream owned = *p;
            if (!own) p->data = w_dx.st.bytes;
            t1 = now_ns();
            int accepted = itp_gpu_submit(replay_streams, count, s->rdram, s->tex, s->ntex, s->seq, cf, s->r.ncimg, early);
            stage_submit += now_ns() - t1;
            if (!own) *p = owned;
            if (accepted)
                atomic_fetch_add(&s_submitted, 1);
            else {
                atomic_fetch_add(&s_gpu_fail, 1);
                return 0;
            }
            return 1;
        }
    }
    return 0;
}

/* Another task of the picture. The draws' table is the caller's. */
static int run_part(struct slot *q, unsigned upto)
{
    int rc;
    w_cur_rec = NULL;
    w_clip = 0;
    w_diverged = 0;
    w_cur_n = upto;
    w_dx.rdram = q->rdram;
    w_dx.cand = q->uc;
    w_dx.st.keep = 8u << 20;
    w_dx.st.plain = 1;
    armlet_hle_fe_lock();
    itp_shadow_dx = &w_dx;
    w_mark = q->mark;
    armlet_wide_replay_begin(q->has_wide ? q->wide : NULL);
    rc = armlet_hle_dx_run(&w_dx, q->uc, &q->s0);
    armlet_wide_replay_end();
    itp_shadow_dx = NULL;
    armlet_hle_fe_unlock();
    if (rc != HLE_OK || w_diverged || w_k != upto || w_dx.st.len > w_dx.st.keep) {
        atomic_fetch_add(rc != HLE_OK ? &s_declined : &s_diverged, 1);
        return 0;
    }
    return 1;
}

/* Its textures join the scene's: one memory for all. */
static void take_textures(struct slot *s, const struct slot *q)
{
    unsigned i;
    for (i = 0; i < q->ntex; i++) {
        const uint32_t b = q->tex[i];
        if (s->tmark[b >> 3] & (1u << (b & 7)))
            continue;
        if (!(s->mark[b >> 3] & (1u << (b & 7)))) {
            s->mark[b >> 3] |= (uint8_t)(1u << (b & 7));
            s->blocks[s->nblocks++] = b;
            memcpy(s->rdram + b * BLK, q->rdram + b * BLK, BLK);
        }
        s->tmark[b >> 3] |= (uint8_t)(1u << (b & 7));
        s->tex[s->ntex++] = b;
    }
}

/* The flat tasks the picture began with, replayed as they are. 0: one can't be, and the picture without it would be wrong. */
static int run_pre(struct slot *s)
{
    unsigned i, k;
    pre_size = 0;
    for (k = 0; k < s->npre; k++) {
        struct slot *q = s->pre[k];
        for (i = 0; i < q->r.n; i++) {
            memcpy(q->r.u[i].sub, q->r.u[i].mv, sizeof(q->r.u[i].sub));
            q->r.u[i].ortho = 1;
            q->r.u[i].hw = 1;
        }
        w_cur_units = q->r.u;
        w_k = 0;
        fl_n = 0;
        probe_current = NULL;
        if (!run_part(q, q->r.n))
            return 0;
        if (pre_cap < pre_size + w_dx.st.len) {
            const size_t want = pre_size + (size_t)w_dx.st.len;
            void *larger = realloc(pre_bytes, want);
            if (!larger)
                return 0;
            pre_bytes = (uint8_t *)larger;
            pre_cap = want;
        }
        memcpy(pre_bytes + pre_size, w_dx.st.bytes, (size_t)w_dx.st.len);
        pre_size += (size_t)w_dx.st.len;
        take_textures(s, q);
    }
    return 1;
}

/* The tail's draws are matched and moved with the scene's: one table. 0: no room. */
static int join_tail(struct slot *s)
{
    unsigned i, k;
    for (k = 0; k < s->ntail; k++) {
        struct slot *q = s->tail[k];
        if (s->r.n + q->r.n > MAXU)
            return 0;
        memcpy(s->r.u + s->r.n, q->r.u, q->r.n * sizeof(struct unit));
        for (i = 0; i < q->r.n; i++)
            s->r.u[s->r.n + i].cimg = s->cimg;
        s->r.n += q->r.n;
        take_textures(s, q);
    }
    return 1;
}

static int run_tail(struct slot *s, struct itp_stream *p)
{
    unsigned k, upto = s->own_n;
    for (k = 0; k < s->ntail; k++) {
        struct slot *q = s->tail[k];
        size_t want;
        upto += q->r.n;
        if (!run_part(q, upto))
            return 0;
        want = p->size + (size_t)w_dx.st.len;
        if (p->capacity < want) {
            void *larger = realloc(p->data, want);
            if (!larger)
                return 0;
            p->data = (uint8_t *)larger;
            p->capacity = want;
        }
        memcpy(p->data + p->size, w_dx.st.bytes, (size_t)w_dx.st.len);
        p->size = want;
    }
    return 1;
}

#ifdef __ANDROID__
static void hint_job(uint64_t ns, unsigned count);
static void cores_job(uint64_t ns, unsigned count);
#endif
static void run_job(struct slot *s)
{
#ifdef __ANDROID__
    const int measure_cpu = getenv("N64_P2_WORKER_TRACE") != NULL;
    struct timespec cpu_start, cpu_end;
    const int first_cpu = measure_cpu ? sched_getcpu() : -1;
    const int cpu_ok = measure_cpu && clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_start) == 0;
#endif
    uint64_t t0 = now_ns(), dt;
    atomic_fetch_add(&s_jobs, 1);
    unsigned count = g_ident ? 1 : atomic_load(&point_count);
    if (!run_pre(s))
        count = 0;
    flat_take(s);
    s->own_n = s->r.n;
    if (!join_tail(s))
        count = 0;
    if (s->npre + s->ntail) {
        static int logged;
        atomic_fetch_add(&s_two, 1);
        if (!logged++)
            armlet_log(ITP_INFO, "interp: a picture of %u tasks: %u flat before the scene, %u after it", 1 + s->npre + s->ntail, s->npre, s->ntail);
    }
    for (unsigned point = 0; point < count; ++point)
        if (!replay_point(s, point, count)) break;
    keep_prev(s);
    flat_keep();
    dt = now_ns() - t0;
#ifdef __ANDROID__
    hint_job(dt, count);
    cores_job(dt, count);
#endif
    static uint64_t stage_total;
    static unsigned stage_jobs;
#ifdef __ANDROID__
    if (measure_cpu) {
        static uint64_t cpu_ns;
        static unsigned samples, moved, last[8], other;
        const int valid = cpu_ok && clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_end) == 0;
        const int end_cpu = sched_getcpu();
        if (valid) {
            cpu_ns += (cpu_end.tv_sec - cpu_start.tv_sec) * 1000000000LL +
                      cpu_end.tv_nsec - cpu_start.tv_nsec;
            ++samples;
        }
        if (first_cpu >= 0 && end_cpu >= 0 && first_cpu != end_cpu) ++moved;
        if ((unsigned)end_cpu < 8) ++last[end_cpu];
        else ++other;
        if (stage_jobs == 299) {
            armlet_log(ITP_INFO, "interp: CPU samples=%u meanUs=%llu endCPU=%u,%u,%u,%u,%u,%u,%u,%u other=%u changedEndpoints=%u",
                       samples, (unsigned long long)(samples ? cpu_ns / samples / 1000 : 0),
                       last[0],last[1],last[2],last[3],last[4],last[5],last[6],last[7],other,moved);
            cpu_ns = samples = moved = other = 0;
            memset(last, 0, sizeof last);
        }
    }
#endif
    stage_total += dt;
    if (++stage_jobs == 300) {
        if (getenv("N64_INTERP_CONTROL"))
            armlet_log(ITP_INFO, "interp: worker 300 jobs us/job total=%llu plan=%llu replayWithLock=%llu submitCall=%llu",
                       (unsigned long long)(stage_total / 300000),
                       (unsigned long long)(stage_plan / 300000),
                       (unsigned long long)(stage_shadow / 300000),
                       (unsigned long long)(stage_submit / 300000));
        stage_jobs = 0;
        stage_total = stage_plan = stage_shadow = stage_submit = 0;
    }
    atomic_fetch_add(&s_job_ns, dt);
    if (dt > atomic_load(&s_job_max_ns))
        atomic_store(&s_job_max_ns, dt);
    const uint64_t job_number = atomic_load(&s_jobs);
    if (job_number % 600 == 0 || (job_number % 200 == 0 && getenv("N64_GAP_TRACE")) || (job_number % 50 == 0 && getenv("N64_INTERP_CONTROL") &&
        getenv("N64_P2_JOB_TRACE") && !g_ident))
        log_stats();
}

#ifdef __ANDROID__
/* N64_P2_HINT_US=<us per generated picture>: the worker's own performance hint session (Android 13), its real work time
 * against that target, so the governor sees when it is late. The host's session only knows the emulation thread's load.
 * Open only while the worker has work: closed after half a second without a job (paused, turned off, fast-forward). */
struct AHintManager; struct AHintSession;
static int (*hint_report)(struct AHintSession *, int64_t);
static int (*hint_target)(struct AHintSession *, int64_t);
static void (*hint_end)(struct AHintSession *);
static struct AHintSession *(*hint_create)(struct AHintManager *, const int32_t *, size_t, int64_t);
static struct AHintManager *hint_manager;
static struct AHintSession *hint_session;
static int64_t hint_us;
static unsigned hint_last, hint_opens;

static void hint_find(void)
{
    const char *e = getenv("N64_P2_HINT_US");
    void *lib;
    struct AHintManager *(*manager)(void);
    if (!e || (hint_us = atoi(e)) <= 0)
        return;
    lib = dlopen("libandroid.so", RTLD_NOW);
    if (lib) {
        manager = (struct AHintManager *(*)(void))dlsym(lib, "APerformanceHint_getManager");
        hint_create = (struct AHintSession *(*)(struct AHintManager *, const int32_t *, size_t, int64_t))dlsym(lib, "APerformanceHint_createSession");
        hint_report = (int (*)(struct AHintSession *, int64_t))dlsym(lib, "APerformanceHint_reportActualWorkDuration");
        hint_target = (int (*)(struct AHintSession *, int64_t))dlsym(lib, "APerformanceHint_updateTargetWorkDuration");
        hint_end = (void (*)(struct AHintSession *))dlsym(lib, "APerformanceHint_closeSession");
        if (manager && hint_create && hint_report && hint_target && hint_end)
            hint_manager = manager();
    }
    if (!hint_manager)
        armlet_log(ITP_INFO, "interp: worker performance hint not available");
}

static void hint_open(void)
{
    const int32_t tid = gettid();
    if (!hint_manager || hint_session)
        return;
    hint_session = hint_create(hint_manager, &tid, 1, hint_us * 1000);
    hint_last = 1;
    if (!hint_session)
        hint_manager = NULL;                        /* refused: not asked again */
    if (++hint_opens <= 8 || !hint_session)
        armlet_log(ITP_INFO, "interp: worker performance hint %s, %lld us a picture", hint_session ? "on" : "refused", (long long)hint_us);
}

static void hint_close(void)
{
    if (!hint_session)
        return;
    hint_end(hint_session);
    hint_session = NULL;
    if (hint_opens <= 8)
        armlet_log(ITP_INFO, "interp: worker performance hint off, no work");
}

static void hint_job(uint64_t ns, unsigned count)
{
    if (!ns || !count)
        return;
    hint_open();
    if (!hint_session)
        return;
    if (count != hint_last)
        hint_target(hint_session, hint_us * 1000 * count);
    hint_last = count;
    hint_report(hint_session, (int64_t)ns);
}

/* Without the hint (refused on an RG 55G1, Android 14) the scheduler keeps the worker on the little cores at half their
 * clock: 15 to 17 ms a picture in Paper Mario, which shows its own a few ms after it began. When 30 pictures took over 6 ms
 * each on average (a refresh waits that long, N64_P2_WAIT_US), the worker goes to the big cores (capacity within 80% of the
 * fastest) for the rest of the play. A core 10% or more above the next one is left out: the host keeps it for the emulation
 * thread alone. Else that thread shares them, with its far higher priority. Dev N64_P2_CORES=0: never. */
static void cores_job(uint64_t ns, unsigned count)
{
    static int done;
    static unsigned n;
    static uint64_t sum;
    int cap[CPU_SETSIZE], cpus = 0, top = 0, next = 0, prime = 0, big = 0;
    cpu_set_t set;
    const char *e;
    if (done || !count || hint_session)
        return;
    sum += ns / count;
    if (++n < 30)
        return;
    const unsigned us = (unsigned)(sum / n / 1000);
    n = 0;
    sum = 0;
    if (us <= 6000)
        return;
    done = 1;
    if ((e = getenv("N64_P2_CORES")) && e[0] == '0')
        return;
    for (; cpus < CPU_SETSIZE; cpus++) {
        char path[80];
        FILE *f;
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpus);
        if (!(f = fopen(path, "r")))
            break;
        if (fscanf(f, "%d", &cap[cpus]) != 1)
            cap[cpus] = 0;
        fclose(f);
        if (cap[cpus] > top) {
            next = top;
            top = cap[cpus];
            prime = cpus;
        } else if (cap[cpus] > next)
            next = cap[cpus];
    }
    if (top * 100 < next * 110)
        prime = -1;
    CPU_ZERO(&set);
    for (int i = 0; i < cpus; i++)
        if (top && i != prime && cap[i] * 10 >= top * 8) {
            CPU_SET(i, &set);
            big++;
        }
    if (big < 2 || big == cpus)                     /* one alone is too busy with the renderer's threads */
        return;
    const int ok = sched_setaffinity(0, sizeof(set), &set) == 0;
    armlet_log(ITP_INFO, "interp: worker took %u us a picture: to the %d big cores%s", us, big, ok ? "" : ", refused");
}
#endif

int itp_next_in_work(uint64_t shown)
{
    for (int i = 0; i < NSLOT; i++)
        if (atomic_load(&g_slot[i].state) >= 2 && g_slot[i].previous == shown)
            return 1;
    return 0;
}

int itp_in_work(uint64_t seq)
{
    for (int i = 0; i < NSLOT; i++)
        if (atomic_load(&g_slot[i].state) >= 2 && g_slot[i].seq == seq)
            return 1;
    return 0;
}

static void *worker(void *arg)
{
    (void)arg;
#ifdef __ANDROID__
    hint_find();
#endif
    for (;;) {
        struct slot *s;
        pthread_mutex_lock(&w_mx);
        while (!g_pending) {
#ifdef __ANDROID__
            if (hint_session) {
                struct timespec until;
                clock_gettime(CLOCK_REALTIME, &until);
                until.tv_nsec += 500000000;
                if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; until.tv_sec++; }
                if (pthread_cond_timedwait(&w_cv, &w_mx, &until) && !g_pending) {
                    pthread_mutex_unlock(&w_mx);    /* the emulation thread never waits for this */
                    hint_close();
                    pthread_mutex_lock(&w_mx);
                }
                continue;
            }
#endif
            pthread_cond_wait(&w_cv, &w_mx);
        }
        s = g_pending;
        g_pending = NULL;
        atomic_store(&s->state, 3);
        pthread_mutex_unlock(&w_mx);
        run_job(s);
        let_go(s);
    }
    return NULL;
}

void itp_note_stat(const char *line)
{
    armlet_log(ITP_INFO, "%s", line);
}

#endif
