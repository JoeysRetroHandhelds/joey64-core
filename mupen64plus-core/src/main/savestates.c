/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - savestates.c                                            *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2012 CasualJames                                        *
 *   Copyright (C) 2009 Olejl Tillin9                                      *
 *   Copyright (C) 2008 Richard42 Tillin9                                  *
 *   Copyright (C) 2002 Hacktarux                                          *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#ifdef USE_SDL
#include <SDL.h>
#include <SDL_thread.h>
#else
#include <pthread.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#if defined(__LIBRETRO__) && !defined(_WIN32)
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#include <semaphore.h>
#include <sched.h>
#define SS_COW 1
#endif
#include <zlib.h>

#define M64P_CORE_PROTOTYPES 1
#include "api/callbacks.h"
#include "api/config.h"
#include "api/m64p_config.h"
#include "api/m64p_types.h"
#include "backends/api/storage_backend.h"
#include "device/device.h"
#include "main/list.h"
#include "main/main.h"
#include "osal/preproc.h"
#include "osd/osd.h"
#include "plugin/plugin.h"
#include "rom.h"
#include "savestates.h"
#ifdef NEW_DYNAREC
#include "device/r4300/new_dynarec/new_dynarec.h"
#endif
#include "util.h"
#include "workqueue.h"

#include <unzip.h>
#include <zip.h>

enum { GB_CART_FINGERPRINT_SIZE = 0x1c };
enum { GB_CART_FINGERPRINT_OFFSET = 0x134 };


static const char* savestate_magic = "M64+SAVE";
/* Joey64: the id a state has for an empty 64DD drive (its registers are in it too), and where a state (1.4 and up) has the id */
static const uint32_t dd_no_disk[1] = { 0x2d2d2d2d };
#define SS_DISK_ID_AT 16789831

/* The id of the disk that was in the 64DD's drive when [data], a whole state, was made, into [id] (5 bytes; "----": an empty
 * drive). 0: not known (no 64DD, or a state older than 1.4). */
__attribute__((visibility("default"))) int joey64_dd_state_id(const void* data, size_t size, char* id)
{
    const unsigned char* h = (const unsigned char*)data;
    if (size < SS_DISK_ID_AT + 4 || memcmp(h, "M64+SAVE", 8) != 0) return 0;
    if ((((uint32_t)h[8] << 24) | ((uint32_t)h[9] << 16) | ((uint32_t)h[10] << 8) | h[11]) < 0x00010400) return 0;
    memcpy(id, h + SS_DISK_ID_AT, 4);
    id[4] = '\0';
    return memcmp(id, "\0\0\0\0", 4) != 0;
}

static const int savestate_latest_version = 0x00010C00;  /* 1.12 */
/* rsp_core.c: what the coming SP event does. Marked in the file: the field held 0 or 1 before. */
extern int joey64_rsp_task_intr;
#define RSP_EVENT_MARK 0x52530000u
static const unsigned char pj64_magic[4] = { 0xC8, 0xA6, 0xD8, 0x23 };

static savestates_job job = savestates_job_nothing;
static savestates_type type = savestates_type_unknown;

// Libretro will re-use fname for the ptr
// This avoids ifdef shenanigans
static char *fname = NULL;

static unsigned int slot = 0;
static int autoinc_save_slot = 0;

#ifdef USE_SDL
static SDL_mutex *savestates_lock;
#else
static pthread_mutex_t savestates_lock;
#endif

struct savestate_work {
    char *filepath;
    char *data;
    size_t size;
    struct work_struct work;
#ifdef __LIBRETRO__
    void *mempointer;
#endif
};

/* Returns the malloc'd full path of the currently selected savestate. */
static char *savestates_generate_path(savestates_type type)
{
    if(fname != NULL) /* A specific path was given. */
    {
        return strdup(fname);
    }
    else /* Use the selected savestate slot */
    {
        char *filepath;
        size_t size = 0;

        switch (type)
        {
            case savestates_type_m64p:
                /* check if old file path exists, if it does then use that */
                filepath = formatstr("%s%s.st%d", get_savestatepath(), ROM_SETTINGS.goodname, slot);
                if (get_file_size(filepath, &size) != file_ok || size == 0)
                {
                    /* else use new path */
                    filepath = formatstr("%s%s.st%d", get_savestatepath(), get_savestatefilename(), slot);
                }
                break;
            case savestates_type_pj64_zip:
                filepath = formatstr("%s%s.pj%d.zip", get_savestatepath(), ROM_PARAMS.headername, slot);
                break;
            case savestates_type_pj64_unc:
                filepath = formatstr("%s%s.pj%d", get_savestatepath(), ROM_PARAMS.headername, slot);
                break;
            default:
                filepath = NULL;
                break;
        }

        return filepath;
    }
}

void savestates_select_slot(unsigned int s)
{
    if(s>9||s==slot)
        return;
    slot = s;
    ConfigSetParameter(g_CoreConfig, "CurrentStateSlot", M64TYPE_INT, &s);
    StateChanged(M64CORE_SAVESTATE_SLOT, slot);

    main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Selected state slot: %d", slot);
}

/* Returns the currently selected save slot. */
unsigned int savestates_get_slot(void)
{
    return slot;
}

/* Sets save state slot autoincrement on or off. */
void savestates_set_autoinc_slot(int b)
{
    autoinc_save_slot = b;
}

void savestates_inc_slot(void)
{
    if(++slot>9)
        slot = 0;
    ConfigSetParameter(g_CoreConfig, "CurrentStateSlot", M64TYPE_INT, &slot);
    StateChanged(M64CORE_SAVESTATE_SLOT, slot);
}

savestates_job savestates_get_job(void)
{
    return job;
}

void savestates_set_job(savestates_job j, savestates_type t, const char *fn)
{
#ifndef __LIBRETRO__
    if (fname != NULL)
    {
        free(fname);
        fname = NULL;
    }
#endif // __LIBRETRO__
    job = j;
    type = t;
#ifndef __LIBRETRO__
    if (fn != NULL)
        fname = strdup(fn);
#else
    pthread_mutex_lock(&savestates_lock);
    fname = (char*)fn;
    pthread_mutex_unlock(&savestates_lock);
#endif // __LIBRETRO__
}

static void savestates_clear_job(void)
{
    savestates_set_job(savestates_job_nothing, savestates_type_unknown, NULL);
}

#define GETARRAY(buff, type, count) \
    (to_little_endian_buffer(buff, sizeof(type),count), \
     buff += count*sizeof(type), \
     (type *)(buff-count*sizeof(type)))
#define COPYARRAY(dst, buff, type, count) \
    memcpy(dst, GETARRAY(buff, type, count), sizeof(type)*count)
#define GETDATA(buff, type) *GETARRAY(buff, type, 1)

/* Joey64 (run-ahead, 2026-11-09): a libretro state is read where the frontend keeps it (no 16 MB copy into a
 * fresh buffer: 7 ms a load on the Thor, page faults included), and RDRAM and the TLB tables are written only
 * where they differ. Only the recompiled code of RDRAM pages whose bytes changed is dropped (as a DMA does), not
 * all of it, unless the TLB tables changed. N64_STATE_FLUSH_ALL=1 drops it all, as before. */
#ifdef __LIBRETRO__
#define SS_FREE(p) ((void)0)
#else
#define SS_FREE(p) free(p)
#endif
static uint8_t ss_changed_pages[RDRAM_MAX_SIZE / 4096];
static int ss_tables_changed;

/* Copies [count] words from [src] over [dst] page by page, only the pages that differ; marks them. */
static void ss_copy_rdram(uint32_t* dst, const unsigned char* src, size_t bytes)
{
    size_t p, pages = bytes / 4096;
    for (p = 0; p < pages; ++p)
    {
        uint8_t* d = (uint8_t*)dst + p * 4096;
        const uint8_t* s = src + p * 4096;
        ss_changed_pages[p] = memcmp(d, s, 4096) != 0;
        if (ss_changed_pages[p])
            memcpy(d, s, 4096);
    }
}

static int ss_load_env(const char* name, int unset)
{
    const char* e = getenv(name);
    return e && e[0] ? e[0] != '0' : unset;
}

/* A load or a save that isn't run-ahead's or rollback's: savestates_load_settle, below. */
static double ss_settled_ms;
static void ss_settle(const char* env)
{
    struct timespec t0, t1;
    ss_settled_ms = 0;
    if (!savestates_load_settle || !ss_load_env(env, 1))
        return;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    savestates_load_settle();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    ss_settled_ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
}

/* The save's wait, but not for a moment of the app's own rewind recording (savestates_rewind_save): it takes one every few
 * frames, and waiting for the GPU each time cost a Mali-G52 4 of every 10 frames. Those moments are taken as before, at
 * worst without the last picture's drawing; they are never written to a file, and going back to one still waits.
 * N64_SAVE_SETTLE=2 (dev): always. */
int savestates_rewind_save;
static void ss_save_settle(void)
{
    const char* e = getenv("N64_SAVE_SETTLE");
    if (!savestates_rewind_save || (e && e[0] == '2'))
        ss_settle("N64_SAVE_SETTLE");
    else
        ss_settled_ms = 0;
}

/* Dev (N64_LOAD_CHECK=1): lets the RDP finish after a load or a save, then counts what no longer is as the state has it. */
static void ss_load_check(const char* what, const uint8_t* dram, const uint8_t* state)
{
    size_t i, n = 0, first = 0, last = 0;
    if (!savestates_load_settle || !ss_load_env("N64_LOAD_CHECK", 0))
        return;
    savestates_load_settle();
    for (i = 0; i < RDRAM_MAX_SIZE; ++i)
        if (dram[i] != state[i]) { if (!n++) first = i; last = i; }
    DebugMessage(M64MSG_INFO, "state %s check: %u bytes of RDRAM changed after the %s%s (0x%06x to 0x%06x); waited %.2f ms before it",
                 what, (unsigned)n, what, n ? "" : ", as it should be", (unsigned)first, (unsigned)last, ss_settled_ms);
}

/* Joey64 (run-ahead, 2026-11-09): the 8 MB of TLB tables are skipped when nothing changed them. A save writes a
 * mark into the unused bytes where flashram state used to be: J64T, this run's number, the tables' generation
 * (g_tlb_lut_gen). Only for run-ahead's own states (savestates_ra_context, set by libretro.c): a save into a buffer
 * that already holds this run's tables at this generation leaves them there, and a load of a state whose tables
 * are at the generation the tables are at now doesn't compare them. Any other state gets the full copy and
 * compare. N64_STATE_TLB_SKIP=0 turns it off. */
int savestates_ra_context;
unsigned int savestates_ra_gen, savestates_loaded_gen; /* the mark's fourth word (savestates.h, audit 3 L2) */
static uint32_t ss_run_id;
static int ss_tlb_skip_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("N64_STATE_TLB_SKIP"); on = !(e && e[0] == '0'); }
    if (!ss_run_id) ss_run_id = ((uint32_t)time(NULL) * 2654435761u) | 1u;
    return on && savestates_ra_context;
}
/* A moment of the frontend's rewind recording too: its buffers go round and each is always a whole moment, the tables and
 * their mark together, so they're written only after a TLB change. It is loaded with the full compare. */
static int ss_tlb_skip_save(void)
{
    const char* e;
    if (savestates_ra_context || !savestates_rewind_save) return ss_tlb_skip_on();
    e = getenv("N64_STATE_TLB_SKIP");
    if (!ss_run_id) ss_run_id = ((uint32_t)time(NULL) * 2654435761u) | 1u;
    return !(e && e[0] == '0');
}
static int ss_tlb_mark_matches(const unsigned char* mark)
{
    uint32_t m[3];
    memcpy(m, mark, sizeof(m));
    return m[0] == 0x5434364Au && m[1] == ss_run_id && m[2] == g_tlb_lut_gen;
}
static unsigned ss_tlb_saves_skipped, ss_tlb_loads_skipped;

/* Joey64 (2026-12-27): RDRAM's upper 4 MB, all zero in a game that doesn't use the Expansion Pak but for the pages at
 * 4 and 6 MB, where the console's start-up code measured the memory; those two are always copied. The mark's fifth word (the
 * last of the unused bytes) says that this run wrote them as zeros: a full copy into such a buffer leaves them there while
 * the game's are still zero, and a put back doesn't compare them. The state is whole either way, and any save that isn't
 * run-ahead's, rollback's or rewind's writes the word as 0. N64_STATE_ZERO_SKIP=0: off. */
#define SS_ZERO_WORD 0x5A34364Au
#define SS_LOW (RDRAM_MAX_SIZE / 2)
#define SS_MARK_AFTER_RDRAM (SP_MEM_SIZE + PIF_RAM_SIZE + 4)
#define SS_PROBE(k) (SS_LOW + (k) * (SS_LOW / 2)) /* k 0 and 1 */
static unsigned ss_zero_saves, ss_zero_loads;
static int ss_zero_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("N64_STATE_ZERO_SKIP"); on = !(e && e[0] == '0'); }
    return on && (savestates_ra_context || savestates_rewind_save);
}
/* rdram: where the state has RDRAM */
static int ss_zero_marked(const unsigned char* rdram)
{
    uint32_t m[5];
    memcpy(m, rdram + RDRAM_MAX_SIZE + SS_MARK_AFTER_RDRAM, sizeof(m));
    return m[0] == 0x5434364Au && ss_run_id && m[1] == ss_run_id && m[4] == SS_ZERO_WORD;
}
/* A game that uses them is known by the page that last had something. */
static int ss_upper_zero(const void* dram)
{
    static size_t last = 0;
    const uint64_t* u = (const uint64_t*)((const uint8_t*)dram + SS_LOW);
    const size_t page = 4096 / sizeof(*u), pages = SS_LOW / 4096;
    size_t n, i;
    for (n = 0; n <= pages; ++n)
    {
        const size_t p = n ? n - 1 : last;
        const uint64_t* w = u + p * page;
        uint64_t any = 0;
        if (p % (pages / 2) == 0) continue; /* SS_PROBE */
        for (i = 0; i < page; ++i) any |= w[i];
        if (any) { last = p; return 0; }
    }
    return 1;
}

/* Joey64 (run-ahead copy-on-write, 2026-11-09): run-ahead's own state (savestates_ra_context == 2: libretro.c, with
 * parallel-RDP's smart sync on) doesn't copy RDRAM's 8 MB. The take waits for the RDP's drawing (smart sync's
 * settle; the copy did that too, faulting on the drawn pages) and makes RDRAM read-only. The first CPU write to a page
 * faults: its bytes go into the state then and it opens again. A page the RDP will draw goes in first too, before
 * the GPU gets the draw (smart sync's set_pages, ra_cow_drawn). The put back waits for the RDP again, opens RDRAM and
 * copies back only those pages. The state's RDRAM is then whole only for those pages: it's run-ahead's alone, put
 * back once. N64_STATE_COW=0: the full copy. */
void (*savestates_rdp_settle)(void);
/* Any other load or save (a slot, the quit state, undo, rewind): the RDP must have finished what it drew before it. On async
 * parallel-RDP a worker copies the drawing back as the GPU finishes it: what landed after a load went over the loaded RDRAM
 * (Donkey Kong 64's state loaded over its intro stopped: a picture over its data), and a save was taken without it. NULL:
 * no parallel-RDP. Dev: N64_LOAD_SETTLE=0 / N64_SAVE_SETTLE=0 without the wait; N64_LOAD_CHECK=1 logs how many bytes
 * changed after each. */
void (*savestates_load_settle)(void);
void (*savestates_rdp_scissor)(uint32_t *words, int restore);
size_t (*savestates_rsp_regs)(void *buf, int restore);
#ifdef SS_COW
static struct
{
    volatile int armed;
    uint8_t* ram;
    uint8_t* buf;
    const uint8_t* state; /* the start of the state buffer buf is in (audit 3 L1) */
    size_t shift, pages;
    uint8_t copied[RDRAM_MAX_SIZE / 4096]; /* 0 not yet, 1 being copied, 2 in the state */
    uint8_t open[RDRAM_MAX_SIZE / 4096];   /* copy-on-write let go of the page (made it writable again) */
    struct sigaction old;
    int installed;
    unsigned cpu, drawn, loads;
    /* Joey64 rollback (mode 3, savestates_ra_context == 3, 2026-11-24): a whole state, its RDRAM copied by a worker
     * thread after the take instead of on the emulation thread (RP5 1.4-2.1 ms, RG477M 1.3-2.0 ms a frame). Pages the
     * game writes, and pages the RDP is about to draw, are copied first, as in mode 2. When the worker is done it
     * opens every page copy-on-write still holds (smart sync's own locked pages were let go of when drawn). A load or
     * the next take waits for it. */
    int full, worker_started;
    volatile int busy, lock;
    sem_t go;
    unsigned full_saves, full_cpu, full_drawn;
    double full_wait_ms;
} ss_cow;

