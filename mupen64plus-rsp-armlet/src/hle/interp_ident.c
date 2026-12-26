/*
 * Joey64 interpolation study, phase P1 prerequisite (developer only, INTERP_TRACE=1 builds, N64_ITR_IDENT=1 with N64_ITR set):
 * the identity replay. Design 1, a full snapshot:
 * - before a fresh graphics task is offered to the native front-end, its start state (prsp_native_save) and all 8 MiB of
 *   RDRAM are copied into a detached replay context of its own (struct hle_dx, as the background validator uses);
 * - the real task runs as always; the RDP command words parallel-RDP takes during it (the native run streams its lists to the
 *   plugin on each DPC_END, on this thread) are kept;
 * - when the task ran natively, the same build replays it on the copy at weight 1.0 (armlet_hle_dx_run: its own DMEM, IMEM,
 *   RDRAM, SP and DPC registers; nothing reaches the game's RDRAM, the RSP or the video plugin), and the replay's RDP stream
 *   is compared byte for byte with the real one, both normalised as arMLEt's verify compare normalises them (bytes 4..7 of
 *   NO_OP and the syncs, which nothing reads, are zeroed).
 * Results go to the trace as NOTE records ("ident ..."): every mismatch (the first 64 in full) and a running total every 300
 * replays. Costs: the snapshot copy and the replay are timed apart (CLOCK_MONOTONIC).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifdef JOEY64_INTERP_TRACE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "armlet.h"
#include "hle_internal.h"
#include "probe.h"
#include "../interp_trace.h"

int itr_ident;                  /* N64_ITR_IDENT=1 */
int itr_ident_cap;              /* the real task's RDP words are being kept */
uint64_t itr_offer_id;          /* the ucode id the native front-end was offered (dispatch.c) */

static struct hle_dx l_dx;
static PrspNativeSnap l_s0;
static int l_armed, l_ok_init;
static uint8_t *l_raw, *l_real; /* the real task's RDP bytes as parallel-RDP took them; the same normalised */
static size_t l_raw_n, l_raw_cap, l_real_n, l_real_cap;
static struct hle_stream l_rs;  /* the normaliser's command parse state for the real side */
static uint64_t l_n, l_match, l_mismatch, l_declined, l_skipped, l_copy_ns, l_run_ns, l_bytes;
static uint64_t l_max_run_ns;

static uint64_t ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int init_ctx(void)
{
    void *m;
    if (l_ok_init)
        return l_ok_init > 0;
    l_dx.cpu = hle_dx_cpu_new();
    l_dx.dmem = (uint32_t *)calloc(1024, 4);
    l_dx.imem = (uint32_t *)calloc(1024, 4);
    m = mmap(NULL, 0x800000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    l_dx.rdram = m == MAP_FAILED ? NULL : (uint8_t *)m;
    l_dx.st.keep = 8u << 20;
    l_ok_init = l_dx.cpu && l_dx.dmem && l_dx.imem && l_dx.rdram ? 1 : -1;
    if (l_ok_init < 0)
        itr_note("ident: no memory for the replay context; identity replay off");
    return l_ok_init > 0;
}

static void raw_byte(uint8_t byte)
{
    if (l_raw_n == l_raw_cap) {
        l_raw_cap = l_raw_cap ? l_raw_cap * 2 : 1u << 20;
        l_raw = (uint8_t *)realloc(l_raw, l_raw_cap);
        if (!l_raw)
            abort();
    }
    l_raw[l_raw_n++] = byte;
}

/* the same per-byte rule as hle_stream_add (hle_internal.h) */
static void real_byte(uint8_t byte)
{
    struct hle_stream *s = &l_rs;
    if (s->cmd_pos == s->cmd_end) {
        unsigned op = byte & 0x3f;
        s->cmd_pos = 0;
        s->cmd_end = s->size ? s->size(byte) : hle_rdp_cmd_size(op);
        s->ignore_from = hle_rdp_w1_ignored(op) ? 4 : ~0u;
    }
    if (s->cmd_pos >= s->ignore_from && s->cmd_pos < s->ignore_from + 4)
        byte = 0;
    s->cmd_pos++;
    if (l_real_n == l_real_cap) {
        l_real_cap = l_real_cap ? l_real_cap * 2 : 1u << 20;
        l_real = (uint8_t *)realloc(l_real, l_real_cap);
        if (!l_real)
            abort();
    }
    l_real[l_real_n++] = byte;
}

void itr_ident_words(const uint32_t *w, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++) {
        raw_byte((uint8_t)(w[i] >> 24));
        raw_byte((uint8_t)(w[i] >> 16));
        raw_byte((uint8_t)(w[i] >> 8));
        raw_byte((uint8_t)w[i]);
    }
}

