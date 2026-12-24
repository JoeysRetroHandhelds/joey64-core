/*
 * Joey64 interpolation study, phase P0 (developer only): see interp_trace.h.
 *
 * The file: "JITR", u32 version, then records { u8 type, u8 flags, u16 payload bytes, payload } little-endian. A native task's
 * commands are kept in a provisional buffer until the task commits (armlet_gfx_try_native returned true) and are dropped
 * when it declines, so a failed native attempt and its JIT replay are never both counted. The buffer and the file are
 * bounded: a task whose commands do not fit is written with flag ITR_F_OVERFLOW and no commands; past the file cap the
 * trace stops with a note.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifdef JOEY64_INTERP_TRACE

#include "interp_trace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ITR_VERSION 1
#define ITR_F_OVERFLOW 1
#define ITR_F_REENTERED 2
#define ITR_PROV_BYTES (4u << 20)
#define ITR_MAX_WATCH 16

int itr_on;
__thread int itr_live;
int itr_offered;

static FILE *l_f;
static int l_inited;
static uint64_t l_bytes, l_cap;
static uint8_t *l_prov;
static uint32_t l_prov_n;
static int l_prov_over;
static uint32_t l_task_seq, l_vi_count, l_f3d_runs;
static uint32_t l_task_hdr[8];
static uint64_t l_rdp_hash, l_aud_hash;
static uint32_t l_rdp_words, l_aud_bytes, l_tasks_since_vi;
static uint32_t l_watch[ITR_MAX_WATCH];
static unsigned l_nwatch;
/* N64_ITR_TABLE=base,stride,count,off,off,... (hex): count entries of stride bytes from base, the words at the offsets of each */
#define ITR_MAX_TOFF 8
static uint32_t l_tbase, l_tstride, l_tcount, l_toff[ITR_MAX_TOFF];
static unsigned l_ntoff;

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void fnv(uint64_t *h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint64_t x = *h;
    while (n--) {
        x ^= *b++;
        x *= 0x100000001b3ull;
    }
    *h = x;
}

static void stop(const char *why);

static void out(const void *p, size_t n)
{
    if (!itr_on)
        return;
    if (l_bytes + n > l_cap) {
        stop("file cap reached: trace stopped");
        return;
    }
    fwrite(p, 1, n, l_f);
    l_bytes += n;
}

static void rec(uint8_t type, uint8_t flags, const void *payload, uint16_t n)
{
    uint8_t h[4] = { type, flags, (uint8_t)n, (uint8_t)(n >> 8) };
    out(h, 4);
    out(payload, n);
}

void itr_note(const char *s);
static void note(const char *s)
{
    size_t n = strlen(s);
    if (n > 1000)
        n = 1000;
    rec(ITR_NOTE, 0, s, (uint16_t)n);
}

static void stop(const char *why)
{
    uint8_t h[4];
    size_t n = strlen(why);
    if (!itr_on)
        return;
    h[0] = ITR_NOTE; h[1] = 0; h[2] = (uint8_t)n; h[3] = 0;
    fwrite(h, 1, 4, l_f);
    fwrite(why, 1, n, l_f);
    fflush(l_f);
    itr_on = 0;
}