static pthread_t ss_cow_worker_tid;
/* the page the last fault was retried for (mode 3: see the handler). A plain static, not __thread (0.2.8 audit item 6):
 * this .so's TLS block is made on a thread's first touch, which can allocate, and the first touch here is inside the
 * SIGSEGV handler. Shared by the threads that fault (the game's, the RSP's DMA, a draw): at worst a fault on a page
 * another thread just retried goes on to smart sync's handler, which hands pages it doesn't own back the same way. */
static volatile size_t ss_cow_retried = (size_t)-1;

static void ss_cow_lock(void)
{
    while (__atomic_exchange_n(&ss_cow.lock, 1, __ATOMIC_ACQUIRE)) {}
}
static void ss_cow_unlock(void)
{
    __atomic_store_n(&ss_cow.lock, 0, __ATOMIC_RELEASE);
}

/* the page's bytes into the state, once: 1 when this call copied them (the worker, the fault handler and a draw can
 * reach the same page; a second caller waits for the first one's copy) */
static int ss_cow_take(size_t p)
{
    const size_t sz = (size_t)1 << ss_cow.shift;
    uint8_t expect = 0;
    if (__atomic_compare_exchange_n(&ss_cow.copied[p], &expect, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        memcpy(ss_cow.buf + p * sz, ss_cow.ram + p * sz, sz);
        __atomic_store_n(&ss_cow.copied[p], 2, __ATOMIC_RELEASE);
        return 1;
    }
    while (__atomic_load_n(&ss_cow.copied[p], __ATOMIC_ACQUIRE) != 2) {}
    return 0;
}

/* writable again; marked open only after (audit 3 L7: a write from another thread in between finds it not open yet,
 * comes here and finds it done) */
static void ss_cow_open_page(size_t p)
{
    const size_t sz = (size_t)1 << ss_cow.shift;
    ss_cow_lock();
    if (!ss_cow.open[p])
    {
        mprotect(ss_cow.ram + p * sz, sz, PROT_READ | PROT_WRITE);
        __atomic_store_n(&ss_cow.open[p], 1, __ATOMIC_RELEASE);
    }
    ss_cow_unlock();
}

static int ss_cow_done(size_t p)
{
    return __atomic_load_n(&ss_cow.copied[p], __ATOMIC_ACQUIRE) == 2 && __atomic_load_n(&ss_cow.open[p], __ATOMIC_ACQUIRE);
}

static void* ss_cow_worker(void* arg)
{
    { const char *joey_tn = getenv("N64_THREAD_NAMES"); if (joey_tn && *joey_tn == '1') pthread_setname_np(pthread_self(), "j64-sscow"); }
    (void)arg;
    for (;;)
    {
        size_t p, q;
        const size_t sz = (size_t)1 << ss_cow.shift;
        while (sem_wait(&ss_cow.go) != 0) {}
        for (p = 0; p < ss_cow.pages; ++p)
            ss_cow_take(p);
        ss_cow_lock();
        for (p = 0; p < ss_cow.pages; )
        {
            if (ss_cow.open[p]) { ++p; continue; }
            for (q = p; q < ss_cow.pages && !ss_cow.open[q]; ++q) {}
            mprotect(ss_cow.ram + p * sz, (q - p) * sz, PROT_READ | PROT_WRITE);
            for (; p < q; ++p)
                __atomic_store_n(&ss_cow.open[p], 1, __ATOMIC_RELEASE);
        }
        ss_cow_unlock();
        __atomic_store_n(&ss_cow.busy, 0, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void ss_cow_handler(int sig, siginfo_t* info, void* uc)
{
    uint8_t* a = (uint8_t*)info->si_addr;
    if (ss_cow.armed && a >= ss_cow.ram && a < ss_cow.ram + RDRAM_MAX_SIZE)
    {
        size_t p = (size_t)(a - ss_cow.ram) >> ss_cow.shift;
        /* the worker's own reads fault only on a page smart sync shut (PROT_NONE): smart sync's to answer; taking the
         * page here would wait for the worker's own copy of it forever */
        if (!(ss_cow.worker_started && pthread_equal(pthread_self(), ss_cow_worker_tid)))
        {
            if (!ss_cow_done(p))
            {
                if (ss_cow_take(p)) { ss_cow.cpu++; if (ss_cow.full) ss_cow.full_cpu++; }
                ss_cow_open_page(p);
                ss_cow_retried = (size_t)-1;
                return; /* the write runs again, now on an open page */
            }
            /* Mode 3 (2026-11-24): the worker opens pages while the game runs, so a write can fault on a shut page
             * that the worker opens before this handler looks (Odin 2 Portal: an RSP DMA into a page found copied and
             * open, handed on, crashed). Run the access again once; if it faults on the same page again, someone else
             * (smart sync) shut it. */
            if (ss_cow.full && ss_cow_retried != p)
            {
                ss_cow_retried = p;
                return;
            }
        }
    }
    ss_cow_retried = (size_t)-1;
    if (ss_cow.old.sa_flags & SA_SIGINFO)
    {
        if (ss_cow.old.sa_sigaction)
            ss_cow.old.sa_sigaction(sig, info, uc);
    }
    else if (ss_cow.old.sa_handler == SIG_DFL)
    {
        sigaction(sig, &ss_cow.old, NULL);
        raise(sig);
    }
    else if (ss_cow.old.sa_handler != SIG_IGN)
        ss_cow.old.sa_handler(sig);
}

void ra_cow_drawn(uint32_t start, uint32_t end)
{
    size_t p;
    if (!ss_cow.armed || end <= start)
        return;
    if (end > RDRAM_MAX_SIZE) end = RDRAM_MAX_SIZE;
    for (p = start >> ss_cow.shift; p <= ((end - 1) >> ss_cow.shift); ++p)
        if (!ss_cow_done(p))
        {
            if (ss_cow_take(p)) { ss_cow.drawn++; if (ss_cow.full) ss_cow.full_drawn++; }
            ss_cow_open_page(p);
        }
}

static int ss_cow_on(const struct device* dev)
{
    static int on = -1;
    if (on < 0)
    {
        const char* e = getenv("N64_STATE_COW");
        long ps = sysconf(_SC_PAGESIZE);
        on = !(e && e[0] == '0') && ps >= 4096 && (RDRAM_MAX_SIZE % ps) == 0;
        if (on)
        {
            ss_cow.shift = 0;
            while (((size_t)1 << ss_cow.shift) < (size_t)ps) ss_cow.shift++;
            ss_cow.pages = RDRAM_MAX_SIZE >> ss_cow.shift;
        }
    }
    if (!on || (savestates_ra_context != 2 && savestates_ra_context != 3) || !savestates_rdp_settle)
        return 0;
    if (((uintptr_t)dev->rdram.dram & (((uintptr_t)1 << ss_cow.shift) - 1)) != 0)
        return 0;
    if (!ss_cow.installed)
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = ss_cow_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGSEGV, &sa, &ss_cow.old) != 0)
            return 0;
        ss_cow.installed = 1;
    }
    if (savestates_ra_context == 3 && !ss_cow.worker_started)
    {
        pthread_t t;
        if (sem_init(&ss_cow.go, 0, 0) != 0 || pthread_create(&t, NULL, ss_cow_worker, NULL) != 0)
            return 0;
        ss_cow_worker_tid = t;
        pthread_detach(t);
        ss_cow.worker_started = 1;
    }
    return 1;
}

/* RDRAM open again; nothing more goes into the state */
static void ss_cow_disarm(void)
{
    if (!ss_cow.armed)
        return;
    if (__atomic_load_n(&ss_cow.busy, __ATOMIC_ACQUIRE))
    {
        struct timespec w0, w1;
        clock_gettime(CLOCK_MONOTONIC, &w0);
        while (__atomic_load_n(&ss_cow.busy, __ATOMIC_ACQUIRE))
            sched_yield();
        clock_gettime(CLOCK_MONOTONIC, &w1);
        ss_cow.full_wait_ms += (w1.tv_sec - w0.tv_sec) * 1e3 + (w1.tv_nsec - w0.tv_nsec) / 1e6;
    }
    ss_cow.armed = 0;
    __sync_synchronize();
    mprotect(ss_cow.ram, RDRAM_MAX_SIZE, PROT_READ | PROT_WRITE);
}
#endif

static void ss_copy_table(uint32_t* dst, const unsigned char* src, size_t bytes)
{
    if (memcmp(dst, src, bytes) != 0)
    {
        memcpy(dst, src, bytes);
        ss_tables_changed = 1;
    }
}

/* Joey64 (run-ahead, 2026-11-10): Conker changes its TLB every frame, so every run-ahead load found the tables changed
 * and dropped all compiled code (6.4 ms a put back on the Thor, 58.7 fps uncapped with run-ahead 1). With the
 * recompiler and run-ahead's own states, each virtual page whose mapping differs is handled as TLBWI handles it:
 * its old mapping's code dropped, its map entry set from the new one. Anything else (the interpreter, a file or
 * rewind state, N64_RA_TLB_PAGES=0) takes the tables whole and the full flush, as before. */
static unsigned ss_tlb_pages_changed;
static void ss_copy_luts(struct r4300_core* r4300, const unsigned char* src_r, const unsigned char* src_w)
{
#ifdef NEW_DYNAREC
    static int pages_on = -1;
    if (pages_on < 0) { const char* e = getenv("N64_RA_TLB_PAGES"); pages_on = !(e && e[0] == '0'); }
    if (pages_on && savestates_ra_context && r4300->emumode == EMUMODE_DYNAREC)
    {
        uint32_t* r = r4300->cp0.tlb.LUT_r;
        uint32_t* w = r4300->cp0.tlb.LUT_w;
        size_t c, j;
        int drained = 0;
        for (c = 0; c < 0x100000; c += 1024)
        {
            if (!memcmp(r + c, src_r + c * 4, 4096) && !memcmp(w + c, src_w + c * 4, 4096))
                continue;
            for (j = c; j < c + 1024; ++j)
            {
                uint32_t nr, nw;
                memcpy(&nr, src_r + j * 4, 4);
                memcpy(&nw, src_w + j * 4, 4);
                if (r[j] == nr && w[j] == nw)
                    continue;
                if (!drained) { new_dynarec_tlb_drain(); drained = 1; }
                new_dynarec_tlb_page_drop((unsigned)j);
                r[j] = nr;
                w[j] = nw;
                new_dynarec_tlb_page_map((unsigned)j);
                ss_tlb_pages_changed++;
            }
        }
        return;
    }
#endif
    ss_copy_table(r4300->cp0.tlb.LUT_r, src_r, 0x100000 * 4);
    ss_copy_table(r4300->cp0.tlb.LUT_w, src_w, 0x100000 * 4);
}

/* After a load: the jump to the state's PC, and the recompiled code that no longer matches RDRAM dropped. */
static void ss_drop_changed_code(struct r4300_core* r4300, int full)
{
    static int flush_all = -1;
    size_t p;
    /* Dev (N64_LOAD_STATS=1): every 300 loads, the pages changed, those with compiled code, and the time it took */
    static int lstats = -1;
    static unsigned l_loads, l_full, l_changed, l_code;
    static double l_ms;
    struct timespec t0, t1;
    if (lstats < 0) { const char* e = getenv("N64_LOAD_STATS"); lstats = e && e[0] == '1'; }
    if (lstats) clock_gettime(CLOCK_MONOTONIC, &t0);
    if (flush_all < 0)
    {
        const char* e = getenv("N64_STATE_FLUSH_ALL");
        flush_all = e && e[0] == '1';
    }
    /* Only run-ahead's own loads keep the code of unchanged pages: after any other load (a file, the menu, rewind)
     * Cruis'n USA ran 30% slower for good with it kept (Thor, 2026-11-09: 360 vs 530 fps uncapped). */
    if (full || flush_all || ss_tables_changed || !savestates_ra_context)
    {
        invalidate_r4300_cached_code(r4300, 0, 0);
        l_full++;
    }
    else
        for (p = 0; p < RDRAM_MAX_SIZE / 4096; ++p)
            if (ss_changed_pages[p])
            {
                l_changed++;
                if (!r4300->cached_interp.invalid_code[0x80000 + p] || !r4300->cached_interp.invalid_code[0xA0000 + p]) l_code++;
                invalidate_r4300_cached_code(r4300, 0x80000000u + (uint32_t)p * 4096, 4096);
                invalidate_r4300_cached_code(r4300, 0xA0000000u + (uint32_t)p * 4096, 4096);
            }
    if (lstats)
    {
        clock_gettime(CLOCK_MONOTONIC, &t1);
        l_ms += (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        if (++l_loads >= 300)
        {
            DebugMessage(M64MSG_INFO, "load stats: %u loads, %u full flushes, %.1f pages changed, %.1f with code, drop %.3f ms a load, TLB tables skipped in %u saves and %u loads, upper RDRAM in %u and %u, %.1f TLB pages remapped a load",
                l_loads, l_full, l_changed / 300.0, l_code / 300.0, l_ms / 300.0, ss_tlb_saves_skipped, ss_tlb_loads_skipped, ss_zero_saves, ss_zero_loads,
                ss_tlb_pages_changed / 300.0);
            l_loads = l_full = l_changed = l_code = 0; l_ms = 0;
            ss_tlb_saves_skipped = ss_tlb_loads_skipped = ss_zero_saves = ss_zero_loads = 0; ss_tlb_pages_changed = 0;
#ifdef SS_COW
            if (ss_cow.loads)
                DebugMessage(M64MSG_INFO, "copy-on-write states: %u loads, %.1f pages a state from CPU writes, %.1f from RDP draws",
                    ss_cow.loads, ss_cow.cpu / (double)ss_cow.loads, ss_cow.drawn / (double)ss_cow.loads);
            ss_cow.loads = ss_cow.cpu = ss_cow.drawn = 0;
#endif
        }
    }
#ifdef NEW_DYNAREC
    /* The jump cache is emptied on every load, code dropped or not; N64_JC_CHECK=1 checks it (logs every 300 loads). */
    new_dynarec_jc_clear();
    {
        static int check = -1;
        static unsigned loads, left;
        if (check < 0)
        {
            const char* e = getenv("N64_JC_CHECK");
            check = e && e[0] == '1';
        }
        if (check)
        {
            left += new_dynarec_jc_live() != 0;
            if (++loads >= 300)
            {
                DebugMessage(M64MSG_INFO, "jump cache check: %u of %u state loads left entries", left, loads);
                loads = left = 0;
            }
        }
    }
#endif
}
#define PUTARRAY(src, buff, type, count) \
    memcpy(buff, src, sizeof(type)*count); \
    to_little_endian_buffer(buff, sizeof(type), count); \
    buff += count*sizeof(type);

#define PUTDATA(buff, type, value) \
    do { type x = value; PUTARRAY(&x, buff, type, 1); } while(0)

/* From upstream 4f71d580: a queue without its 0xFFFFFFFF end marker (corrupt or foreign state) would make
 * load_eventqueue_infos run past the buffer. Entries are 8 bytes (type, count). */
static int savestates_queue_has_terminator(const char* queue, size_t size)
{
    static const char terminator[4] = { -1, -1, -1, -1 };
    size_t offset;

    for (offset = 0; offset + sizeof(terminator) <= size; offset += 8)
    {
        if (memcmp(queue + offset, terminator, sizeof(terminator)) == 0)
            return 1;
    }

    return 0;
}

#ifndef __LIBRETRO__
int savestates_load_m64p(struct device* dev, char *filepath)
#else
int savestates_load_m64p(struct device* dev, const void *data)
#endif
{
    unsigned char header[44];
    unsigned int version;
    int i;
    uint32_t FCR31;

    size_t savestateSize;
    unsigned char *savestateData, *curr;
    char queue[1024];
    unsigned char using_tlb_data[4];
    unsigned char data_0001_0200[4096]; // 4k for extra state from v1.2
    uint32_t rdp_scissor[2] = { 0, 0 };
    uint32_t rsp_event = 0;

    uint32_t* cp0_regs = r4300_cp0_regs(&dev->r4300.cp0);

#ifdef USE_SDL
    SDL_LockMutex(savestates_lock);
#else
    pthread_mutex_lock(&savestates_lock);
#endif

#ifndef __LIBRETRO__
    gzFile f;
    f = gzopen(filepath, "rb");
    if(f==NULL)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not open state file: %s", filepath);
#ifdef USE_SDL
        SDL_UnlockMutex(savestates_lock);
#endif
        return 0;
    }

    /* Read and check Mupen64Plus magic number. */
    if (gzread(f, header, 44) != 44)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not read header from state file %s", filepath);
        gzclose(f);
#ifdef USE_SDL
        SDL_UnlockMutex(savestates_lock);
#endif
        return 0;
    }
    curr = header;

    if(strncmp((char *)curr, savestate_magic, 8)!=0)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "State file: %s is not a valid Mupen64plus savestate.", filepath);
        gzclose(f);
