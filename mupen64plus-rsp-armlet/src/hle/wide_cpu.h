/* Runs one of the game's own routines (plain integer MIPS) on RDRAM without changing it: what the routine writes goes to private pages.
 * rdram: words in host order (byte at a ^ 3), size bytes a power of two. wcpu_start sets a call up; wcpu_run goes on with it for up to `most` instructions:
 * 1 there is more to run, 0 done, -1 it met something it doesn't know. */
#ifndef WIDE_CPU_H
#define WIDE_CPU_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define WCPU_PAGES 64
struct wide_cpu {
    const uint8_t *rdram; uint32_t mask;
    uint8_t *own[2048];                 /* a private copy of a 4 KB page, made at its first write */
    uint8_t pool[WCPU_PAGES][4096]; int used, bad;
    uint32_t r[32], hi, lo, pc, npc, steps;
};
static inline void wcpu_reset(struct wide_cpu *c, const uint8_t *rdram, uint32_t size)
{
    memset(c->own, 0, sizeof c->own); memset(c->r, 0, sizeof c->r);
    c->rdram = rdram; c->mask = size - 1; c->used = c->bad = 0; c->hi = c->lo = c->steps = 0;
}
static inline const uint8_t *wcpu_rd(struct wide_cpu *c, uint32_t a)
{
    if ((a >> 29) != 4 || (a & 0x1fffffff) > c->mask) { c->bad = 1; a = 0; }
    a &= c->mask;
    const uint8_t *p = c->own[a >> 12];
    return p ? p + (a & 0xfff) : c->rdram + a;
}
static inline uint8_t *wcpu_wr(struct wide_cpu *c, uint32_t a)
{
    if ((a >> 29) != 4 || (a & 0x1fffffff) > c->mask) { c->bad = 1; a = 0; }
    a &= c->mask;
    uint8_t **p = &c->own[a >> 12];
    if (!*p) {
        if (c->used == WCPU_PAGES) { c->bad = 1; return c->pool[0] + (a & 0xfff); }
        *p = c->pool[c->used++]; memcpy(*p, c->rdram + (a & ~0xfffu), 4096);
    }
    return *p + (a & 0xfff);
}
static inline uint32_t wcpu_l32(struct wide_cpu *c, uint32_t a) { if (a & 3) c->bad = 1; return *(const uint32_t *)wcpu_rd(c, a & ~3u); }
static inline uint32_t wcpu_l16(struct wide_cpu *c, uint32_t a) { if (a & 1) c->bad = 1; return *(const uint16_t *)wcpu_rd(c, (a & ~1u) ^ 2); }
static inline uint32_t wcpu_l8(struct wide_cpu *c, uint32_t a) { return *wcpu_rd(c, a ^ 3); }
static inline void wcpu_s32(struct wide_cpu *c, uint32_t a, uint32_t v) { if (a & 3) c->bad = 1; *(uint32_t *)wcpu_wr(c, a & ~3u) = v; }
static inline void wcpu_s16(struct wide_cpu *c, uint32_t a, uint32_t v) { if (a & 1) c->bad = 1; *(uint16_t *)wcpu_wr(c, (a & ~1u) ^ 2) = (uint16_t)v; }
static inline void wcpu_s8(struct wide_cpu *c, uint32_t a, uint32_t v) { *wcpu_wr(c, a ^ 3) = (uint8_t)v; }

