/*
 * arMLEt - ucache.h: the persistent cache of what the probe learned about a graphics microcode (docs/design.md, "The ucode cache")
 *
 * One file, keyed by (text id, data id), the tool version and the build of the core (its build id: the code that was proven); each entry holds the derived record, the verdict, and the probe's result. Entries are checksummed and ignored when bad,
 * a truncated file loses only its tail, writes are atomic (a temporary file and a rename), the number of entries is bounded.
 *
 * Copyright (C) 2026 arMLEt contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ARMLET_UCACHE_H
#define ARMLET_UCACHE_H

#include <stddef.h>
#include <stdint.h>

#include "derive_int.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UCACHE_FORMAT 9           /* 2: the continuation pcs of S2DEX (pc[]) and the dialect command table (ext); 3: F3DEX 1.x records (f1pc, non, dlx, culldl_off; the layout in lay[]); 4: F3D records (f3pc, the masks, f3[]);
                                     5: the latch policy's state (latch, strikes, the evidence summary, the validated command kinds); 6: the tier in the key (the loose section), n_x, the numeric mismatches; 8: bz_w; 9: unclean */
#define UCACHE_MAX_ENTRIES 512          /* oldest-used entries go first when the cache is full */

enum { UC_PROBE_NONE = 0, UC_PROBE_PASS = 1, UC_PROBE_FAIL = 2, UC_PROBE_PASS_TOL = 3, UC_PROBE_UNSUPPORTED = 4 };
enum { UC_LATCH_NONE = 0, UC_LATCH_LATCHED = 1, UC_LATCH_DEAD = 2 };      /* NONE: not latched (a candidate, or never validated); DEAD: unlatched for good, never retried */
/* The tier is part of the key: the strict section (every entry the probe made before format 6) and the loose section (GfxProbe = loose: NONE derivations admitted by the word bound) never
 * see each other's entries, so a loose latch is never read by a strict run (docs/design.md, "The loose tier"). */
enum { UC_TIER_STRICT = 0, UC_TIER_LOOSE = 1 };
enum { UC_FL_DEFAULT = 1 };             /* uflags: a default-record build (the loose tier's second arm: a NONE derivation outside the word bound, the family's record as derived) */

/* the stored form: fixed-width fields, a checksum last */
struct ucache_entry {
    uint64_t text_id, data_id;
    uint32_t tool;                      /* ucache_tool_version() at the time */
    uint32_t seq;                       /* use counter (the least recent is evicted) */
    uint8_t verdict, family, probe, flags;
    uint16_t primary;                   /* index in derive_refs */
    uint16_t n_equal, n_tol, n_declined, n_mismatch, n_inconclusive;
    uint16_t n_x;                       /* format 6: the derivation's unexplained words (a loose entry's admission) */
    uint16_t uflags;                    /* format 6: UC_FL_* */
    uint8_t rej_flags;                  /* the Rej dialect's variant bits (derive_rec.rej_flags; 0 in the entries of before the tool version 5) */
    uint8_t unclean;                    /* the sessions in a row that ended without closing the ROM while the build was latched */
    int32_t pc[DERIVE_NPC];
    int32_t f2pcs[DERIVE_NF2PCS];
    uint32_t lay[DERIVE_NLAY];
    uint32_t reject_mask;
    uint8_t gen204, zex, bz_z, bz_w;
    uint8_t xreg;                       /* format 6: bit DERIVE_REG_* set for each code region with unexplained or missing words (the loose tier's region gate) */
    uint64_t load_key;
    uint16_t ext[DERIVE_MAXEXT][2];     /* S2DEX: { handler pc, kind } */
    uint32_t n_ext, pad4;
    int32_t f1pc[DERIVE_NF1PC];         /* F3DEX 1.x */
    uint8_t non, dlx, culldl_off, clip204;
    uint32_t pad6;
    int32_t f3pc[DERIVE_NF3PC];         /* F3D (the layout in lay[]) */
    uint32_t pad8;
    uint32_t clip_mask, culldl_mask;
    uint8_t f3[F3F_N];
    uint8_t tier;                           /* format 6: UC_TIER_* (part of the key) */
    uint8_t latch, strikes, near, open;     /* format 5: UC_LATCH_*, the EXACT strikes so far, the build is NEAR, a session using it has not closed cleanly yet */
    uint32_t matches, mismatches;           /* validated real tasks: equal, different (all sessions) */
    uint32_t evidence_milli, distinct;      /* the evidence (x 1000) and distinct fingerprints when the build latched or was stored */
    uint32_t numeric;                       /* format 6: of the mismatches, those of the NUMERIC grade (a loose build: counted, never a strike) */
    uint64_t kinds[5];                      /* the validated command kinds (latch.h: LATCH_NKINDS bits) */
    uint32_t crc;
    uint32_t pad3;
};
_Static_assert(sizeof(struct ucache_entry) == offsetof(struct ucache_entry, crc) + 8, "ucache_entry has no holes: the checksum covers the bytes before crc");

/* The version of the derivation and of the file format together with a signature of the reference data: an entry made by another version is not used. */
uint32_t ucache_tool_version(void);

/* Opens (and loads) the cache at `path`; NULL or "" disables it (every find misses, store does nothing). Returns the number of entries kept. */
int ucache_open(const char *path);
void ucache_close(void);
const char *ucache_path(void);

/* the strict section (tier UC_TIER_STRICT) */
const struct ucache_entry *ucache_find(uint64_t text_id, uint64_t data_id);
/* the entry copied out (0), or -1: the form to use while another thread may store (the validator does) */
int ucache_get(uint64_t text_id, uint64_t data_id, struct ucache_entry *out);
/* the same with the tier in the key (a store puts an entry in the section its `tier` names) */
const struct ucache_entry *ucache_find_t(uint64_t text_id, uint64_t data_id, unsigned tier);
int ucache_get_t(uint64_t text_id, uint64_t data_id, unsigned tier, struct ucache_entry *out);
/* the idx-th entry of a text in the strict section, copied out (0), or -1: no more */
int ucache_nth(uint64_t text_id, unsigned idx, struct ucache_entry *out);
/* writes the file when something was stored since the last time (the validator thread, and ucache_close): never the emulation thread while a game runs. Returns 0, or nonzero when it could not. */
int ucache_flush(void);
/* Adds or replaces the entry (key text_id, data_id; crc and tool are set here); ucache_flush writes it. Returns 0, or nonzero without memory.
 * A permanent unlatch is never undone: when the entry in memory or in the file says UC_LATCH_DEAD, the stored one does too, and the strikes are the larger of the two. Thread-safe. */
int ucache_store(const struct ucache_entry *e);

/* the record of an entry as a derive_rec, and the other way round */
void ucache_from_rec(struct ucache_entry *e, const struct derive_rec *r);
void ucache_to_rec(const struct ucache_entry *e, struct derive_rec *r);

uint32_t ucache_crc32(const void *p, size_t n);

#ifdef __cplusplus
}
#endif

#endif