#ifdef USE_SDL
        SDL_UnlockMutex(savestates_lock);
#endif
        return 0;
    }
#else
    memcpy(header, data, 44);
    curr = header;
    if(strncmp((char *)curr, savestate_magic, 8)!=0)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Savestate is not a valid Mupen64plus savestate.");
        /* unlock like the other early returns: left locked, the emulation thread hung on the next state job */
#ifdef USE_SDL
        SDL_UnlockMutex(savestates_lock);
#else
        pthread_mutex_unlock(&savestates_lock);
#endif
        return 0;
    }
    savestates_loaded_gen = 0;
#ifdef SS_COW
    /* run-ahead's copy-on-write state holds RDRAM only for the pages copied into it, so only its put back may load it
     * (audit 3 L1, 2026-11-11: anything else loaded it with whatever its other pages held, and only logged it) */
    if (ss_cow.armed && ss_cow.state == (const uint8_t*)data && savestates_ra_context != 2 && !ss_cow.full)
    {
        DebugMessage(M64MSG_ERROR, "copy-on-write state loaded outside run-ahead: refused");
#ifdef USE_SDL
        SDL_UnlockMutex(savestates_lock);
#else
        pthread_mutex_unlock(&savestates_lock);
#endif
        return 0;
    }
#endif
#endif

    curr += 8;

    version = *curr++;
    version = (version << 8) | *curr++;
    version = (version << 8) | *curr++;
    version = (version << 8) | *curr++;
    if((version >> 16) != (savestate_latest_version >> 16))
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "State version (%08x) isn't compatible. Please update Mupen64Plus.", version);
#ifndef __LIBRETRO__
        gzclose(f);
#endif
#ifdef USE_SDL
        SDL_UnlockMutex(savestates_lock);
#else
        pthread_mutex_unlock(&savestates_lock);
#endif
        return 0;
    }

    if(memcmp((char *)curr, ROM_SETTINGS.MD5, 32))
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "State ROM MD5 does not match current ROM.");
#ifndef __LIBRETRO__
        gzclose(f);
#endif
#ifdef USE_SDL
        SDL_UnlockMutex(savestates_lock);
#else
        pthread_mutex_unlock(&savestates_lock);
#endif
        return 0;
    }
    curr += 32;

    /* Read the rest of the savestate */
    savestateSize = 16788244;
#ifdef __LIBRETRO__
    savestateData = curr = (unsigned char *)data + 44; /* read in place (Joey64) */
#else
    savestateData = curr = (unsigned char *)malloc(savestateSize);
#endif
    if (savestateData == NULL)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Insufficient memory to load state.");
#ifndef __LIBRETRO__
        gzclose(f);
#endif
#ifdef USE_SDL
        SDL_UnlockMutex(savestates_lock);
#else
        pthread_mutex_unlock(&savestates_lock);
#endif
        return 0;
    }
    if (version == 0x00010000) /* original savestate version */
    {
#ifndef __LIBRETRO__
        if (gzread(f, savestateData, savestateSize) != savestateSize ||
            (gzread(f, queue, sizeof(queue)) % 4) != 0)
        {
            main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not read Mupen64Plus savestate 1.0 data from %s", filepath);
            SS_FREE(savestateData);
            gzclose(f);
#ifdef USE_SDL
            SDL_UnlockMutex(savestates_lock);
#endif
            return 0;
        }
#else
        memcpy(queue, data + 44 + savestateSize, sizeof(queue));
#endif
    }
    else if (version == 0x00010100) // saves entire eventqueue plus 4-byte using_tlb flags
    {
#ifndef __LIBRETRO__
        if (gzread(f, savestateData, savestateSize) != savestateSize ||
            gzread(f, queue, sizeof(queue)) != sizeof(queue) ||
            gzread(f, using_tlb_data, sizeof(using_tlb_data)) != sizeof(using_tlb_data))
        {
            main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not read Mupen64Plus savestate 1.1 data from %s", filepath);
            SS_FREE(savestateData);
            gzclose(f);
#ifdef USE_SDL
            SDL_UnlockMutex(savestates_lock);
#endif
            return 0;
        }
#else
        memcpy(queue, data + 44 + savestateSize, sizeof(queue));
        memcpy(using_tlb_data, data + 44 + savestateSize + sizeof(queue), sizeof(using_tlb_data));
#endif
    }
    else // version >= 0x00010200  saves entire eventqueue, 4-byte using_tlb flags and extra state
    {
#ifndef __LIBRETRO__
        if (gzread(f, savestateData, savestateSize) != (int)savestateSize ||
            gzread(f, queue, sizeof(queue)) != sizeof(queue) ||
            gzread(f, using_tlb_data, sizeof(using_tlb_data)) != sizeof(using_tlb_data) ||
            gzread(f, data_0001_0200, sizeof(data_0001_0200)) != sizeof(data_0001_0200))
        {
            main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not read Mupen64Plus savestate 1.2+ data from %s", filepath);
            SS_FREE(savestateData);
            gzclose(f);
#ifdef USE_SDL
            SDL_UnlockMutex(savestates_lock);
#endif
            return 0;
        }
#else
        memcpy(queue, data + 44 + savestateSize, sizeof(queue));
        memcpy(using_tlb_data, data + 44 + savestateSize + sizeof(queue), sizeof(using_tlb_data));
        memcpy(data_0001_0200, data + 44 + savestateSize + sizeof(queue) + sizeof(using_tlb_data), sizeof(data_0001_0200));
#endif
    }

#ifndef __LIBRETRO__
    gzclose(f);
#endif
#ifdef USE_SDL
    SDL_UnlockMutex(savestates_lock);
#else
    pthread_mutex_unlock(&savestates_lock);
#endif

    if (!savestates_queue_has_terminator(queue, sizeof(queue)))
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Invalid event queue in savestate");
        SS_FREE(savestateData);
        return 0;
    }

    // Parse savestate
    dev->rdram.regs[0][RDRAM_CONFIG_REG]       = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_DEVICE_ID_REG]    = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_DELAY_REG]        = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_MODE_REG]         = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_REF_INTERVAL_REG] = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_REF_ROW_REG]      = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_RAS_INTERVAL_REG] = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_MIN_INTERVAL_REG] = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_ADDR_SELECT_REG]  = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_DEVICE_MANUF_REG] = GETDATA(curr, uint32_t);

    curr += 4; /* Padding from old implementation */
    dev->mi.regs[MI_INIT_MODE_REG] = GETDATA(curr, uint32_t);
    curr += 4; // Duplicate MI init mode flags from old implementation
    dev->mi.regs[MI_VERSION_REG]   = GETDATA(curr, uint32_t);
    dev->mi.regs[MI_INTR_REG]      = GETDATA(curr, uint32_t);
    dev->mi.regs[MI_INTR_MASK_REG] = GETDATA(curr, uint32_t);
    curr += 4; /* Padding from old implementation */
    curr += 8; // Duplicated MI intr flags and padding from old implementation

    dev->pi.regs[PI_DRAM_ADDR_REG]    = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_CART_ADDR_REG]    = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_RD_LEN_REG]       = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_WR_LEN_REG]       = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_STATUS_REG]       = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_LAT_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_PWD_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_PGS_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_RLS_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_LAT_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_PWD_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_PGS_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_RLS_REG] = GETDATA(curr, uint32_t);

    dev->sp.regs[SP_MEM_ADDR_REG]  = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_RD_LEN_REG]    = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_WR_LEN_REG]    = GETDATA(curr, uint32_t);
    curr += 4; /* Padding from old implementation */
    dev->sp.regs[SP_STATUS_REG]    = GETDATA(curr, uint32_t);
    curr += 16; // Duplicated SP flags and padding from old implementation
    dev->sp.regs[SP_DMA_FULL_REG]  = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_DMA_BUSY_REG]  = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_SEMAPHORE_REG] = GETDATA(curr, uint32_t);

    dev->sp.regs2[SP_PC_REG]    = GETDATA(curr, uint32_t);
    dev->sp.regs2[SP_IBIST_REG] = GETDATA(curr, uint32_t);

    dev->si.regs[SI_DRAM_ADDR_REG]      = GETDATA(curr, uint32_t);
    dev->si.regs[SI_PIF_ADDR_RD64B_REG] = GETDATA(curr, uint32_t);
    dev->si.regs[SI_PIF_ADDR_WR64B_REG] = GETDATA(curr, uint32_t);
    dev->si.regs[SI_STATUS_REG]         = GETDATA(curr, uint32_t);

    dev->vi.regs[VI_STATUS_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_ORIGIN_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_WIDTH_REG]   = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_INTR_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_CURRENT_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_BURST_REG]   = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_SYNC_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_H_SYNC_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_LEAP_REG]    = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_H_START_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_START_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_BURST_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_X_SCALE_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_Y_SCALE_REG] = GETDATA(curr, uint32_t);
    dev->vi.delay = GETDATA(curr, uint32_t);
    gfx.viStatusChanged();
    gfx.viWidthChanged();

    dev->ri.regs[RI_MODE_REG]         = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_CONFIG_REG]       = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_CURRENT_LOAD_REG] = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_SELECT_REG]       = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_REFRESH_REG]      = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_LATENCY_REG]      = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_ERROR_REG]        = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_WERROR_REG]       = GETDATA(curr, uint32_t);

    dev->ai.regs[AI_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_LEN_REG]       = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_CONTROL_REG]   = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_STATUS_REG]    = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_DACRATE_REG]   = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_BITRATE_REG]   = GETDATA(curr, uint32_t);
    dev->ai.fifo[1].duration  = GETDATA(curr, uint32_t);
    dev->ai.fifo[1].length = GETDATA(curr, uint32_t);
    dev->ai.fifo[0].duration  = GETDATA(curr, uint32_t);
    dev->ai.fifo[0].length = GETDATA(curr, uint32_t);
    /* best effort initialization of fifo addresses for states older than 1.10, which did not save them
     * (mupen64plus-core PR 1210; since 1.10 they are read with the extra state below)...
     * You might get a small sound "pop" because address might be wrong.
     * Proper initialization requires changes to savestate format
     */
    dev->ai.fifo[0].address = dev->ai.regs[AI_DRAM_ADDR_REG];
    dev->ai.fifo[1].address = dev->ai.regs[AI_DRAM_ADDR_REG];
    dev->ai.samples_format_changed = 1;

    dev->dp.dpc_regs[DPC_START_REG]    = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_END_REG]      = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_CURRENT_REG]  = GETDATA(curr, uint32_t);
    curr += 4; // Padding from old implementation
    dev->dp.dpc_regs[DPC_STATUS_REG]   = GETDATA(curr, uint32_t);
    curr += 12; // Duplicated DPC flags and padding from old implementation
    dev->dp.dpc_regs[DPC_CLOCK_REG]    = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_BUFBUSY_REG]  = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_PIPEBUSY_REG] = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_TMEM_REG]     = GETDATA(curr, uint32_t);

    dev->dp.dps_regs[DPS_TBIST_REG]        = GETDATA(curr, uint32_t);
    dev->dp.dps_regs[DPS_TEST_MODE_REG]    = GETDATA(curr, uint32_t);
    dev->dp.dps_regs[DPS_BUFTEST_ADDR_REG] = GETDATA(curr, uint32_t);
    dev->dp.dps_regs[DPS_BUFTEST_DATA_REG] = GETDATA(curr, uint32_t);

#ifdef SS_COW
    if (ss_cow.armed && savestates_ra_context == 2 && ss_cow.buf == (const uint8_t*)curr)
    {
        /* the copy-on-write state: back only the pages that went into it */
        const size_t sz = (size_t)1 << ss_cow.shift, sub = sz / 4096;
        size_t p, k;
        savestates_rdp_settle();
        ss_cow_disarm();
        memset(ss_changed_pages, 0, sizeof(ss_changed_pages));
        for (p = 0; p < ss_cow.pages; ++p)
            if (ss_cow.copied[p])
                for (k = 0; k < sub; ++k)
                {
                    uint8_t* d = (uint8_t*)dev->rdram.dram + p * sz + k * 4096;
                    const uint8_t* s = (const uint8_t*)curr + p * sz + k * 4096;
                    if (memcmp(d, s, 4096) != 0)
                    {
                        memcpy(d, s, 4096);
                        ss_changed_pages[p * sub + k] = 1;
                    }
                }
        ss_cow.loads++;
    }
    else
    {
        if (ss_cow.armed)
        {
            /* any other load: RDRAM open first (and a copy-on-write state can't be loaded by anything else) */
            if (savestates_rdp_settle) savestates_rdp_settle();
            ss_cow_disarm(); /* (the copy-on-write state itself was refused at the start) */
        }
        else if (savestates_ra_context && savestates_rdp_settle)
            savestates_rdp_settle(); /* run-ahead's full copy: the RDP's drawing in RDRAM before it's compared (OoT drifted without) */
        else if (!savestates_ra_context)
            ss_settle("N64_LOAD_SETTLE");
        if (savestates_ra_context && ss_zero_on() && ss_zero_marked((const unsigned char*)curr) && ss_upper_zero(dev->rdram.dram))
        {
            ss_copy_rdram(dev->rdram.dram, curr, SS_LOW);
            memset(ss_changed_pages + SS_LOW / 4096, 0, SS_LOW / 4096);
            for (i = 0; i < 2; ++i)
            {
                uint8_t* d = (uint8_t*)dev->rdram.dram + SS_PROBE(i);
                const uint8_t* s = (const uint8_t*)curr + SS_PROBE(i);
                if (memcmp(d, s, 4096) == 0) continue;
                memcpy(d, s, 4096);
                ss_changed_pages[SS_PROBE(i) / 4096] = 1;
            }
            ss_zero_loads++;
        }
        else
            ss_copy_rdram(dev->rdram.dram, curr, RDRAM_MAX_SIZE); /* only what differs (Joey64) */
        if (!savestates_ra_context)
            ss_load_check("load", (const uint8_t*)dev->rdram.dram, (const uint8_t*)curr);
    }
    curr += RDRAM_MAX_SIZE;
#else
    ss_copy_rdram(dev->rdram.dram, curr, RDRAM_MAX_SIZE); curr += RDRAM_MAX_SIZE; /* only what differs (Joey64) */
#endif
    COPYARRAY(dev->sp.mem, curr, uint32_t, SP_MEM_SIZE/4);
    COPYARRAY(dev->pif.ram, curr, uint8_t, PIF_RAM_SIZE);

    dev->cart.use_flashram = GETDATA(curr, int32_t);
    {
        const unsigned char* mark = (const unsigned char*)curr;
        uint32_t m[4];
        curr += 4+8+4+4; /* Here there used to be flashram state (now the TLB tables' mark, Joey64) */
        /* by default, reset flashram state here and load it later if available */
        poweron_flashram(&dev->cart.flashram);

        ss_tables_changed = 0;
        memcpy(m, mark, sizeof(m));
        savestates_loaded_gen = m[3];
        if (ss_tlb_skip_on() && ss_tlb_mark_matches(mark))
        {
            curr += 0x100000 * 4 * 2; /* the tables hold what the state's do */
            ss_tlb_loads_skipped++;
        }
        else
        {
            ss_copy_luts(&dev->r4300, curr, curr + 0x100000 * 4); curr += 0x100000 * 4 * 2;
            /* now at the state's generation, if the state is one of this run's; otherwise a new one */
            if (m[0] == 0x5434364Au && m[1] == ss_run_id && ss_run_id)
                g_tlb_lut_gen = m[2];
            else
                tlb_new_gen();
        }
    }

    *r4300_llbit(&dev->r4300) = GETDATA(curr, uint32_t);
    COPYARRAY(r4300_regs(&dev->r4300), curr, int64_t, 32);
    COPYARRAY(cp0_regs, curr, uint32_t, CP0_REGS_COUNT);
    *r4300_mult_lo(&dev->r4300) = GETDATA(curr, int64_t);
    *r4300_mult_hi(&dev->r4300) = GETDATA(curr, int64_t);
    cp1_reg *cp1_regs = r4300_cp1_regs(&dev->r4300.cp1);
    COPYARRAY(&cp1_regs->dword, curr, int64_t, 32);
    *r4300_cp1_fcr0(&dev->r4300.cp1)  = GETDATA(curr, uint32_t);
    FCR31 = GETDATA(curr, uint32_t);
    *r4300_cp1_fcr31(&dev->r4300.cp1) = FCR31;
    set_fpr_pointers(&dev->r4300.cp1, cp0_regs[CP0_STATUS_REG]);
    update_x86_rounding_mode(&dev->r4300.cp1);