void itr_ident_begin(int fresh_gfx, uint32_t sp_pc)
{
    PrspNativeView v;
    uint64_t t0;
    l_armed = 0;
    itr_ident_cap = 0;
    if (!itr_ident || !fresh_gfx || !init_ctx())
        return;
    t0 = ns();
    prsp_native_save(&l_s0);
    prsp_native_view(&v);
    l_s0.pc = sp_pc & 0xfff;                    /* (as the validator: the JIT's own pc field is the last task's until its loop starts) */
    memcpy(l_dx.rdram, v.rdram, 0x800000);
    l_copy_ns += ns() - t0;
    l_raw_n = 0;
    l_armed = 1;
    itr_ident_cap = 1;
}

void itr_ident_end(int native)
{
    const struct hle_ucode *uc;
    uint64_t t0, dt;
    int rc;
    char msg[200];
    itr_ident_cap = 0;
    if (!l_armed)
        return;
    l_armed = 0;
    if (!native) {
        l_skipped++;
        return;
    }
    uc = armlet_hle_find(itr_offer_id);
    if (!uc) {
        l_skipped++;
        return;
    }
    /* the real side normalised with the build's own command sizes, as the replay's stream is */
    {
        size_t i;
        l_real_n = 0;
        hle_stream_reset(&l_rs, uc);
        for (i = 0; i < l_raw_n; i++)
            real_byte(l_raw[i]);
    }
    l_dx.cand = uc;
    l_dx.st.keep = 8u << 20;
    t0 = ns();
    armlet_hle_fe_lock();
    armlet_wide_replay_begin(NULL);
    rc = armlet_hle_dx_run(&l_dx, uc, &l_s0);
    armlet_wide_replay_end();
    armlet_hle_fe_unlock();
    dt = ns() - t0;
    l_run_ns += dt;
    if (dt > l_max_run_ns)
        l_max_run_ns = dt;
    l_n++;
    l_bytes += l_real_n;
    if (rc != HLE_OK) {
        l_declined++;
        if (l_declined <= 64) {
            snprintf(msg, sizeof(msg), "ident: replay %llu declined: %s", (unsigned long long)l_n, l_dx.why ? l_dx.why : "?");
            itr_note(msg);
        }
    } else if (l_dx.st.len == l_real_n && l_dx.st.len <= l_dx.st.keep && !memcmp(l_dx.st.bytes, l_real, l_real_n)) {
        l_match++;
    } else {
        size_t k = 0, m = l_dx.st.len < l_real_n ? (size_t)l_dx.st.len : l_real_n;
        if (m > l_dx.st.keep)
            m = (size_t)l_dx.st.keep;
        while (k < m && l_dx.st.bytes[k] == l_real[k])
            k++;
        l_mismatch++;
        if (l_mismatch <= 64) {
            snprintf(msg, sizeof(msg), "ident: replay %llu MISMATCH: replay %llu bytes, real %zu, first difference at byte %zu (%02x vs %02x)",
                     (unsigned long long)l_n, (unsigned long long)l_dx.st.len, l_real_n, k,
                     k < m ? l_dx.st.bytes[k] : 0, k < m ? l_real[k] : 0);
            itr_note(msg);
        }
    }
    madvise(l_dx.rdram, 0x800000, MADV_DONTNEED);
    if (l_n % 300 == 0) {
        snprintf(msg, sizeof(msg), "ident: %llu replays, %llu exact, %llu mismatched, %llu declined, %llu skipped; %.1f MB compared; copy %.3f ms, replay %.3f ms a task (max %.3f)",
                 (unsigned long long)l_n, (unsigned long long)l_match, (unsigned long long)l_mismatch, (unsigned long long)l_declined,
                 (unsigned long long)l_skipped, l_bytes / 1e6, l_copy_ns / 1e6 / (double)l_n, l_run_ns / 1e6 / (double)l_n, l_max_run_ns / 1e6);
        itr_note(msg);
    }
}

#endif