void itr_init(void)
{
    const char *path, *e;
    char msg[256];
    if (l_inited)
        return;
    l_inited = 1;
    path = getenv("N64_ITR");
    if (!path || !*path)
        return;
    l_f = fopen(path, "wb");
    if (!l_f)
        return;
    setvbuf(l_f, NULL, _IOFBF, 8u << 20);
    l_prov = (uint8_t *)malloc(ITR_PROV_BYTES);
    if (!l_prov) {
        fclose(l_f);
        return;
    }
    e = getenv("N64_ITR_IDENT");                /* the identity replay (hle/interp_ident.c) */
    itr_ident = e && *e == '1';
    e = getenv("N64_ITR_MAX_MB");
    l_cap = (uint64_t)(e ? atoi(e) : 1536) << 20;
    e = getenv("N64_ITR_WATCH");                /* comma-separated RDRAM addresses (hex), read at every present */
    while (e && *e && l_nwatch < ITR_MAX_WATCH) {
        char *end;
        unsigned long a = strtoul(e, &end, 16);
        if (end == e)
            break;
        l_watch[l_nwatch++] = (uint32_t)a & 0x7ffffc;
        e = (*end == ',' || *end == ':') ? end + 1 : end;   /* (':' too: the app's --es env splits at commas) */
    }
    e = getenv("N64_ITR_TABLE");
    if (e && *e) {
        uint32_t v[3 + ITR_MAX_TOFF];
        unsigned k = 0;
        while (*e && k < 3 + ITR_MAX_TOFF) {
            char *end;
            v[k] = (uint32_t)strtoul(e, &end, 16);
            if (end == e)
                break;
            k++;
            e = (*end == ',' || *end == ':') ? end + 1 : end;   /* (':' too: the app's --es env splits at commas) */
        }
        if (k >= 4) {
            l_tbase = v[0] & 0x7ffffc;
            l_tstride = v[1];
            l_tcount = v[2];
            l_ntoff = k - 3;
            memcpy(l_toff, v + 3, l_ntoff * 4);
            if ((uint64_t)l_tcount * l_ntoff * 4 + 16 > 60000)
                l_tcount = (60000 - 16) / (l_ntoff * 4);
        }
    }
    l_rdp_hash = l_aud_hash = 0xcbf29ce484222325ull;
    itr_on = 1;
    fwrite("JITR", 1, 4, l_f);
    { uint32_t v = ITR_VERSION; fwrite(&v, 4, 1, l_f); }
    l_bytes = 8;
    snprintf(msg, sizeof(msg), "trace start: version %d, %u watch words, cap %llu MiB", ITR_VERSION, l_nwatch,
             (unsigned long long)(l_cap >> 20));
    note(msg);
}

void itr_task_begin(const uint32_t *dmem)
{
    /* the OSTask at DMEM 0xfc0 (big-endian words, stored as host words) */
    if (!itr_on)
        return;
    l_task_hdr[0] = ++l_task_seq;
    l_task_hdr[1] = dmem[0xfc0 >> 2];          /* type */
    l_task_hdr[2] = dmem[0xfc4 >> 2];          /* flags */
    l_task_hdr[3] = dmem[0xfd0 >> 2];          /* ucode */
    l_task_hdr[4] = dmem[0xfd8 >> 2];          /* ucode data */
    l_task_hdr[5] = dmem[0xff0 >> 2];          /* data ptr (the display list) */
    l_task_hdr[6] = dmem[0xff4 >> 2];          /* data size */
    l_task_hdr[7] = l_vi_count;
    l_prov_n = 0;
    l_prov_over = 0;
    l_f3d_runs = 0;
    itr_offered = 0;
    itr_live = 1;
}

void itr_task_end(int outcome, const char *why)
{
    uint8_t p[8 * 4 + 2 + 120];
    size_t wn = why ? strlen(why) : 0;
    uint8_t flags = 0;
    itr_live = 0;
    if (!itr_on)
        return;
    l_tasks_since_vi++;
    if (wn > 120)
        wn = 120;
    memcpy(p, l_task_hdr, 32);
    p[32] = (uint8_t)outcome;
    p[33] = (uint8_t)(l_f3d_runs > 255 ? 255 : l_f3d_runs);
    if (wn)
        memcpy(p + 34, why, wn);
    if (outcome == ITR_OUT_NATIVE && l_prov_over)
        flags |= ITR_F_OVERFLOW;
    if (l_f3d_runs > 1)
        flags |= ITR_F_REENTERED;
    rec(ITR_TASK, flags, p, (uint16_t)(34 + wn));
    if (outcome == ITR_OUT_NATIVE && !l_prov_over)
        out(l_prov, l_prov_n);
    l_prov_n = 0;
}

static void prov(uint8_t type, const void *a, size_t an, const void *b, size_t bn)
{
    size_t n = an + bn;
    if (l_prov_over || l_prov_n + 4 + n > ITR_PROV_BYTES) {
        l_prov_over = 1;
        return;
    }
    l_prov[l_prov_n] = type;
    l_prov[l_prov_n + 1] = 0;
    l_prov[l_prov_n + 2] = (uint8_t)n;
    l_prov[l_prov_n + 3] = (uint8_t)(n >> 8);
    memcpy(l_prov + l_prov_n + 4, a, an);
    if (bn)
        memcpy(l_prov + l_prov_n + 4 + an, b, bn);
    l_prov_n += (uint32_t)(4 + n);
}