#ifdef NEW_DYNAREC
    if (dev->r4300.emumode == EMUMODE_DYNAREC)
        new_dynarec_load_rounding();
#endif

    for (i = 0; i < 32; i++)
    {
        dev->r4300.cp0.tlb.entries[i].mask = GETDATA(curr, int16_t);
        curr += 2;
        dev->r4300.cp0.tlb.entries[i].vpn2 = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].g = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].asid = GETDATA(curr, unsigned char);
        curr += 2;
        dev->r4300.cp0.tlb.entries[i].pfn_even = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].c_even = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].d_even = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].v_even = GETDATA(curr, char);
        curr++;
        dev->r4300.cp0.tlb.entries[i].pfn_odd = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].c_odd = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].d_odd = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].v_odd = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].r = GETDATA(curr, char);

        dev->r4300.cp0.tlb.entries[i].start_even = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].end_even = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].phys_even = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].start_odd = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].end_odd = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].phys_odd = GETDATA(curr, uint32_t);
    }

    generic_jump_to(&dev->r4300, GETDATA(curr, uint32_t)); /* code dropped at the end (ss_drop_changed_code) */

    *r4300_cp0_next_interrupt(&dev->r4300.cp0) = GETDATA(curr, uint32_t);
    curr += 4; /* here there used to be next_vi */
    dev->vi.field = GETDATA(curr, uint32_t);

    // assert(savestateData+savestateSize == curr)

    to_little_endian_buffer(queue, 4, 256);
    load_eventqueue_infos(&dev->r4300.cp0, queue);

#ifdef NEW_DYNAREC
    // Default this to 1, it will be updated by the correct save state version later
    stop_after_jal = 1;

    if (version >= 0x00010100)
    {
        curr = using_tlb_data;
        using_tlb = GETDATA(curr, uint32_t);
    }
#endif

    if (version == 0x00010200)
    {
        union
        {
            uint8_t bytes[8];
            uint64_t force_alignment;
        } aligned;

#define ALIGNED_GETDATA(buff, type) \
    (COPYARRAY(aligned.bytes, buff, uint8_t, sizeof(type)), *(type*)aligned.bytes)

        curr = data_0001_0200;

        /* extra ai state */
        dev->ai.last_read = GETDATA(curr, uint32_t);
        dev->ai.delayed_carry = GETDATA(curr, uint32_t);

        /* extra cart_rom state */
        dev->cart.cart_rom.last_write = GETDATA(curr, uint32_t);
        curr += 4; /* used to be cart_rom.rom_written */

        /* extra sp state */
        rsp_event = GETDATA(curr, uint32_t); /* here there used to be rsp_task_locked (0 or 1) */

        /* extra af-rtc state */
        dev->cart.af_rtc.control = GETDATA(curr, uint16_t);
        dev->cart.af_rtc.now = (time_t)ALIGNED_GETDATA(curr, int64_t);
        dev->cart.af_rtc.last_update_rtc = (time_t)ALIGNED_GETDATA(curr, int64_t);

        /* extra controllers state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            dev->controllers[i].status = GETDATA(curr, uint8_t);
        }

        /* extra rpak state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            uint8_t rpk_state = GETDATA(curr, uint8_t);

            /* init rumble pak state if enabled and not controlled by the input plugin */
            if (ROM_SETTINGS.rumble && !Controls[i].RawData) {
                set_rumble_reg(&dev->rumblepaks[i], rpk_state);
            }
        }

        /* extra tpak state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            char gb_fingerprint[GB_CART_FINGERPRINT_SIZE];
            uint8_t rtc_regs[MBC3_RTC_REGS_COUNT];
            uint8_t rtc_latched_regs[MBC3_RTC_REGS_COUNT];
            uint8_t cam_regs[POCKET_CAM_REGS_COUNT];
            unsigned int rom_bank = 0;
            unsigned int ram_bank = 0;
            unsigned int ram_enable = 0;
            unsigned int mbc1_mode = 0;
            unsigned int rtc_latch = 0;
            time_t rtc_last_time = 0;

            unsigned int enabled = ALIGNED_GETDATA(curr, uint32_t);
            unsigned int bank = ALIGNED_GETDATA(curr, uint32_t);
            unsigned int cart_enabled = ALIGNED_GETDATA(curr, uint32_t);
            unsigned int reset_state = ALIGNED_GETDATA(curr, uint32_t);
            COPYARRAY(gb_fingerprint, curr, uint8_t, GB_CART_FINGERPRINT_SIZE);
            if (gb_fingerprint[0] != 0) {
                rom_bank = ALIGNED_GETDATA(curr, uint32_t);
                ram_bank = ALIGNED_GETDATA(curr, uint32_t);
                ram_enable = ALIGNED_GETDATA(curr, uint32_t);
                mbc1_mode = ALIGNED_GETDATA(curr, uint32_t);
                COPYARRAY(rtc_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
                rtc_latch = ALIGNED_GETDATA(curr, uint32_t);
                COPYARRAY(rtc_latched_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
                rtc_last_time = (time_t)ALIGNED_GETDATA(curr, int64_t);
                COPYARRAY(cam_regs, curr, uint8_t, POCKET_CAM_REGS_COUNT);
            }

            if (ROM_SETTINGS.transferpak && !Controls[i].RawData && (Controls[i].Type == CONT_TYPE_STANDARD)) {

                /* init transferpak state if enabled and not controlled by input plugin */
                dev->transferpaks[i].enabled = enabled;
                dev->transferpaks[i].bank = bank;
                dev->transferpaks[i].cart_enabled = cart_enabled;
                dev->transferpaks[i].reset_state = reset_state;

                /* if it holds a valid cartridge init gbcart */
                if (dev->transferpaks[i].gb_cart != NULL
                 && dev->transferpaks[i].gb_cart->irom_storage != NULL) {
                    const uint8_t* rom = dev->transferpaks[i].gb_cart->irom_storage->data
                                        (dev->transferpaks[i].gb_cart->rom_storage);

                    /* verify that gb cart saved in savestate is the same
                     * as what is currently inserted in transferpak */
                    if (gb_fingerprint[0] != 0
                     && memcmp(gb_fingerprint,
                               rom + GB_CART_FINGERPRINT_OFFSET,
                               GB_CART_FINGERPRINT_SIZE) == 0) {

                        /* init gbcart state */
                        dev->transferpaks[i].gb_cart->rom_bank = rom_bank;
                        dev->transferpaks[i].gb_cart->ram_bank = ram_bank;
                        dev->transferpaks[i].gb_cart->ram_enable = ram_enable;
                        dev->transferpaks[i].gb_cart->mbc1_mode = mbc1_mode;
                        dev->transferpaks[i].gb_cart->rtc.latch = rtc_latch;
                        dev->transferpaks[i].gb_cart->rtc.last_time = rtc_last_time;

                        memcpy(dev->transferpaks[i].gb_cart->rtc.regs, rtc_regs, MBC3_RTC_REGS_COUNT);
                        memcpy(dev->transferpaks[i].gb_cart->rtc.latched_regs, rtc_latched_regs, MBC3_RTC_REGS_COUNT);
                        memcpy(dev->transferpaks[i].gb_cart->cam.regs, cam_regs, POCKET_CAM_REGS_COUNT);
                    }
                    else {
                        DebugMessage(M64MSG_WARNING,
                            "Savestate GB cart mismatch. Current GB cart: %s. Expected GB cart : %s",
                            (rom[GB_CART_FINGERPRINT_OFFSET] == 0x00) ? "(none)" : (const char*)(rom + GB_CART_FINGERPRINT_OFFSET),
                            (gb_fingerprint[0] == 0x00) ? "(none)" : gb_fingerprint);

                        poweron_gb_cart(dev->transferpaks[i].gb_cart);
                    }
                }
            }
        }

        /* extra pif channels state */
        for (i = 0; i < PIF_CHANNELS_COUNT; ++i) {
            int offset = GETDATA(curr, int8_t);
            if (offset >= 0 && offset < PIF_RAM_SIZE) {
                setup_pif_channel(&dev->pif.channels[i], dev->pif.ram + offset,
                    PIF_RAM_SIZE - offset);
            }
            else {
                disable_pif_channel(&dev->pif.channels[i]);
            }
        }

        /* extra vi state */
        dev->vi.count_per_scanline = ALIGNED_GETDATA(curr, uint32_t);

        /* extra si state */
        dev->si.dma_dir = GETDATA(curr, uint8_t);

        /* extra dp state */
        dev->dp.do_on_unfreeze = GETDATA(curr, uint8_t);

        /* extra RDRAM register state */
        for (i = 1; i < RDRAM_MAX_MODULES_COUNT; ++i) {
            dev->rdram.regs[i][RDRAM_CONFIG_REG]       = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DEVICE_ID_REG]    = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DELAY_REG]        = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_MODE_REG]         = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_REF_INTERVAL_REG] = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_REF_ROW_REG]      = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_RAS_INTERVAL_REG] = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_MIN_INTERVAL_REG] = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_ADDR_SELECT_REG]  = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DEVICE_MANUF_REG] = ALIGNED_GETDATA(curr, uint32_t);
        }
    }
    else if (version >= 0x00010300)
    {
        curr = data_0001_0200;

        /* extra ai state */
        dev->ai.last_read = GETDATA(curr, uint32_t);
        dev->ai.delayed_carry = GETDATA(curr, uint32_t);

        /* extra cart_rom state */
        dev->cart.cart_rom.last_write = GETDATA(curr, uint32_t);
        curr +=4; /* used to be cart_rom.rom_written */

        /* extra sp state */
        rsp_event = GETDATA(curr, uint32_t); /* here there used to be rsp_task_locked (0 or 1) */

        /* extra af-rtc state */
        dev->cart.af_rtc.control = GETDATA(curr, uint16_t);
        curr += 2; /* padding to keep things 8-byte aligned */
        dev->cart.af_rtc.now = (time_t)GETDATA(curr, int64_t);
        dev->cart.af_rtc.last_update_rtc = (time_t)GETDATA(curr, int64_t);

        /* extra controllers state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            dev->controllers[i].status = GETDATA(curr, uint8_t);
        }

        /* extra rpak state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            uint8_t rpk_state = GETDATA(curr, uint8_t);

            /* init rumble pak state if enabled and not controlled by the input plugin */
            if (ROM_SETTINGS.rumble && !Controls[i].RawData && (Controls[i].Type == CONT_TYPE_STANDARD)) {
                set_rumble_reg(&dev->rumblepaks[i], rpk_state);
            }
        }

        /* extra tpak state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            char gb_fingerprint[GB_CART_FINGERPRINT_SIZE];
            uint8_t rtc_regs[MBC3_RTC_REGS_COUNT];
            uint8_t rtc_latched_regs[MBC3_RTC_REGS_COUNT];
            uint8_t cam_regs[POCKET_CAM_REGS_COUNT];
            unsigned int rom_bank = 0;
            unsigned int ram_bank = 0;
            unsigned int ram_enable = 0;
            unsigned int mbc1_mode = 0;
            unsigned int rtc_latch = 0;
            time_t rtc_last_time = 0;

            unsigned int enabled = GETDATA(curr, uint32_t);
            unsigned int bank = GETDATA(curr, uint32_t);
            unsigned int cart_enabled = GETDATA(curr, uint32_t);
            unsigned int reset_state = GETDATA(curr, uint32_t);
            COPYARRAY(gb_fingerprint, curr, uint8_t, GB_CART_FINGERPRINT_SIZE);
            if (gb_fingerprint[0] != 0) {
                rom_bank = GETDATA(curr, uint32_t);
                ram_bank = GETDATA(curr, uint32_t);
                ram_enable = GETDATA(curr, uint32_t);
                mbc1_mode = GETDATA(curr, uint32_t);
                rtc_latch = GETDATA(curr, uint32_t);
                rtc_last_time = (time_t)GETDATA(curr, int64_t);
                COPYARRAY(rtc_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
                COPYARRAY(rtc_latched_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
                COPYARRAY(cam_regs, curr, uint8_t, POCKET_CAM_REGS_COUNT);
            }

            if (ROM_SETTINGS.transferpak && !Controls[i].RawData && (Controls[i].Type == CONT_TYPE_STANDARD)) {

                /* init transferpak state if enabled and not controlled by input plugin */
                dev->transferpaks[i].enabled = enabled;
                dev->transferpaks[i].bank = bank;
                dev->transferpaks[i].cart_enabled = cart_enabled;
                dev->transferpaks[i].reset_state = reset_state;

                /* if it holds a valid cartridge init gbcart */
                if (dev->transferpaks[i].gb_cart != NULL
                 && dev->transferpaks[i].gb_cart->irom_storage != NULL) {
                    const uint8_t* rom = dev->transferpaks[i].gb_cart->irom_storage->data
                                        (dev->transferpaks[i].gb_cart->rom_storage);

                    /* verify that gb cart saved in savestate is the same
                     * as what is currently inserted in transferpak */
                    if (gb_fingerprint[0] != 0
                     && memcmp(gb_fingerprint,
                               rom + GB_CART_FINGERPRINT_OFFSET,
                               GB_CART_FINGERPRINT_SIZE) == 0) {

                        /* init gbcart state */
                        dev->transferpaks[i].gb_cart->rom_bank = rom_bank;
                        dev->transferpaks[i].gb_cart->ram_bank = ram_bank;
                        dev->transferpaks[i].gb_cart->ram_enable = ram_enable;
                        dev->transferpaks[i].gb_cart->mbc1_mode = mbc1_mode;
                        dev->transferpaks[i].gb_cart->rtc.latch = rtc_latch;
                        dev->transferpaks[i].gb_cart->rtc.last_time = rtc_last_time;

                        memcpy(dev->transferpaks[i].gb_cart->rtc.regs, rtc_regs, MBC3_RTC_REGS_COUNT);
                        memcpy(dev->transferpaks[i].gb_cart->rtc.latched_regs, rtc_latched_regs, MBC3_RTC_REGS_COUNT);
                        memcpy(dev->transferpaks[i].gb_cart->cam.regs, cam_regs, POCKET_CAM_REGS_COUNT);
                    }
                    else {
                        DebugMessage(M64MSG_WARNING,
                            "Savestate GB cart mismatch. Current GB cart: %s. Expected GB cart : %s",
                            (rom[GB_CART_FINGERPRINT_OFFSET] == 0x00) ? "(none)" : (const char*)(rom + GB_CART_FINGERPRINT_OFFSET),
                            (gb_fingerprint[0] == 0x00) ? "(none)" : gb_fingerprint);

                        poweron_gb_cart(dev->transferpaks[i].gb_cart);
                    }
                }
            }
        }

        /* extra pif channels state */
        for (i = 0; i < PIF_CHANNELS_COUNT; ++i) {
            int offset = GETDATA(curr, int8_t);
            if (offset >= 0 && offset < PIF_RAM_SIZE) {
                setup_pif_channel(&dev->pif.channels[i], dev->pif.ram + offset,
                    PIF_RAM_SIZE - offset);
            }
            else {
                disable_pif_channel(&dev->pif.channels[i]);
            }
        }

        /* extra si state */
        dev->si.dma_dir = GETDATA(curr, uint8_t);

        /* extra dp state */
        dev->dp.do_on_unfreeze = GETDATA(curr, uint8_t);

        /* extra vi state */
        dev->vi.count_per_scanline = GETDATA(curr, uint32_t);

        /* extra RDRAM register state */
        for (i = 1; i < RDRAM_MAX_MODULES_COUNT; ++i) {
            dev->rdram.regs[i][RDRAM_CONFIG_REG]       = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DEVICE_ID_REG]    = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DELAY_REG]        = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_MODE_REG]         = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_REF_INTERVAL_REG] = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_REF_ROW_REG]      = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_RAS_INTERVAL_REG] = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_MIN_INTERVAL_REG] = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_ADDR_SELECT_REG]  = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DEVICE_MANUF_REG] = GETDATA(curr, uint32_t);
        }

        if (version >= 0x00010400) {
            /* verify if DD data is present (and matches what's currently loaded) */
            uint32_t disk_id = GETDATA(curr, uint32_t);

            uint32_t* current_disk_id = (dev->dd.rom_size == 0) ? NULL : (dev->dd.idisk != NULL)
                ? (uint32_t*)(dev->dd.idisk->data(dev->dd.disk) + DD_DISK_ID_OFFSET)
                : (uint32_t*)dd_no_disk;

            if (current_disk_id != NULL && *current_disk_id == disk_id) {
                dev->dd.regs[DD_ASIC_DATA] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_MISC_REG] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_CMD_STATUS] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_CUR_TK] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_BM_STATUS_CTL] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_ERR_SECTOR] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_SEQ_STATUS_CTL] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_CUR_SECTOR] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_HARD_RESET] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_C1_S0] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_HOST_SECBYTE] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_C1_S2] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_SEC_BYTE] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_C1_S4] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_C1_S6] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_CUR_ADDR] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_ID_REG] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_TEST_REG] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_TEST_PIN_SEL] = GETDATA(curr, uint32_t);

                /* C2S buffer is expected to be always zero */
                memset(dev->dd.c2s_buf, 0, 0x400);
                COPYARRAY(dev->dd.ds_buf, curr, uint8_t, 0x100);
                COPYARRAY(dev->dd.ms_ram, curr, uint8_t, 0x40);

                dev->dd.rtc.now = (time_t)GETDATA(curr, int64_t);
                dev->dd.rtc.last_update_rtc = (time_t)GETDATA(curr, int64_t);
                dev->dd.bm_write = (unsigned char)GETDATA(curr, uint32_t);
                dev->dd.bm_reset_held = (unsigned char)GETDATA(curr, uint32_t);
                curr += sizeof(uint32_t); /* was bm_block */
                dev->dd.bm_zone = GETDATA(curr, uint32_t);
                curr += sizeof(uint32_t); /* was bm_track_offset */
            }
            else {
                curr += (3+DD_ASIC_REGS_COUNT)*sizeof(uint32_t) + 0x100 + 0x40 + 2*sizeof(int64_t) + 2*sizeof(unsigned int);
            }
        }

        if (version >= 0x00010500)
        {
#ifdef NEW_DYNAREC
            stop_after_jal = GETDATA(curr, uint32_t);
#else
            curr += sizeof(uint32_t);
#endif
        }

        if (version >= 0x00010700)
        {
            dev->sp.fifo[0].dir = GETDATA(curr, uint32_t);
            dev->sp.fifo[0].length = GETDATA(curr, uint32_t);
            dev->sp.fifo[0].memaddr = GETDATA(curr, uint32_t);
            dev->sp.fifo[0].dramaddr = GETDATA(curr, uint32_t);
            dev->sp.fifo[1].dir = GETDATA(curr, uint32_t);
            dev->sp.fifo[1].length = GETDATA(curr, uint32_t);
            dev->sp.fifo[1].memaddr = GETDATA(curr, uint32_t);
            dev->sp.fifo[1].dramaddr = GETDATA(curr, uint32_t);
        }
        else {
            memset(dev->sp.fifo, 0, SP_DMA_FIFO_SIZE*sizeof(struct sp_dma));
        }

        if (version >= 0x00010800)
        {
            /* extra flashram state */
            COPYARRAY(dev->cart.flashram.page_buf, curr, uint8_t, 128);
            COPYARRAY(dev->cart.flashram.silicon_id, curr, uint32_t, 2);
            dev->cart.flashram.status = GETDATA(curr, uint32_t);
            dev->cart.flashram.erase_page = GETDATA(curr, uint16_t);
            dev->cart.flashram.mode = GETDATA(curr, uint16_t);
        }

        if (version >= 0x00010900)
        {
            /* extra cp0 and cp2 state */
            *r4300_cp0_latch(&dev->r4300.cp0) = GETDATA(curr, uint64_t);
            *r4300_cp2_latch(&dev->r4300.cp2) = GETDATA(curr, uint64_t);
        }

        /* Joey64 (2026-12-08, mupen64plus-core PR 1210): the addresses of the two queued AI DMAs. Older states keep
         * the best effort above (both set to AI_DRAM_ADDR), which could play a wrong buffer after a load: slots, quit
         * and recovery states, rewind, netplay rollback. Same-instance run-ahead already restored them from ra_side. */
        if (version >= 0x00010A00)
        {
            dev->ai.fifo[0].address = GETDATA(curr, uint32_t);
            dev->ai.fifo[1].address = GETDATA(curr, uint32_t);
        }

        /* Joey64 (2026-12-21): the RDP's scissor. A game that sends it once at boot (Space Invaders) drew nothing after
         * a load into a fresh start. */
        if (version >= 0x00010B00)
        {
            rdp_scissor[0] = GETDATA(curr, uint32_t);
            rdp_scissor[1] = GETDATA(curr, uint32_t);
        }

        /* The RSP's registers. libdragon's queue keeps its place in them from one run to the next, so after a load
         * into a fresh start it read commands from the wrong address and the game stopped with an RSP timeout.
         * Skipped when the size isn't this build's (another RSP plugin, another layout). */
        if (version >= 0x00010C00)
        {
            uint32_t rsp_size = GETDATA(curr, uint32_t);
            if (rsp_size != 0 && rsp_size <= SAVESTATES_RSP_REGS_MAX && savestates_rsp_regs &&
                savestates_rsp_regs(NULL, 0) == rsp_size)
            {
                unsigned char rsp_regs[SAVESTATES_RSP_REGS_MAX] __attribute__((aligned(64))); /* vector registers */
                memcpy(rsp_regs, curr, rsp_size);
                savestates_rsp_regs(rsp_regs, 1);
            }
        }
    }
    else
    {
        /* extra ai state */
        dev->ai.last_read = 0;
        dev->ai.delayed_carry = 0;

        /* extra cart_rom state */
        dev->cart.cart_rom.last_write = 0;

        /* extra af-rtc state */
        dev->cart.af_rtc.control = 0x200;
        dev->cart.af_rtc.now = 0;
        dev->cart.af_rtc.last_update_rtc = 0;

        /* extra controllers state */
        for(i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            /* skip controllers handled by the input plugin */
            if (Controls[i].RawData)
                continue;

            dev->controllers[i].flavor->reset(&dev->controllers[i]);

            if (ROM_SETTINGS.rumble && (Controls[i].Type == CONT_TYPE_STANDARD)) {
                poweron_rumblepak(&dev->rumblepaks[i]);
            }
            if (ROM_SETTINGS.transferpak && (Controls[i].Type == CONT_TYPE_STANDARD)) {
                poweron_transferpak(&dev->transferpaks[i]);
            }
        }

        /* extra pif channels state
         * HACK: Assume PIF was in channel processing mode (and not in CIC challenge mode)
         * Try to parse pif ram to setup pif channels
         */
        setup_channels_format(&dev->pif);

        /* extra vi state */
        dev->vi.count_per_scanline = (dev->vi.regs[VI_V_SYNC_REG] == 0)
            ? 1500
            : ((dev->vi.clock / dev->vi.expected_refresh_rate) / (dev->vi.regs[VI_V_SYNC_REG] + 1));

        /* extra si state */
        dev->si.dma_dir = SI_NO_DMA;

        /* extra dp state */
        dev->dp.do_on_unfreeze = 0;

        /* extra rdram state
         * Best effort, copy values from RDRAM module 0 except for DEVICE_ID
         * which is set in accordance with the IPL3 procedure with 2M modules.
         */
        for (i = 0; i < RDRAM_MAX_MODULES_COUNT; ++i) {
            memcpy(dev->rdram.regs[i], dev->rdram.regs[0], RDRAM_REGS_COUNT*sizeof(dev->rdram.regs[0][0]));
            dev->rdram.regs[i][RDRAM_DEVICE_ID_REG] = ri_address_to_id_field(ri_address(i * 0x200000), 0) << 2;
        }

        /* dd state */
        if (dev->dd.rom_size > 0 && dev->dd.idisk != NULL) {
            poweron_dd(&dev->dd);
        }
    }

    /* Zilmar-Spec plugin expect a call with control_id = -1 when RAM processing is done */
    if (input.controllerCommand) {
        input.controllerCommand(-1, NULL);
    }

    /* reset fb state */
    poweron_fb(&dev->dp.fb);

    if (savestates_rdp_scissor)
        savestates_rdp_scissor(version >= 0x00010B00 ? rdp_scissor : NULL, 1);

    /* Joey64: this play's VI refresh, not the one the state was made with */
    vi_refresh_after_state(&dev->vi);
    ai_early_loaded(&dev->ai);

    dev->sp.rsp_task_locked = 0;
    joey64_rsp_task_intr = (rsp_event >> 16) == (RSP_EVENT_MARK >> 16) ? (int)(rsp_event & 0xffff) : 0;
    dev->r4300.cp0.interrupt_unsafe_state = 0;

    *r4300_cp0_last_addr(&dev->r4300.cp0) = *r4300_pc(&dev->r4300);

