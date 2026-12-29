/*
 * Joey64 interpolation P2 (developer only): generated in-between frames for native F3D games (Super Mario 64 first).
 * Compiled only with -DJOEY64_INTERP_TRACE (ndk-build INTERP_TRACE=1); switched on by N64_INTERP=1. Nothing in the game's
 * RDRAM, the RSP or the real frames' RDP stream changes; see hle/interp_gen.c for the design.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef JOEY64_INTERP_GEN_H
#define JOEY64_INTERP_GEN_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

extern int itp_on;                      /* N64_INTERP=1 */
extern __thread int itp_live;           /* the emulation thread is inside a recorded task (the real run) */
int itp_shadow_has(uint32_t addr);      /* the task being replayed read this place (its block is in the copy) */
extern void *itp_shadow_dx;             /* the detached context the worker is replaying a task on (NULL: none) */

/* joey64_armlet.c: around every graphics task offered to the native front-end */
void itp_init(void);
void itp_task_begin(int fresh_gfx, uint32_t sp_pc);
void itp_wide_begin(void);               /* the real task is about to run natively: what N64_WIDE goes by is kept with it */
void itp_task_end(int native, const char *why);    /* why: the front-end's reason for giving the task to the JIT, or NULL */
/* libretro.c: a save-state load, a reset, a cheat change: the next frame has no history */
void itp_reset(const char *why);

/* rdp.cpp: the RDP words of the real task as parallel-RDP takes them (texture loads, colour images) */
void itp_rdp_words(const uint32_t *w, unsigned n);

/* f3d.c (real run): a block of RDRAM the front-end reads; a vertex load with the matrices it is transformed with; state */
void itp_mark(uint32_t addr, uint32_t len);
enum { ITP_K_MTX_LOAD = 1, ITP_K_MTX_MUL, ITP_K_POP, ITP_K_TRI, ITP_K_STATE, ITP_K_PROJ, ITP_K_CIMG, ITP_K_TIMG, ITP_K_CLIP };
void itp_rec_cmd(unsigned kind, uint32_t a, uint32_t b, uint64_t hash);
void itp_rec_restart(void);              /* f3d_run starts (again) in the real task: the units start again, the marks stay */
void itp_rec_vtx(uint32_t cmd_addr, uint32_t vsrc, unsigned nv, const double mv[16], const double pj[16]);
void itp_rec_shape(void);                /* the load just recorded holds other vertices than the usual 16-byte ones */
/* f3d.c (shadow replay): the matrices to transform this vertex load with; 0: leave DMEM as it is */
int itp_shadow_vtx(uint32_t cmd_addr, double mv[16], double pj[16]);
void itp_shadow_clip(uint32_t *w0, uint32_t *w1);
unsigned itp_path_event(void *dx, uint32_t pc, unsigned depth, unsigned taken);

/* rdp.cpp, implemented there: the second parallel-RDP (its own RDRAM) the generated frames are drawn by */
/* scissor: the real processor's when the real task began, both words in one (0: none), for a task that sends none itself */
/* A board picture can grow beyond its usual scene and four targetless
 * tasks. Keep up to half the 14 slots for a scene and its continuation.
 * Losing the last task breaks the sequence check on the next picture. */
#define ITP_MAX_TAIL 6
/* Task numbers advance for each piece. The display knows only the scene task
 * of the picture on screen. Never link across a missing task or a reset. */
struct itp_history { uint64_t scene, last; unsigned gen; };
static inline uint64_t itp_link(struct itp_history *h, unsigned gen, uint64_t after, uint64_t scene, uint64_t last)
{
    uint64_t previous = h->gen == gen && h->last == after ? h->scene : 0;
    h->gen = gen;
    h->scene = scene;
    h->last = last;
    return previous;
}

/* first, last: the real tasks it stands for, by seq. previous: the scene task of
 * the picture it was blended from, which may have had more tasks after it. */
struct itp_stream { uint8_t *data; size_t size, capacity; uint64_t scissor, first, last, previous; };
uint64_t itp_scissor(void);
/* texture packs: what the draws of the real task get, for its replays; seq 0: it is no part of a picture */
void itp_tex_begin(unsigned gen);
void itp_tex_end(uint64_t seq);
/* Lend the single midpoint. Transfer owned buffers for a complete multi-point batch. */
int itp_gpu_submit(struct itp_stream *points, unsigned count, const uint8_t *src_rdram, const uint32_t *blocks, unsigned nblocks,
                   uint64_t seq, const uint32_t *cimgs, unsigned ncimg,    /* cimgs: ncimg pairs (address, colour image word 0) */
                   int early);                                             /* no-hold: only points[0] is there yet */
/* No-hold: the batch goes over with its first picture, the others follow one by one as they are replayed. */
void itp_gpu_append(struct itp_stream *point, unsigned index, uint64_t seq);
/* a replay of this real task is queued or running */
int itp_in_work(uint64_t seq);
int itp_next_in_work(uint64_t shown);
void itp_set_points(unsigned count);
/* N64_INTERP_NOHOLD=1: every batch is queued, and shown before its real picture's swap (rdp.cpp Itp::ahead) */
int itp_nohold(void);
/* the display stops or takes up interpolation between two frames; the worker and its memory stay */
void itp_pause(int pause);
int itp_started(void);
/* the display: this game never has a picture ready before its swap, so its real pictures wait for the generated ones (or not) */
void itp_choose_hold(int hold);
/* the newest colour image of a real task at or below `origin`: its address and sequence; 0 when none covers it */
uint64_t itp_real_at(uint32_t origin, uint32_t *addr);
/* the seq of the real task that drew the colour image at `addr` last (0: none) */
uint64_t itp_real_seq_for(uint32_t addr);
void itp_note_stat(const char *line);

#ifdef __cplusplus
}
#endif
#endif