void itr_f3d_begin(uint32_t build_tag)
{
    uint32_t p[2];
    if (!itr_on || !itr_live)
        return;
    /* a second run inside one task (none expected): only the last run's commands are kept */
    if (l_f3d_runs++) {
        l_prov_n = 0;
        l_prov_over = 0;
    }
    p[0] = build_tag;
    p[1] = l_f3d_runs;
    prov(ITR_UCODE, p, 8, NULL, 0);
}

void itr_cmd(uint32_t addr, uint32_t w0, uint32_t w1, uint32_t depth_kind, uint32_t seg_addr, const uint32_t *payload, unsigned nwords)
{
    uint32_t h[5];
    if (!itr_on || !itr_live)
        return;
    h[0] = addr;
    h[1] = w0;
    h[2] = w1;
    h[3] = seg_addr;
    h[4] = depth_kind;               /* the return-stack depth | the front-end's command kind << 8 */
    prov(ITR_CMD, h, 20, payload, (size_t)nwords * 4);
}

void itr_note(const char *s)
{
    note(s);
}

void itr_rdp_cmd(const uint32_t *words, unsigned n)
{
    if (!itr_on)
        return;
    if (itr_ident_cap)
        itr_ident_words(words, n);
    fnv(&l_rdp_hash, words, (size_t)n * 4);
    l_rdp_words += n;
}

void itr_audio(const void *buf, size_t bytes)
{
    if (!itr_on)
        return;
    fnv(&l_aud_hash, buf, bytes);
    l_aud_bytes += (uint32_t)bytes;
}

void itr_vi(uint32_t origin, uint32_t width, uint32_t status, uint32_t v_current)
{
    uint32_t p[14];
    uint64_t t;
    if (!itr_on)
        return;
    t = now_ns();
    p[0] = ++l_vi_count;
    p[1] = origin;
    p[2] = width;
    p[3] = status;
    p[4] = v_current;
    p[5] = (uint32_t)l_rdp_hash;
    p[6] = (uint32_t)(l_rdp_hash >> 32);
    p[7] = l_rdp_words;
    p[8] = (uint32_t)l_aud_hash;
    p[9] = (uint32_t)(l_aud_hash >> 32);
    p[10] = l_aud_bytes;
    p[11] = l_tasks_since_vi;
    p[12] = (uint32_t)t;
    p[13] = (uint32_t)(t >> 32);
    rec(ITR_VI, 0, p, sizeof(p));
    /* the hashes run on across VIs (a running digest); the counts are per VI */
    l_rdp_words = l_aud_bytes = l_tasks_since_vi = 0;
    if ((l_vi_count % 300) == 0 && l_f)
        fflush(l_f);
}

void itr_present(int swap, int valid, unsigned w, unsigned h, const uint32_t *rdram, uint32_t rdram_size)
{
    uint32_t p[6 + ITR_MAX_WATCH];
    uint64_t t;
    unsigned i;
    if (!itr_on)
        return;
    t = now_ns();
    p[0] = l_vi_count;
    p[1] = (uint32_t)(swap ? 1 : 0) | (uint32_t)(valid ? 2 : 0);
    p[2] = w | (h << 16);
    p[3] = (uint32_t)t;
    p[4] = (uint32_t)(t >> 32);
    p[5] = l_nwatch;
    for (i = 0; i < l_nwatch; i++)
        p[6 + i] = rdram && l_watch[i] < rdram_size ? rdram[l_watch[i] >> 2] : 0;
    rec(ITR_PRESENT, 0, p, (uint16_t)((6 + l_nwatch) * 4));
    if (l_ntoff && rdram) {
        static uint32_t *tb;
        unsigned j, k = 0;
        if (!tb)
            tb = (uint32_t *)malloc(60000);
        if (!tb)
            return;
        tb[k++] = l_tbase;
        tb[k++] = l_tstride;
        tb[k++] = l_tcount;
        tb[k++] = l_ntoff;
        for (i = 0; i < l_tcount; i++)
            for (j = 0; j < l_ntoff; j++) {
                uint32_t a = (l_tbase + i * l_tstride + l_toff[j]) & 0x7ffffc;
                tb[k++] = a < rdram_size ? rdram[a >> 2] : 0;
            }
        rec(ITR_TABLE, 0, tb, (uint16_t)(k * 4));
    }
}

#endif