#ifdef NEW_DYNAREC
    /* Joey64: TLB-mapped code is filed under its physical page (invalidate_block, the write protect in new_dynarec's
     * assembler), so dropping the changed pages drops it too; only a changed TLB (ss_tables_changed) needs a full flush.
     * A full flush on every load cost SM64 5.4 ms a run-ahead frame on the Thor. N64_STATE_TLB_FULL=1: the old way. */
    {
        static int tlb_full = -1;
        if (tlb_full < 0) { const char* e = getenv("N64_STATE_TLB_FULL"); tlb_full = e && e[0] == '1'; }
        ss_drop_changed_code(&dev->r4300, tlb_full && using_tlb != 0);
    }
#else
    ss_drop_changed_code(&dev->r4300, 0);
#endif

    SS_FREE(savestateData);

#ifndef __LIBRETRO__
    main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "State loaded from: %s", namefrompath(filepath));
#endif
    return 1;
}

static int savestates_load_pj64(struct device* dev,
                                char *filepath, void *handle,
                                int (*read_func)(void *, void *, size_t))
{
    char buffer[1024];
    unsigned int vi_timer, SaveRDRAMSize;
    size_t i;
    uint32_t FCR31;

    unsigned char header[8];
    unsigned char RomHeader[0x40];

    size_t savestateSize;
    unsigned char *savestateData, *curr;

    uint32_t* cp0_regs = r4300_cp0_regs(&dev->r4300.cp0);

    /* Read and check Project64 magic number. */
    if (!read_func(handle, header, 8))
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not read header from Project64 savestate %s", filepath);
        return 0;
    }

    curr = header;
    if (memcmp(curr, pj64_magic, 4) != 0)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "State file: %s is not a valid Project64 savestate. Unrecognized file format.", filepath);
        return 0;
    }
    curr += 4;

    SaveRDRAMSize = GETDATA(curr, uint32_t);
    if (SaveRDRAMSize != 0x400000 && SaveRDRAMSize != RDRAM_MAX_SIZE)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT,
            "Invalid Project64 state RDRAM size.");
        return 0;
    }

    /* Read the rest of the savestate into memory. */
    savestateSize = SaveRDRAMSize + 0x2754;
    savestateData = curr = (unsigned char *)malloc(savestateSize);
    if (savestateData == NULL)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Insufficient memory to load state.");
        return 0;
    }
    if (!read_func(handle, savestateData, savestateSize))
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not read savestate data from Project64 savestate %s", filepath);
        free(savestateData);
        return 0;
    }

    // check ROM header
    COPYARRAY(RomHeader, curr, unsigned int, 0x40/4);
    if(memcmp(RomHeader, dev->cart.cart_rom.rom, 0x40) != 0)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "State ROM header does not match current ROM.");
        free(savestateData);
        return 0;
    }

    // vi_timer
    vi_timer = GETDATA(curr, uint32_t);

    // Program Counter
    *r4300_cp0_last_addr(&dev->r4300.cp0) = GETDATA(curr, uint32_t);

    // GPR
    COPYARRAY(r4300_regs(&dev->r4300), curr, int64_t, 32);

    // FPR
    cp1_reg *cp1_regs = r4300_cp1_regs(&dev->r4300.cp1);
    COPYARRAY(&cp1_regs->dword, curr, int64_t, 32);

    // CP0
    COPYARRAY(cp0_regs, curr, uint32_t, CP0_REGS_COUNT);

    set_fpr_pointers(&dev->r4300.cp1, cp0_regs[CP0_STATUS_REG]);

    // Initialze the interrupts
    vi_timer += cp0_regs[CP0_COUNT_REG];
    *r4300_cp0_next_interrupt(&dev->r4300.cp0) = (cp0_regs[CP0_COMPARE_REG] < vi_timer)
                  ? cp0_regs[CP0_COMPARE_REG]
                  : vi_timer;

    dev->vi.field = 0;
    *((unsigned int*)&buffer[0]) = VI_INT;
    *((unsigned int*)&buffer[4]) = vi_timer;
    *((unsigned int*)&buffer[8]) = COMPARE_INT;
    *((unsigned int*)&buffer[12]) = cp0_regs[CP0_COMPARE_REG];
    *((unsigned int*)&buffer[16]) = 0xFFFFFFFF;

    load_eventqueue_infos(&dev->r4300.cp0, buffer);

    // FPCR
    *r4300_cp1_fcr0(&dev->r4300.cp1) = GETDATA(curr, uint32_t);
    curr += 30 * 4; // FCR1...FCR30 not supported
    FCR31 = GETDATA(curr, uint32_t);
    *r4300_cp1_fcr31(&dev->r4300.cp1) = FCR31;
    update_x86_rounding_mode(&dev->r4300.cp1);
#ifdef NEW_DYNAREC
    if (dev->r4300.emumode == EMUMODE_DYNAREC)
        new_dynarec_load_rounding();