#define WCPU_STOP 0x80000004u
static inline void wcpu_start(struct wide_cpu *c, uint32_t pc, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t sp)
{
    c->pc = pc; c->npc = pc + 4;
    c->r[4] = a0; c->r[5] = a1; c->r[6] = a2; c->r[7] = a3; c->r[29] = sp; c->r[31] = WCPU_STOP;
}
static int wcpu_run(struct wide_cpu *c, uint32_t most)
{
    uint32_t *r = c->r, pc = c->pc, npc = c->npc;
    for (uint32_t n = 0; !c->bad; n++) {
        if (pc == WCPU_STOP || n >= most) { c->pc = pc; c->npc = npc; c->steps += n; return pc != WCPU_STOP; }
        uint32_t w = wcpu_l32(c, pc), op = w >> 26, rs = r[w >> 21 & 31], rt = r[w >> 16 & 31], *d = &r[w >> 16 & 31];
        uint32_t im = (uint32_t)(int32_t)(int16_t)w, to = npc + (im << 2), next = npc + 4;
        pc = npc; npc = next;
        #define BR(cond, likely) do { if (cond) npc = to; else if (likely) { pc = next; npc = next + 4; } } while (0)
        /* to: the delay slot's address + offset * 4 */
        switch (op) {
        case 0: {
            uint32_t *q = &r[w >> 11 & 31], sa = w >> 6 & 31;
            switch (w & 63) {
            case 0: *q = rt << sa; break;
            case 2: *q = rt >> sa; break;
            case 3: *q = (uint32_t)((int32_t)rt >> sa); break;
            case 4: *q = rt << (rs & 31); break;
            case 6: *q = rt >> (rs & 31); break;
            case 7: *q = (uint32_t)((int32_t)rt >> (rs & 31)); break;
            case 8: npc = rs; break;
            case 9: *q = next; npc = rs; break;
            case 16: *q = c->hi; break;
            case 18: *q = c->lo; break;
            case 24: { int64_t m = (int64_t)(int32_t)rs * (int32_t)rt; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); break; }
            case 25: { uint64_t m = (uint64_t)rs * rt; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); break; }
            case 26: if (!rt || (rs == 0x80000000u && rt == ~0u)) return -1; c->lo = (uint32_t)((int32_t)rs / (int32_t)rt); c->hi = (uint32_t)((int32_t)rs % (int32_t)rt); break;
            case 27: if (!rt) return -1; c->lo = rs / rt; c->hi = rs % rt; break;
            case 32: case 33: *q = rs + rt; break;
            case 34: case 35: *q = rs - rt; break;
            case 36: *q = rs & rt; break;
            case 37: *q = rs | rt; break;
            case 38: *q = rs ^ rt; break;
            case 39: *q = ~(rs | rt); break;
            case 42: *q = (int32_t)rs < (int32_t)rt; break;
            case 43: *q = rs < rt; break;
            default: return -1;
            }
            break;
        }
        case 1: {
            uint32_t k = w >> 16 & 31;
            if (k > 3) return -1;
            BR((k & 1) ? (int32_t)rs >= 0 : (int32_t)rs < 0, k & 2);
            break;
        }
        case 2: npc = (pc & 0xf0000000u) | (w & 0x3ffffff) << 2; break;
        case 3: r[31] = next; npc = (pc & 0xf0000000u) | (w & 0x3ffffff) << 2; break;
        case 4: BR(rs == rt, 0); break;
        case 5: BR(rs != rt, 0); break;
        case 6: BR((int32_t)rs <= 0, 0); break;
        case 7: BR((int32_t)rs > 0, 0); break;
        case 20: BR(rs == rt, 1); break;
        case 21: BR(rs != rt, 1); break;
        case 22: BR((int32_t)rs <= 0, 1); break;
        case 23: BR((int32_t)rs > 0, 1); break;
        case 8: case 9: *d = rs + im; break;
        case 10: *d = (int32_t)rs < (int32_t)im; break;
        case 11: *d = rs < im; break;
        case 12: *d = rs & (w & 0xffff); break;
        case 13: *d = rs | (w & 0xffff); break;
        case 14: *d = rs ^ (w & 0xffff); break;
        case 15: *d = w << 16; break;
        case 32: *d = (uint32_t)(int32_t)(int8_t)wcpu_l8(c, rs + im); break;
        case 33: *d = (uint32_t)(int32_t)(int16_t)wcpu_l16(c, rs + im); break;
        case 35: *d = wcpu_l32(c, rs + im); break;
        case 36: *d = wcpu_l8(c, rs + im); break;
        case 37: *d = wcpu_l16(c, rs + im); break;
        case 40: wcpu_s8(c, rs + im, rt); break;
        case 41: wcpu_s16(c, rs + im, rt); break;
        case 43: wcpu_s32(c, rs + im, rt); break;
        default: return -1;
        }
        r[0] = 0;
        #undef BR
    }
    return -1;
}
#endif