#endif

    // hi / lo
    *r4300_mult_hi(&dev->r4300) = GETDATA(curr, int64_t);
    *r4300_mult_lo(&dev->r4300) = GETDATA(curr, int64_t);

    // rdram register
    dev->rdram.regs[0][RDRAM_CONFIG_REG]       = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_DEVICE_ID_REG]    = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_DELAY_REG]        = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_MODE_REG]         = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_REF_INTERVAL_REG] = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_REF_ROW_REG]      = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_RAS_INTERVAL_REG] = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_MIN_INTERVAL_REG] = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_ADDR_SELECT_REG]  = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_DEVICE_MANUF_REG] = GETDATA(curr, uint32_t);

    // sp_register
    dev->sp.regs[SP_MEM_ADDR_REG]  = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_RD_LEN_REG]    = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_WR_LEN_REG]    = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_STATUS_REG]    = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_DMA_FULL_REG]  = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_DMA_BUSY_REG]  = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_SEMAPHORE_REG] = GETDATA(curr, uint32_t);
    dev->sp.regs2[SP_PC_REG]    = GETDATA(curr, uint32_t);
    dev->sp.regs2[SP_IBIST_REG] = GETDATA(curr, uint32_t);

    // dpc_register
    dev->dp.dpc_regs[DPC_START_REG]    = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_END_REG]      = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_CURRENT_REG]  = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_STATUS_REG]   = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_CLOCK_REG]    = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_BUFBUSY_REG]  = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_PIPEBUSY_REG] = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_TMEM_REG]     = GETDATA(curr, uint32_t);
    (void)GETDATA(curr, uint32_t); // Dummy read
    (void)GETDATA(curr, uint32_t); // Dummy read

    // mi_register
    dev->mi.regs[MI_INIT_MODE_REG] = GETDATA(curr, uint32_t);
    dev->mi.regs[MI_VERSION_REG]   = GETDATA(curr, uint32_t);
    dev->mi.regs[MI_INTR_REG]      = GETDATA(curr, uint32_t);
    dev->mi.regs[MI_INTR_MASK_REG] = GETDATA(curr, uint32_t);

    // vi_register
    dev->vi.regs[VI_STATUS_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_ORIGIN_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_WIDTH_REG]   = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_INTR_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_CURRENT_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_BURST_REG]   = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_SYNC_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_H_SYNC_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_LEAP_REG]    = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_H_START_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_START_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_BURST_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_X_SCALE_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_Y_SCALE_REG] = GETDATA(curr, uint32_t);
    // TODO vi delay?
    gfx.viStatusChanged();
    gfx.viWidthChanged();

    dev->vi.count_per_scanline = (dev->vi.regs[VI_V_SYNC_REG] == 0)
        ? 1500
        : ((dev->vi.clock / dev->vi.expected_refresh_rate) / (dev->vi.regs[VI_V_SYNC_REG] + 1));

    /* extra si state */
    dev->si.dma_dir = SI_NO_DMA;

    /* extra dp state */
    dev->dp.do_on_unfreeze = 0;

    // ai_register
    dev->ai.regs[AI_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_LEN_REG]       = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_CONTROL_REG]   = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_STATUS_REG]    = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_DACRATE_REG]   = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_BITRATE_REG]   = GETDATA(curr, uint32_t);
    dev->ai.samples_format_changed = 1;

    /* extra ai state */
    dev->ai.last_read = 0;
    dev->ai.delayed_carry = 0;
    ai_early_loaded(&dev->ai);

    // pi_register
    dev->pi.regs[PI_DRAM_ADDR_REG]    = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_CART_ADDR_REG]    = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_RD_LEN_REG]       = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_WR_LEN_REG]       = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_STATUS_REG]       = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_LAT_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_PWD_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_PGS_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_RLS_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_LAT_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_PWD_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_PGS_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_RLS_REG] = GETDATA(curr, uint32_t);
    read_func(handle, dev->pi.regs, PI_REGS_COUNT*sizeof(dev->pi.regs[0]));

    /* extra cart_rom state */
    dev->cart.cart_rom.last_write = 0;

    // ri_register
    dev->ri.regs[RI_MODE_REG]         = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_CONFIG_REG]       = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_CURRENT_LOAD_REG] = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_SELECT_REG]       = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_REFRESH_REG]      = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_LATENCY_REG]      = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_ERROR_REG]        = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_WERROR_REG]       = GETDATA(curr, uint32_t);

    // si_register
    dev->si.regs[SI_DRAM_ADDR_REG]      = GETDATA(curr, uint32_t);
    dev->si.regs[SI_PIF_ADDR_RD64B_REG] = GETDATA(curr, uint32_t);
    dev->si.regs[SI_PIF_ADDR_WR64B_REG] = GETDATA(curr, uint32_t);
    dev->si.regs[SI_STATUS_REG]         = GETDATA(curr, uint32_t);

    // tlb
    memset(dev->r4300.cp0.tlb.LUT_r, 0, 0x400000);
    memset(dev->r4300.cp0.tlb.LUT_w, 0, 0x400000);
    tlb_new_gen();
    for (i=0; i < 32; i++)
    {
        unsigned int MyPageMask, MyEntryHi, MyEntryLo0, MyEntryLo1;

        (void)GETDATA(curr, uint32_t); // Dummy read - EntryDefined
        MyPageMask = GETDATA(curr, uint32_t);
        MyEntryHi = GETDATA(curr, uint32_t);
        MyEntryLo0 = GETDATA(curr, uint32_t);
        MyEntryLo1 = GETDATA(curr, uint32_t);

        // This is copied from TLBWI instruction
        dev->r4300.cp0.tlb.entries[i].g = (MyEntryLo0 & MyEntryLo1 & 1);
        dev->r4300.cp0.tlb.entries[i].pfn_even = (MyEntryLo0 & 0x3FFFFFC0) >> 6;
        dev->r4300.cp0.tlb.entries[i].pfn_odd = (MyEntryLo1 & 0x3FFFFFC0) >> 6;
        dev->r4300.cp0.tlb.entries[i].c_even = (MyEntryLo0 & 0x38) >> 3;
        dev->r4300.cp0.tlb.entries[i].c_odd = (MyEntryLo1 & 0x38) >> 3;
        dev->r4300.cp0.tlb.entries[i].d_even = (MyEntryLo0 & 0x4) >> 2;
        dev->r4300.cp0.tlb.entries[i].d_odd = (MyEntryLo1 & 0x4) >> 2;
        dev->r4300.cp0.tlb.entries[i].v_even = (MyEntryLo0 & 0x2) >> 1;
        dev->r4300.cp0.tlb.entries[i].v_odd = (MyEntryLo1 & 0x2) >> 1;
        dev->r4300.cp0.tlb.entries[i].asid = (MyEntryHi & 0xFF);
        dev->r4300.cp0.tlb.entries[i].vpn2 = (MyEntryHi & 0xFFFFE000) >> 13;
        //dev->r4300.cp0.tlb.entries[i].r = (MyEntryHi & 0xC000000000000000LL) >> 62;
        dev->r4300.cp0.tlb.entries[i].mask = (MyPageMask & 0x1FFE000) >> 13;

        dev->r4300.cp0.tlb.entries[i].start_even = dev->r4300.cp0.tlb.entries[i].vpn2 << 13;
        dev->r4300.cp0.tlb.entries[i].end_even = dev->r4300.cp0.tlb.entries[i].start_even+
          (dev->r4300.cp0.tlb.entries[i].mask << 12) + 0xFFF;
        dev->r4300.cp0.tlb.entries[i].phys_even = dev->r4300.cp0.tlb.entries[i].pfn_even << 12;

        dev->r4300.cp0.tlb.entries[i].start_odd = dev->r4300.cp0.tlb.entries[i].end_even+1;
        dev->r4300.cp0.tlb.entries[i].end_odd = dev->r4300.cp0.tlb.entries[i].start_odd+
          (dev->r4300.cp0.tlb.entries[i].mask << 12) + 0xFFF;
        dev->r4300.cp0.tlb.entries[i].phys_odd = dev->r4300.cp0.tlb.entries[i].pfn_odd << 12;

        tlb_map(&dev->r4300.cp0.tlb, i);
    }

    // pif ram
    COPYARRAY(dev->pif.ram, curr, uint8_t, PIF_RAM_SIZE);

    /* extra pif channels state
     * HACK: Assume PIF was in channel processing mode (and not in CIC challenge mode)
     * Try to parse pif ram to setup pif channels
     */
    setup_channels_format(&dev->pif);

    /* Zilmar-Spec plugin expect a call with control_id = -1 when RAM processing is done */
    if (input.controllerCommand) {
        input.controllerCommand(-1, NULL);
    }

    // RDRAM
    memset(dev->rdram.dram, 0, RDRAM_MAX_SIZE);
    COPYARRAY(dev->rdram.dram, curr, uint32_t, SaveRDRAMSize/4);

    // DMEM + IMEM
    COPYARRAY(dev->sp.mem, curr, uint32_t, SP_MEM_SIZE/4);

    // The following values should not matter because we don't have any AI interrupt
    // dev->ai.fifo[1].delay = 0; dev->ai.fifo[1].length = 0;
    // dev->ai.fifo[0].delay = 0; dev->ai.fifo[0].length = 0;

    // The following is not available in PJ64 savestate. Keep the values as is.
    // dev->dp.dps_regs[DPS_TBIST_REG] = 0; dev->dp.dps_regs[DPS_TEST_MODE_REG] = 0;
    // dev->dp.dps_regs[DPS_BUFTEST_ADDR_REG] = 0; dev->dp.dps_regs[DPS_BUFTEST_DATA_REG] = 0; *r4300_llbit(&dev->r4300) = 0;

    // No flashram info in pj64 savestate.
    poweron_flashram(&dev->cart.flashram);

    dev->sp.rsp_task_locked = 0;
    joey64_rsp_task_intr = 0;
    dev->r4300.cp0.interrupt_unsafe_state = 0;

    /* extra fb state */
    poweron_fb(&dev->dp.fb);

    /* extra af-rtc state */
    dev->cart.af_rtc.control = 0x200;
    dev->cart.af_rtc.now = 0;
    dev->cart.af_rtc.last_update_rtc = 0;

    /* extra controllers state */
    for(i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
        /* skip controllers handled by the input plugin */
        if (Controls[i].RawData)
            continue;

        dev->controllers[i].flavor->reset(&dev->controllers[i]);

        if (ROM_SETTINGS.rumble && (Controls[i].Type == CONT_TYPE_STANDARD)) {
            poweron_rumblepak(&dev->rumblepaks[i]);
        }
        if (ROM_SETTINGS.transferpak && (Controls[i].Type == CONT_TYPE_STANDARD)) {
            poweron_transferpak(&dev->transferpaks[i]);
        }
    }

    /* extra rdram state
     * Best effort, copy values from RDRAM module 0 except for DEVICE_ID
     * which is set in accordance with the IPL3 procedure with 2M modules.
     */
    for (i = 0; i < (SaveRDRAMSize / 0x200000); ++i) {
        memcpy(dev->rdram.regs[i], dev->rdram.regs[0], RDRAM_REGS_COUNT*sizeof(dev->rdram.regs[0][0]));
        dev->rdram.regs[i][RDRAM_DEVICE_ID_REG] = ri_address_to_id_field(ri_address(i * 0x200000), 0) << 2;
    }

    /* dd state */
    if (dev->dd.rom_size > 0 && dev->dd.idisk != NULL) {
        poweron_dd(&dev->dd);
    }

    savestates_load_set_pc(&dev->r4300, *r4300_cp0_last_addr(&dev->r4300.cp0));

    // assert(savestateData+savestateSize == curr)

    free(savestateData);
    return 1;
}

static int read_data_from_zip(void *zip, void *buffer, size_t length)
{
    int err = unzReadCurrentFile((unzFile)zip, buffer, (unsigned)length);
    return (err >= 0) && ((size_t)err == length);
}

static int savestates_load_pj64_zip(struct device* dev, char *filepath)
{
    char szFileName[256], szExtraField[256], szComment[256];
    unzFile zipstatefile = NULL;
    unz_file_info fileinfo;
    int ret = 0;

    /* Open the .zip file. */
    zipstatefile = unzOpen(filepath);
    if (zipstatefile == NULL ||
        unzGoToFirstFile(zipstatefile) != UNZ_OK ||
        unzGetCurrentFileInfo(zipstatefile, &fileinfo, szFileName, 255, szExtraField, 255, szComment, 255) != UNZ_OK ||
        unzOpenCurrentFile(zipstatefile) != UNZ_OK)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Zip error. Could not open state file: %s", filepath);
        goto clean_and_exit;
    }

    if (!savestates_load_pj64(dev, filepath, zipstatefile, read_data_from_zip))
        goto clean_and_exit;

    main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "State loaded from: %s", namefrompath(filepath));
    ret = 1;

    clean_and_exit:
        if (zipstatefile != NULL)
            unzClose(zipstatefile);
        return ret;
}

static int read_data_from_file(void *file, void *buffer, size_t length)
{
    return fread(buffer, 1, length, file) == length;
}

static int savestates_load_pj64_unc(struct device* dev, char *filepath)
{
    FILE *f;

    /* Open the file. */
    f = fopen(filepath, "rb");
    if (f == NULL)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not open state file: %s", filepath);
        return 0;
    }

    if (!savestates_load_pj64(dev, filepath, f, read_data_from_file))
    {
        fclose(f);
        return 0;
    }

    main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "State loaded from: %s", namefrompath(filepath));
    fclose(f);
    return 1;
}

static savestates_type savestates_detect_type(char *filepath)
{
    unsigned char magic[4];
    FILE *f = fopen(filepath, "rb");
    if (f == NULL)
    {
        DebugMessage(M64MSG_STATUS, "Could not open state file %s\n", filepath);
        return savestates_type_unknown;
    }

    if (fread(magic, 1, 4, f) != 4)
    {
        fclose(f);
        DebugMessage(M64MSG_STATUS, "Could not read from state file %s\n", filepath);
        return savestates_type_unknown;
    }

    fclose(f);

    if (magic[0] == 0x1f && magic[1] == 0x8b) // GZIP header
        return savestates_type_m64p;
    else if (memcmp(magic, "PK\x03\x04", 4) == 0) // ZIP header
        return savestates_type_pj64_zip;
    else if (memcmp(magic, pj64_magic, 4) == 0) // PJ64 header
        return savestates_type_pj64_unc;
    else
    {
        DebugMessage(M64MSG_STATUS, "Unknown state file type %s\n", filepath);
        return savestates_type_unknown;
    }
}

int savestates_load(void)
{
    int ret = 0;
    struct device* dev = &g_dev;

#ifndef __LIBRETRO__
    FILE *fPtr = NULL;
    char *filepath = NULL;

    if (fname == NULL) // For slots, autodetect the savestate type
    {
        // try M64P type first
        type = savestates_type_m64p;
        filepath = savestates_generate_path(type);
        fPtr = fopen(filepath, "rb"); // can I open this?
        if (fPtr == NULL)
        {
            free(filepath);
            // try PJ64 zipped type second
            type = savestates_type_pj64_zip;
            filepath = savestates_generate_path(type);
            fPtr = fopen(filepath, "rb"); // can I open this?
            if (fPtr == NULL)
            {
                free(filepath);
                // finally, try PJ64 uncompressed
                type = savestates_type_pj64_unc;
                filepath = savestates_generate_path(type);
                fPtr = fopen(filepath, "rb"); // can I open this?
                if (fPtr == NULL)
                {
                    free(filepath);
                    filepath = NULL;
                    main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "No Mupen64Plus/PJ64 state file found for slot %i", slot);
                    type = savestates_type_unknown;
                }
            }
        }
    }
    else // filename of state file to load was set explicitly in 'fname'
    {
        // detect type if unknown
        if (type == savestates_type_unknown)
        {
            type = savestates_detect_type(fname);
        }
        filepath = savestates_generate_path(type);
        if (filepath != NULL)
            fPtr = fopen(filepath, "rb"); // can I open this?
        if (fPtr == NULL)
        {
            if (filepath != NULL)
                main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Failed to open savestate file %s", filepath);
            if (filepath != NULL)
                free(filepath);
            filepath = NULL;
        }
    }
    if (fPtr != NULL)
        fclose(fPtr);

    if (filepath != NULL)
    {
        switch (type)
        {
            case savestates_type_m64p: ret = savestates_load_m64p(dev, filepath); break;
            case savestates_type_pj64_zip: ret = savestates_load_pj64_zip(dev, filepath); break;
            case savestates_type_pj64_unc: ret = savestates_load_pj64_unc(dev, filepath); break;
            default: ret = 0; break;
        }
        free(filepath);
        filepath = NULL;
    }
#else
    if(fname)
    {
        ret = savestates_load_m64p(dev, fname);
        fname = NULL;
    } else {
        ret = 0;
    }
#endif // __LIBRETRO__

    // deliver callback to indicate completion of state loading operation
    StateChanged(M64CORE_STATE_LOADCOMPLETE, ret);

    savestates_clear_job();

    return ret;
}

static void savestates_save_m64p_work(struct work_struct *work)
{
    struct savestate_work *save = container_of(work, struct savestate_work, work);

#ifdef USE_SDL
    SDL_LockMutex(savestates_lock);
#else
    pthread_mutex_lock(&savestates_lock);
#endif

#ifndef __LIBRETRO__
    // Write the state to a GZIP file
    gzFile f;
    int gzres;
    f = gzopen(save->filepath, "wb");

    if (f==NULL)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not open state file: %s", save->filepath);
        free(save->data);
        StateChanged(M64CORE_STATE_SAVECOMPLETE, 0);
        return;
    }

    gzres = gzwrite(f, save->data, save->size);
    if ((gzres < 0) || ((size_t)gzres != save->size))
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not write data to state file: %s", save->filepath);
        gzclose(f);
        free(save->data);
        StateChanged(M64CORE_STATE_SAVECOMPLETE, 0);
        return;
    }

    gzclose(f);
    main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Saved state to: %s", namefrompath(save->filepath));
#else
    /* built in place (Joey64) */
#endif
#ifndef __LIBRETRO__
    free(save->data);
#endif
#ifndef __LIBRETRO__
    free(save->filepath);
#endif
    free(save);

#ifdef USE_SDL
    SDL_UnlockMutex(savestates_lock);
#else
    StateChanged(M64CORE_STATE_SAVECOMPLETE, 1);
    pthread_mutex_unlock(&savestates_lock);
#endif
}

#ifndef __LIBRETRO__
int savestates_save_m64p(const struct device* dev, char *filepath)
#else
int savestates_save_m64p(const struct device* dev, void *data)
#endif
{
    int zero = 0; /* the upper 4 MB in this state are zeros (SS_ZERO_WORD) */
    unsigned char outbuf[4];
    int i;

    char queue[1024];

    struct savestate_work *save;
    char *curr;

    /* OK to cast away const qualifier */
    const uint32_t* cp0_regs = r4300_cp0_regs((struct cp0*)&dev->r4300.cp0);

    save = malloc(sizeof(*save));
    if (!save) {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Insufficient memory to save state.");
        StateChanged(M64CORE_STATE_SAVECOMPLETE, 0);
        return 0;
    }

#ifndef __LIBRETRO__
    save->filepath = strdup(filepath);
#else
    save->mempointer = data;
#endif

    if(autoinc_save_slot)
        savestates_inc_slot();

    memset(queue, 0, sizeof(queue)); /* Joey64: no stack bytes past the queue's end (same states compare equal) */
    save_eventqueue_infos(&dev->r4300.cp0, queue);

    // Allocate memory for the save state data
    save->size = 16788288 + sizeof(queue) + 4 + 4096;
#ifdef __LIBRETRO__
    save->data = curr = save->mempointer; /* straight into the frontend's buffer (Joey64) */
#else
    save->data = curr = malloc(save->size);
#endif
    if (save->data == NULL)
    {
        free(save->filepath);
        free(save);
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Insufficient memory to save state.");
        StateChanged(M64CORE_STATE_SAVECOMPLETE, 0);
        return 0;
    }

    /* Joey64: not for run-ahead's own state (savestates_ra_context): its buffer is only ever put back by this core, and
     * the 16.8 MB clear was most of the take (and would wipe the TLB tables and their mark the skip looks for). */
    /* Nor for a rewind moment, 30 of them a second: all of it is written below but for the few bytes after the TLB tables,
     * cleared there. */
    if (!savestates_ra_context && !savestates_rewind_save)
        memset(save->data, 0, save->size);

    // Write the save state data to memory
    PUTARRAY(savestate_magic, curr, unsigned char, 8);

    outbuf[0] = (savestate_latest_version >> 24) & 0xff;
    outbuf[1] = (savestate_latest_version >> 16) & 0xff;
    outbuf[2] = (savestate_latest_version >>  8) & 0xff;
    outbuf[3] = (savestate_latest_version >>  0) & 0xff;
    PUTARRAY(outbuf, curr, unsigned char, 4);

    PUTARRAY(ROM_SETTINGS.MD5, curr, char, 32);

    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_CONFIG_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_DEVICE_ID_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_DELAY_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_MODE_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_REF_INTERVAL_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_REF_ROW_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_RAS_INTERVAL_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_MIN_INTERVAL_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_ADDR_SELECT_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_DEVICE_MANUF_REG]);

    PUTDATA(curr, uint32_t, 0); // Padding from old implementation
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_INIT_MODE_REG]);
    PUTDATA(curr, uint8_t,  dev->mi.regs[MI_INIT_MODE_REG] & 0x7F);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INIT_MODE_REG] & 0x80) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INIT_MODE_REG] & 0x100) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INIT_MODE_REG] & 0x200) != 0);
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_VERSION_REG]);
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_INTR_REG]);
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_INTR_MASK_REG]);
    PUTDATA(curr, uint32_t, 0); //Padding from old implementation
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x1) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x2) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x4) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x8) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x10) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x20) != 0);
    PUTDATA(curr, uint16_t, 0); // Padding from old implementation

    PUTDATA(curr, uint32_t, dev->pi.regs[PI_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_CART_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_RD_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_WR_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_LAT_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_PWD_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_PGS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_RLS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_LAT_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_PWD_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_PGS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_RLS_REG]);

    PUTDATA(curr, uint32_t, dev->sp.regs[SP_MEM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_RD_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_WR_LEN_REG]);
    PUTDATA(curr, uint32_t, 0); /* Padding from old implementation */
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_STATUS_REG]);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x1) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x2) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x4) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x8) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x10) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x20) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x40) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x80) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x100) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x200) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x400) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x800) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x1000) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x2000) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x4000) != 0);
    PUTDATA(curr, uint8_t, 0);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_DMA_FULL_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_DMA_BUSY_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_SEMAPHORE_REG]);

    PUTDATA(curr, uint32_t, dev->sp.regs2[SP_PC_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs2[SP_IBIST_REG]);

    PUTDATA(curr, uint32_t, dev->si.regs[SI_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->si.regs[SI_PIF_ADDR_RD64B_REG]);
    PUTDATA(curr, uint32_t, dev->si.regs[SI_PIF_ADDR_WR64B_REG]);
    PUTDATA(curr, uint32_t, dev->si.regs[SI_STATUS_REG]);

    PUTDATA(curr, uint32_t, dev->vi.regs[VI_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_ORIGIN_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_WIDTH_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_INTR_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_CURRENT_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_BURST_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_SYNC_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_H_SYNC_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_LEAP_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_H_START_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_START_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_BURST_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_X_SCALE_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_Y_SCALE_REG]);
    PUTDATA(curr, uint32_t, dev->vi.delay);

    PUTDATA(curr, uint32_t, dev->ri.regs[RI_MODE_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_CONFIG_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_CURRENT_LOAD_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_SELECT_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_REFRESH_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_LATENCY_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_ERROR_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_WERROR_REG]);

    PUTDATA(curr, uint32_t, dev->ai.regs[AI_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_CONTROL_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_DACRATE_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_BITRATE_REG]);
    PUTDATA(curr, uint32_t, dev->ai.fifo[1].duration);
    PUTDATA(curr, uint32_t    , dev->ai.fifo[1].length);
    PUTDATA(curr, uint32_t, dev->ai.fifo[0].duration);
    PUTDATA(curr, uint32_t    , dev->ai.fifo[0].length);

    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_START_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_END_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_CURRENT_REG]);
    PUTDATA(curr, uint32_t, 0); /* Padding from old implementation */
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_STATUS_REG]);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x1) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x2) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x4) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x8) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x10) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x20) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x40) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x80) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x100) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x200) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x400) != 0);
    PUTDATA(curr, uint8_t, 0);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_CLOCK_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_BUFBUSY_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_PIPEBUSY_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_TMEM_REG]);

    PUTDATA(curr, uint32_t, dev->dp.dps_regs[DPS_TBIST_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dps_regs[DPS_TEST_MODE_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dps_regs[DPS_BUFTEST_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dps_regs[DPS_BUFTEST_DATA_REG]);

#ifdef SS_COW
    if (ss_cow.armed)
    {
        /* a state taken while the last one is still armed: RDRAM open again first */
        if (savestates_rdp_settle) savestates_rdp_settle();
        ss_cow_disarm();
    }
    if (ss_cow_on(dev))
    {
        savestates_rdp_settle(); /* the RDP's drawing in RDRAM before it goes read-only */
        ss_cow.ram = (uint8_t*)dev->rdram.dram;
        ss_cow.buf = (uint8_t*)curr;
        ss_cow.state = (const uint8_t*)data;
        memset(ss_cow.copied, 0, sizeof(ss_cow.copied));
        memset(ss_cow.open, 0, sizeof(ss_cow.open));
        ss_cow.full = savestates_ra_context == 3;
        __sync_synchronize();
        if (mprotect(ss_cow.ram, RDRAM_MAX_SIZE, PROT_READ) == 0)
        {
            ss_cow.armed = 1;
            if (ss_cow.full)
            {
                __atomic_store_n(&ss_cow.busy, 1, __ATOMIC_RELEASE);
                sem_post(&ss_cow.go);
                if (++ss_cow.full_saves >= 600)
                {
                    DebugMessage(M64MSG_INFO, "rollback states: %u taken, pages copied first for CPU writes %.1f, for RDP draws %.1f a state; waited for the copy %.3f ms a state",
                                 ss_cow.full_saves, (double)ss_cow.full_cpu / ss_cow.full_saves,
                                 (double)ss_cow.full_drawn / ss_cow.full_saves, ss_cow.full_wait_ms / ss_cow.full_saves);
                    ss_cow.full_saves = ss_cow.full_cpu = ss_cow.full_drawn = 0;
                    ss_cow.full_wait_ms = 0;
                }
            }
        }
        else
            memcpy(curr, dev->rdram.dram, RDRAM_MAX_SIZE);
        curr += RDRAM_MAX_SIZE;
    }
    else
    {
        /* N64_RB_TIMING=1 (dev, 2026-11-24): split a full-copy state's cost into the RDP settle and the RDRAM copy */
        static int rbt = -1;
        static double rbt_settle, rbt_copy;
        static unsigned rbt_n;
        struct timespec t0, t1, t2;
        if (rbt < 0) { const char* e = getenv("N64_RB_TIMING"); rbt = e && e[0] == '1'; }
        if (rbt) clock_gettime(CLOCK_MONOTONIC, &t0);
        if (savestates_ra_context && savestates_rdp_settle)
            savestates_rdp_settle(); /* run-ahead's full copy: the RDP's drawing in RDRAM first (OoT drifted without) */
        else if (!savestates_ra_context)
            ss_save_settle();
        if (rbt) clock_gettime(CLOCK_MONOTONIC, &t1);
        zero = ss_zero_on() && ss_upper_zero(dev->rdram.dram);
        if (zero && ss_zero_marked((const unsigned char*)curr))
        {
            memcpy(curr, dev->rdram.dram, SS_LOW);
            for (i = 0; i < 2; ++i)
                memcpy(curr + SS_PROBE(i), (const uint8_t*)dev->rdram.dram + SS_PROBE(i), 4096);
            curr += RDRAM_MAX_SIZE;
            ss_zero_saves++;
        }
        else
        {
            PUTARRAY(dev->rdram.dram, curr, uint32_t, RDRAM_MAX_SIZE/4); /* a macro of two statements */
        }
        if (!savestates_ra_context && !savestates_rewind_save) /* (the check waits: it would hide what a save after it misses) */
            ss_load_check("save", (const uint8_t*)dev->rdram.dram, (const uint8_t*)curr - RDRAM_MAX_SIZE);
        if (rbt)
        {
            clock_gettime(CLOCK_MONOTONIC, &t2);
            rbt_settle += (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
            rbt_copy += (t2.tv_sec - t1.tv_sec) * 1e3 + (t2.tv_nsec - t1.tv_nsec) / 1e6;
            if (++rbt_n >= 300)
            {
                DebugMessage(M64MSG_INFO, "state timing: %u full-copy saves, RDP settle %.3f ms, RDRAM copy %.3f ms a save",
                             rbt_n, rbt_settle / rbt_n, rbt_copy / rbt_n);
                rbt_n = 0; rbt_settle = rbt_copy = 0;
            }
        }
    }
#else
    PUTARRAY(dev->rdram.dram, curr, uint32_t, RDRAM_MAX_SIZE/4);
#endif
    PUTARRAY(dev->sp.mem, curr, uint32_t, SP_MEM_SIZE/4);
    PUTARRAY(dev->pif.ram, curr, uint8_t, PIF_RAM_SIZE);

    PUTDATA(curr, int32_t, dev->cart.use_flashram);
    {
        unsigned char* mark = (unsigned char*)curr;
        uint32_t m[5];
        curr += 4+8+4+4; // Here used to be flashram state (now the TLB tables' mark, Joey64)
        if (ss_tlb_skip_save() && ss_tlb_mark_matches(mark))
        {
            curr += 0x100000 * 4 * 2; /* already in this buffer */
            ss_tlb_saves_skipped++;
        }
        else
        {
            PUTARRAY(dev->r4300.cp0.tlb.LUT_r, curr, uint32_t, 0x100000);
            PUTARRAY(dev->r4300.cp0.tlb.LUT_w, curr, uint32_t, 0x100000);
        }
        if (!ss_run_id) ss_run_id = ((uint32_t)time(NULL) * 2654435761u) | 1u;
        m[0] = 0x5434364Au; m[1] = ss_run_id; m[2] = g_tlb_lut_gen; m[3] = savestates_ra_gen; m[4] = zero ? SS_ZERO_WORD : 0;
        memcpy(mark, m, sizeof(m));
        if (savestates_rewind_save && !savestates_ra_context)
        {
            memset(curr, 0, save->size - (size_t)(curr - (char*)save->data));
        }
    }

    /* OK to cast away const qualifier */
    PUTDATA(curr, uint32_t, *r4300_llbit((struct r4300_core*)&dev->r4300));
    PUTARRAY(r4300_regs((struct r4300_core*)&dev->r4300), curr, int64_t, 32);
    PUTARRAY(cp0_regs, curr, uint32_t, CP0_REGS_COUNT);
    PUTDATA(curr, int64_t, *r4300_mult_lo((struct r4300_core*)&dev->r4300));
    PUTDATA(curr, int64_t, *r4300_mult_hi((struct r4300_core*)&dev->r4300));

    const cp1_reg *cp1_regs = r4300_cp1_regs((struct cp1*)&dev->r4300.cp1);
    PUTARRAY(&cp1_regs->dword, curr, int64_t, 32);

    PUTDATA(curr, uint32_t, *r4300_cp1_fcr0((struct cp1*)&dev->r4300.cp1));
    PUTDATA(curr, uint32_t, *r4300_cp1_fcr31((struct cp1*)&dev->r4300.cp1));
    for (i = 0; i < 32; i++)
    {
        PUTDATA(curr, int16_t, dev->r4300.cp0.tlb.entries[i].mask);
        PUTDATA(curr, int16_t, 0);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].vpn2);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].g);
        PUTDATA(curr, unsigned char, dev->r4300.cp0.tlb.entries[i].asid);
        PUTDATA(curr, int16_t, 0);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].pfn_even);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].c_even);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].d_even);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].v_even);
        PUTDATA(curr, char, 0);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].pfn_odd);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].c_odd);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].d_odd);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].v_odd);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].r);

        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].start_even);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].end_even);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].phys_even);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].start_odd);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].end_odd);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].phys_odd);
    }
    PUTDATA(curr, uint32_t, *r4300_pc((struct r4300_core*)&dev->r4300));

    PUTDATA(curr, uint32_t, *r4300_cp0_next_interrupt((struct cp0*)&dev->r4300.cp0));
    PUTDATA(curr, uint32_t, 0); /* here there used to be next_vi */
    PUTDATA(curr, uint32_t, dev->vi.field);

    to_little_endian_buffer(queue, 4, sizeof(queue)/4);
    PUTARRAY(queue, curr, char, sizeof(queue));

#ifdef NEW_DYNAREC
    PUTDATA(curr, uint32_t, using_tlb);
#else
    PUTDATA(curr, uint32_t, 0);
#endif

    PUTDATA(curr, uint32_t, dev->ai.last_read);
    ai_early_saved(&dev->ai);
    PUTDATA(curr, uint32_t, dev->ai.delayed_carry);

    PUTDATA(curr, uint32_t, dev->cart.cart_rom.last_write);
    PUTDATA(curr, uint32_t, 0); /* used to be cart_rom.rom_written */

    /* What the coming SP event does (rsp_core.c). Here there used to be rsp_task_locked (0 or 1). */
    PUTDATA(curr, uint32_t, joey64_rsp_task_intr ? RSP_EVENT_MARK | (uint32_t)joey64_rsp_task_intr : 0);

    PUTDATA(curr, uint16_t, dev->cart.af_rtc.control);
    PUTDATA(curr, uint16_t, 0); /* padding to keep things aligned */
    PUTDATA(curr, int64_t, dev->cart.af_rtc.now);
    PUTDATA(curr, int64_t, dev->cart.af_rtc.last_update_rtc);

    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
        PUTDATA(curr, uint8_t, dev->controllers[i].status);
    }

    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
        PUTDATA(curr, uint8_t, dev->rumblepaks[i].state);
    }

    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
        PUTDATA(curr, uint32_t, dev->transferpaks[i].enabled);
        PUTDATA(curr, uint32_t, dev->transferpaks[i].bank);
        PUTDATA(curr, uint32_t, dev->transferpaks[i].cart_enabled);
        PUTDATA(curr, uint32_t, dev->transferpaks[i].reset_state);

        if (dev->transferpaks[i].gb_cart == NULL) {
            uint8_t gb_fingerprint[GB_CART_FINGERPRINT_SIZE];
            memset(gb_fingerprint, 0, GB_CART_FINGERPRINT_SIZE);
            PUTARRAY(gb_fingerprint, curr, uint8_t, GB_CART_FINGERPRINT_SIZE);
        }
        else {
            uint8_t* rom = dev->transferpaks[i].gb_cart->irom_storage->data(dev->transferpaks[i].gb_cart->rom_storage);
            PUTARRAY(rom + GB_CART_FINGERPRINT_OFFSET, curr, uint8_t, GB_CART_FINGERPRINT_SIZE);

            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->rom_bank);
            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->ram_bank);
            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->ram_enable);
            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->mbc1_mode);
            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->rtc.latch);
            PUTDATA(curr, int64_t, dev->transferpaks[i].gb_cart->rtc.last_time);

            PUTARRAY(dev->transferpaks[i].gb_cart->rtc.regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
            PUTARRAY(dev->transferpaks[i].gb_cart->rtc.latched_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);

            PUTARRAY(dev->transferpaks[i].gb_cart->cam.regs, curr, uint8_t, POCKET_CAM_REGS_COUNT);
        }
    }

    for (i = 0; i < PIF_CHANNELS_COUNT; ++i) {
       PUTDATA(curr, int8_t, (dev->pif.channels[i].tx == NULL)
               ? (int8_t)-1
               : (int8_t)(dev->pif.channels[i].tx - dev->pif.ram));
    }

    PUTDATA(curr, uint8_t, dev->si.dma_dir);

    PUTDATA(curr, uint8_t, dev->dp.do_on_unfreeze);

    PUTDATA(curr, uint32_t, dev->vi.count_per_scanline);

    for (i = 1; i < RDRAM_MAX_MODULES_COUNT; ++i) {
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_CONFIG_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_DEVICE_ID_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_DELAY_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_MODE_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_REF_INTERVAL_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_REF_ROW_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_RAS_INTERVAL_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_MIN_INTERVAL_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_ADDR_SELECT_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_DEVICE_MANUF_REG]);
    }

    uint32_t* disk_id = (dev->dd.rom_size == 0) ? NULL : (dev->dd.idisk != NULL)
        ? (uint32_t*)(dev->dd.idisk->data(dev->dd.disk) + DD_DISK_ID_OFFSET)
        : (uint32_t*)dd_no_disk;
    if (disk_id != NULL && (size_t)(curr - save->data) != SS_DISK_ID_AT)
        DebugMessage(M64MSG_ERROR, "savestate: the disk's id is at %u", (unsigned)(curr - save->data));

    if (disk_id == NULL) {
        PUTDATA(curr, uint32_t, 0);
        curr += (3+DD_ASIC_REGS_COUNT)*sizeof(uint32_t) + 0x100 + 0x40 + 2*sizeof(int64_t) + 2*sizeof(uint32_t);
    }
    else {
        PUTDATA(curr, uint32_t, *disk_id);

        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_DATA]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_MISC_REG]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_CMD_STATUS]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_CUR_TK]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_BM_STATUS_CTL]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_ERR_SECTOR]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_SEQ_STATUS_CTL]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_CUR_SECTOR]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_HARD_RESET]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_C1_S0]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_HOST_SECBYTE]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_C1_S2]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_SEC_BYTE]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_C1_S4]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_C1_S6]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_CUR_ADDR]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_ID_REG]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_TEST_REG]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_TEST_PIN_SEL]);

        PUTARRAY(dev->dd.ds_buf, curr, uint8_t, 0x100);
        PUTARRAY(dev->dd.ms_ram, curr, uint8_t, 0x40);

        PUTDATA(curr, int64_t, (int64_t)dev->dd.rtc.now);
        PUTDATA(curr, int64_t, (int64_t)dev->dd.rtc.last_update_rtc);
        PUTDATA(curr, uint32_t, dev->dd.bm_write);
        PUTDATA(curr, uint32_t, dev->dd.bm_reset_held);
        PUTDATA(curr, uint32_t, 0); /* was bm_track_block */
        PUTDATA(curr, uint32_t, dev->dd.bm_zone);
        PUTDATA(curr, uint32_t, 0); /* was bm_track_offset */
    }

#ifdef NEW_DYNAREC
    PUTDATA(curr, uint32_t, stop_after_jal);
#else
    PUTDATA(curr, uint32_t, 0);
#endif
    PUTDATA(curr, uint32_t, dev->sp.fifo[0].dir);
    PUTDATA(curr, uint32_t, dev->sp.fifo[0].length);
    PUTDATA(curr, uint32_t, dev->sp.fifo[0].memaddr);
    PUTDATA(curr, uint32_t, dev->sp.fifo[0].dramaddr);
    PUTDATA(curr, uint32_t, dev->sp.fifo[1].dir);
    PUTDATA(curr, uint32_t, dev->sp.fifo[1].length);
    PUTDATA(curr, uint32_t, dev->sp.fifo[1].memaddr);
    PUTDATA(curr, uint32_t, dev->sp.fifo[1].dramaddr);

    /* extra flashram state (since 1.8) */
    PUTARRAY(dev->cart.flashram.page_buf, curr, uint8_t, 128);
    PUTARRAY(dev->cart.flashram.silicon_id, curr, uint32_t, 2);
    PUTDATA(curr, uint32_t, dev->cart.flashram.status);
    PUTDATA(curr, uint16_t, dev->cart.flashram.erase_page);
    PUTDATA(curr, uint16_t, dev->cart.flashram.mode);

    /* cp0 and cp2 latch (since 1.9) */
    PUTDATA(curr, uint64_t, *r4300_cp0_latch((struct cp0*)&dev->r4300.cp0));
    PUTDATA(curr, uint64_t, *r4300_cp2_latch((struct cp2*)&dev->r4300.cp2));

    /* addresses of the two queued AI DMAs (since 1.10, mupen64plus-core PR 1210) */
    PUTDATA(curr, uint32_t, dev->ai.fifo[0].address);
    PUTDATA(curr, uint32_t, dev->ai.fifo[1].address);

    /* the RDP's scissor (since 1.11); zeros with another RDP plugin */
    {
        uint32_t rdp_scissor[2] = { 0, 0 };
        if (savestates_rdp_scissor)
            savestates_rdp_scissor(rdp_scissor, 0);
        PUTARRAY(rdp_scissor, curr, uint32_t, 2);
    }

    /* the RSP's registers, after their size (since 1.12); size 0 with an RSP plugin that doesn't give them */
    {
        unsigned char rsp_regs[SAVESTATES_RSP_REGS_MAX] __attribute__((aligned(64))); /* vector registers */
        size_t rsp_size = savestates_rsp_regs ? savestates_rsp_regs(NULL, 0) : 0;
        if (rsp_size > sizeof(rsp_regs))
            rsp_size = 0;
        PUTDATA(curr, uint32_t, (uint32_t)rsp_size);
        if (rsp_size != 0)
        {
            memset(rsp_regs, 0, sizeof(rsp_regs));
            savestates_rsp_regs(rsp_regs, 0);
            PUTARRAY(rsp_regs, curr, unsigned char, rsp_size);
        }
    }

    init_work(&save->work, savestates_save_m64p_work);
    queue_work(&save->work);

    return 1;
}

static int savestates_save_pj64(const struct device* dev,
                                char *filepath, void *handle,
                                int (*write_func)(void *, const void *, size_t))
{
    unsigned int i;
    unsigned int SaveRDRAMSize = RDRAM_MAX_SIZE;

    size_t savestateSize;
    unsigned char *savestateData, *curr;

    const uint32_t* cp0_regs = r4300_cp0_regs((struct cp0*)&dev->r4300.cp0);

    // Allocate memory for the save state data
    savestateSize = 8 + SaveRDRAMSize + 0x2754;
    savestateData = curr = (unsigned char *)malloc(savestateSize);
    if (savestateData == NULL)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Insufficient memory to save state.");
        return 0;
    }

    // Write the save state data in memory
    PUTARRAY(pj64_magic, curr, unsigned char, 4);
    PUTDATA(curr, unsigned int, SaveRDRAMSize);
    PUTARRAY(dev->cart.cart_rom.rom, curr, unsigned int, 0x40/4);
    uint32_t* next_vi = get_event(&dev->r4300.cp0.q, VI_INT);
    if (next_vi != NULL)
        PUTDATA(curr, uint32_t, *next_vi - cp0_regs[CP0_COUNT_REG]); // vi_timer
    else
        PUTDATA(curr, uint32_t, 0 - cp0_regs[CP0_COUNT_REG]);
    PUTDATA(curr, uint32_t, *r4300_pc((struct r4300_core*)&dev->r4300));
    PUTARRAY(r4300_regs((struct r4300_core*)&dev->r4300), curr, int64_t, 32);
    const cp1_reg* cp1_regs = r4300_cp1_regs((struct cp1*)&dev->r4300.cp1);
    PUTARRAY(&cp1_regs->dword, curr, int64_t, 32);
    PUTARRAY(cp0_regs, curr, uint32_t, CP0_REGS_COUNT);
    PUTDATA(curr, uint32_t, *r4300_cp1_fcr0((struct cp1*)&dev->r4300.cp1));
    for (i = 0; i < 30; i++)
        PUTDATA(curr, int, 0); // FCR1-30 not implemented
    PUTDATA(curr, uint32_t, *r4300_cp1_fcr31((struct cp1*)&dev->r4300.cp1));
    PUTDATA(curr, int64_t, *r4300_mult_hi((struct r4300_core*)&dev->r4300));
    PUTDATA(curr, int64_t, *r4300_mult_lo((struct r4300_core*)&dev->r4300));

    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_CONFIG_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_DEVICE_ID_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_DELAY_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_MODE_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_REF_INTERVAL_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_REF_ROW_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_RAS_INTERVAL_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_MIN_INTERVAL_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_ADDR_SELECT_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_DEVICE_MANUF_REG]);

    PUTDATA(curr, uint32_t, dev->sp.regs[SP_MEM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_RD_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_WR_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_DMA_FULL_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_DMA_BUSY_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_SEMAPHORE_REG]);

    PUTDATA(curr, uint32_t, dev->sp.regs2[SP_PC_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs2[SP_IBIST_REG]);

    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_START_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_END_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_CURRENT_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_CLOCK_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_BUFBUSY_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_PIPEBUSY_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_TMEM_REG]);
    PUTDATA(curr, uint32_t, 0); // ?
    PUTDATA(curr, uint32_t, 0); // ?

    PUTDATA(curr, uint32_t, dev->mi.regs[MI_INIT_MODE_REG]); //TODO Secial handling in pj64
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_VERSION_REG]);
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_INTR_REG]);
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_INTR_MASK_REG]);

    PUTDATA(curr, uint32_t, dev->vi.regs[VI_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_ORIGIN_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_WIDTH_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_INTR_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_CURRENT_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_BURST_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_SYNC_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_H_SYNC_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_LEAP_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_H_START_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_START_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_BURST_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_X_SCALE_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_Y_SCALE_REG]);

    PUTDATA(curr, uint32_t, dev->ai.regs[AI_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_CONTROL_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_DACRATE_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_BITRATE_REG]);

    PUTDATA(curr, uint32_t, dev->pi.regs[PI_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_CART_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_RD_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_WR_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_LAT_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_PWD_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_PGS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_RLS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_LAT_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_PWD_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_PGS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_RLS_REG]);

    PUTDATA(curr, uint32_t, dev->ri.regs[RI_MODE_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_CONFIG_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_CURRENT_LOAD_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_SELECT_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_REFRESH_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_LATENCY_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_ERROR_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_WERROR_REG]);

    PUTDATA(curr, uint32_t, dev->si.regs[SI_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->si.regs[SI_PIF_ADDR_RD64B_REG]);
    PUTDATA(curr, uint32_t, dev->si.regs[SI_PIF_ADDR_WR64B_REG]);
    PUTDATA(curr, uint32_t, dev->si.regs[SI_STATUS_REG]);

    for (i=0; i < 32;i++)
    {
        // From TLBR
        unsigned int EntryDefined, MyPageMask, MyEntryHi, MyEntryLo0, MyEntryLo1;
        EntryDefined = dev->r4300.cp0.tlb.entries[i].v_even || dev->r4300.cp0.tlb.entries[i].v_odd;
        MyPageMask = dev->r4300.cp0.tlb.entries[i].mask << 13;
        MyEntryHi = ((dev->r4300.cp0.tlb.entries[i].vpn2 << 13) | dev->r4300.cp0.tlb.entries[i].asid);
        MyEntryLo0 = (dev->r4300.cp0.tlb.entries[i].pfn_even << 6) | (dev->r4300.cp0.tlb.entries[i].c_even << 3)
         | (dev->r4300.cp0.tlb.entries[i].d_even << 2) | (dev->r4300.cp0.tlb.entries[i].v_even << 1)
           | dev->r4300.cp0.tlb.entries[i].g;
        MyEntryLo1 = (dev->r4300.cp0.tlb.entries[i].pfn_odd << 6) | (dev->r4300.cp0.tlb.entries[i].c_odd << 3)
         | (dev->r4300.cp0.tlb.entries[i].d_odd << 2) | (dev->r4300.cp0.tlb.entries[i].v_odd << 1)
           | dev->r4300.cp0.tlb.entries[i].g;

        PUTDATA(curr, uint32_t, EntryDefined);
        PUTDATA(curr, uint32_t, MyPageMask);
        PUTDATA(curr, uint32_t, MyEntryHi);
        PUTDATA(curr, uint32_t, MyEntryLo0);
        PUTDATA(curr, uint32_t, MyEntryLo1);
    }

    PUTARRAY(dev->pif.ram, curr, uint8_t, PIF_RAM_SIZE);

    PUTARRAY(dev->rdram.dram, curr, uint32_t, SaveRDRAMSize/4);
    PUTARRAY(dev->sp.mem, curr, uint32_t, SP_MEM_SIZE/4);

    // Write the save state data to the output
    if (!write_func(handle, savestateData, savestateSize))
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Couldn't write data to Project64 state file %s.", filepath);
        free(savestateData);
        return 0;
    }

    // assert(savestateData+savestateSize == curr)
    free(savestateData);
    return 1;
}

static int write_data_to_zip(void *zip, const void *buffer, size_t length)
{
    return zipWriteInFileInZip((zipFile)zip, buffer, (unsigned)length) == ZIP_OK;
}

static int savestates_save_pj64_zip(const struct device* dev, char *filepath)
{
    int retval;
    zipFile zipfile = NULL;

    zipfile = zipOpen(filepath, APPEND_STATUS_CREATE);
    if(zipfile == NULL)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not create PJ64 state file: %s", filepath);
        goto clean_and_exit;
    }

    retval = zipOpenNewFileInZip(zipfile, namefrompath(filepath), NULL, NULL, 0, NULL, 0, NULL, Z_DEFLATED, Z_DEFAULT_COMPRESSION);
    if(retval != ZIP_OK)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Zip error. Could not create state file: %s", filepath);
        goto clean_and_exit;
    }

    if (!savestates_save_pj64(dev, filepath, zipfile, write_data_to_zip))
        goto clean_and_exit;

    main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Saved state to: %s", namefrompath(filepath));

    clean_and_exit:
        if (zipfile != NULL)
        {
            zipCloseFileInZip(zipfile); // This may fail, but we don't care
            zipClose(zipfile, "");
        }
        StateChanged(M64CORE_STATE_SAVECOMPLETE, 1);
        return 1;
}

static int write_data_to_file(void *file, const void *buffer, size_t length)
{
    return fwrite(buffer, 1, length, (FILE *)file) == length;
}

static int savestates_save_pj64_unc(const struct device* dev, char *filepath)
{
    FILE *f;

    f = fopen(filepath, "wb");
    if (f == NULL)
    {
        main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Could not create PJ64 state file: %s", filepath);
        StateChanged(M64CORE_STATE_SAVECOMPLETE, 0);
        return 0;
    }

    if (!savestates_save_pj64(dev, filepath, f, write_data_to_file))
    {
        fclose(f);
        StateChanged(M64CORE_STATE_SAVECOMPLETE, 0);
        return 0;
    }

    main_message(M64MSG_STATUS, OSD_BOTTOM_LEFT, "Saved state to: %s", namefrompath(filepath));
    fclose(f);
    StateChanged(M64CORE_STATE_SAVECOMPLETE, 1);
    return 1;
}

int savestates_save(void)
{
    int ret = 0;
    const struct device* dev = &g_dev;

#ifndef __LIBRETRO__
    char *filepath;

    /* Can only save PJ64 savestates on VI / COMPARE interrupt.
       Otherwise try again in a little while. */
    if ((type == savestates_type_pj64_zip ||
         type == savestates_type_pj64_unc) &&
        get_next_event_type(&dev->r4300.cp0.q) > COMPARE_INT)
        return 0;

    if (fname != NULL && type == savestates_type_unknown)
        type = savestates_type_m64p;
    else if (fname == NULL) // Always save slots in M64P format
        type = savestates_type_m64p;

    filepath = savestates_generate_path(type);
    if (filepath != NULL)
    {
        switch (type)
        {
            case savestates_type_m64p: ret = savestates_save_m64p(dev, filepath); break;
            case savestates_type_pj64_zip: ret = savestates_save_pj64_zip(dev, filepath); break;
            case savestates_type_pj64_unc: ret = savestates_save_pj64_unc(dev, filepath); break;
            default: ret = 0; StateChanged(M64CORE_STATE_SAVECOMPLETE, ret); break;
        }
        free(filepath);
    }
    else
    {
        StateChanged(M64CORE_STATE_SAVECOMPLETE, ret);
    }
#else
    if(fname)
    {
        ret = savestates_save_m64p(dev, fname);
        fname = NULL;
    } else {
        ret = 0;
    }

    // deliver callback to indicate completion of state saving operation
    StateChanged(M64CORE_STATE_SAVECOMPLETE, ret);
#endif // __LIBRETRO__

    savestates_clear_job();

    return ret;
}

void savestates_init(void)
{
#ifdef USE_SDL
    savestates_lock = SDL_CreateMutex();
    if (!savestates_lock) {
        DebugMessage(M64MSG_ERROR, "Could not create savestates list lock");
        return;
    }
#endif
}

/* Joey64 (2026-11-24): before the game's memory goes (retro_unload_game): a rollback state's worker done, RDRAM open */
void savestates_ra_release(void)
{
#ifdef SS_COW
    ss_cow_disarm();
#endif
}

void savestates_deinit(void)
{
#ifdef USE_SDL
    SDL_DestroyMutex(savestates_lock);
#endif
    savestates_clear_job();
}
