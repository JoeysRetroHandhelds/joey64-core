/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - cheat.c                                                 *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2009 Richard Goedeken                                   *
 *   Copyright (C) 2008 Okaygo                                             *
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

/* gameshark and xploder64 reference: http://doc.kodewerx.net/hacking_n64.html */


#define __STDC_FORMAT_MACROS
#include <inttypes.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cheat.h"
#include "eventloop.h"
#include "list.h"
#include "main.h"

#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "device/r4300/r4300_core.h"
#include "device/rdram/rdram.h"
#include "osal/preproc.h"

/* local definitions */
#define CHEAT_CODE_MAGIC_VALUE UINT32_C(0xDEAD0000)

typedef struct cheat_code {
    uint32_t address;
    uint32_t value;
    uint32_t old_value;
    struct list_head list;
} cheat_code_t;

typedef struct cheat {
    char *name;
    int enabled;
    int was_enabled;
    struct list_head cheat_codes;
    struct list_head list;
} cheat_t;

/* private functions */
/* Codes can name addresses past the installed RDRAM (4 MiB without the Expansion Pak). As on the CPU's bus, those
 * read as 0 and a write there is lost. */
static int address_installed(const struct r4300_core* r4300, uint32_t address)
{
    return (address & 0xFFFFFF) < r4300->rdram->dram_size;
}

static uint16_t read_address_16bit(struct r4300_core* r4300, uint32_t address)
{
    if (!address_installed(r4300, address))
        return 0;
    return *(uint16_t*)(((unsigned char*)r4300->rdram->dram + ((address & 0xFFFFFF)^S16)));
}

static uint8_t read_address_8bit(struct r4300_core* r4300, uint32_t address)
{
    if (!address_installed(r4300, address))
        return 0;
    return *(uint8_t*)(((unsigned char*)r4300->rdram->dram + ((address & 0xFFFFFF)^S8)));
}

/* Cheats are rewritten every VI. A write of the value memory already holds changes nothing for the game, but its
 * invalidate dropped the compiled code of the whole page each VI whenever the cheat patches code (widescreen, 60 fps,
 * HUD codes), so that page was recompiled every frame. Such writes are skipped, write and invalidate both; a write
 * that changes memory still invalidates exactly as before.
 * Dev switch N64_CHEAT_STATS=1: one log line every 600 VIs with the write counts and the pages that held code. */
static int cheat_stats_enabled = -1;
static unsigned cheat_stat_vis, cheat_stat_writes, cheat_stat_skipped, cheat_stat_skipped_code,
                cheat_stat_invalidations, cheat_stat_inv_pages;

static int cheat_stats_on(void)
{
    if (cheat_stats_enabled < 0) {
        const char* e = getenv("N64_CHEAT_STATS");
        cheat_stats_enabled = e && e[0] == '1';
    }
    return cheat_stats_enabled;
}

/* pages in [address, address+size) whose code is compiled (invalid_code clear): the pages an invalidate drops */
static unsigned cheat_code_pages(struct r4300_core* r4300, uint32_t address, size_t size)
{
    uint32_t i, begin = address >> 12, end = (uint32_t)(address + size - 1) >> 12;
    unsigned n = 0;
    for (i = begin; i <= end; ++i)
        if (r4300->cached_interp.invalid_code[i] == 0)
            n++;
    return n;
}

static void cheat_stat_write(struct r4300_core* r4300, uint32_t address, size_t size, int skipped)
{
    cheat_stat_writes++;
    if (skipped) {
        cheat_stat_skipped++;
        if (cheat_code_pages(r4300, address, size))
            cheat_stat_skipped_code++;
    } else {
        cheat_stat_invalidations++;
        cheat_stat_inv_pages += cheat_code_pages(r4300, address, size);
    }
}

static void cheat_stats_vi(void)
{
    if (!cheat_stats_on() || ++cheat_stat_vis < 600)
        return;
    DebugMessage(M64MSG_INFO, "cheats: %u VIs: %u writes, %u no-op writes skipped (%u on pages with compiled code), "
                 "%u invalidations, %u invalidated pages with compiled code",
                 cheat_stat_vis, cheat_stat_writes, cheat_stat_skipped, cheat_stat_skipped_code,
                 cheat_stat_invalidations, cheat_stat_inv_pages);
    cheat_stat_vis = cheat_stat_writes = cheat_stat_skipped = cheat_stat_skipped_code = 0;
    cheat_stat_invalidations = cheat_stat_inv_pages = 0;
}

/* for the app, between frames: it changed instructions in RDRAM at [address, address+size) (KSEG0 or physical). As after a cheat's write. */
__attribute__((visibility("default"))) void joey64_code_changed(uint32_t address, unsigned size)
{
    invalidate_r4300_cached_code(&g_dev.r4300, 0x80000000u | (address & 0xffffff), size);
}

/* Joey64: what the cheats changed, so turning one off mid-game can put it back (before, a code patch such as a
 * widescreen, HUD or 60 fps code stayed until the game restarted). One entry per 32-bit word a cheat really changed:
 * the bytes it writes (mask), what they held without it (orig) and what it left there (last). A cheat's own value is
 * not always replacing the game's final one: at the first write a code's address often isn't loaded yet. So every VI, a
 * word that no longer holds what the cheat left was written by the game since, and what it holds now is the new
 * original. Whole words, so half of a 32-bit value the game wrote is never joined to half of an older one.
 * cheat_undo_removed puts back only a word that still holds the cheat's value and that no code in the new list writes.
 * A big code jumps to new code it put in free memory. The game may be inside that when the cheat goes (stopped there by
 * the frame's end, or waiting in a function it called), so the jumps go back at once and that code later
 * (CHEAT_LATER_RUNS), when nothing leads there any more.
 * A state load changes memory behind this table's back, so the frontend keeps the table with each state
 * (joey64_cheat_originals) and gives it back at the load; a state without one empties it.
 * N64_CHEAT_UNDO=0 = as before (memory stays as the cheat left it). */
typedef struct cheat_word {
    uint32_t index; /* word index in RDRAM */
    uint32_t mask, orig, last;
    int later; /* its cheat is off, the word goes back when cheat_later_runs is nearly over */
} cheat_word_t;

/* retro_runs from a cheat going off to its own code going back; it is tried in each of the last CHEAT_LATER_TRIES, as
 * a run-ahead frame's writes are undone by the state loaded after it */
#define CHEAT_LATER_RUNS 68
#define CHEAT_LATER_TRIES 8

static cheat_word_t* cheat_words;
static size_t cheat_words_count, cheat_words_cap;
static uint32_t* cheat_word_slots; /* open addressing: entry + 1, 0 = free; twice cheat_words_cap */
static int cheat_undo_pending, cheat_later_runs; /* pending: 1 = a new cheat list, 2 = a state load, 3 = rewind */

static int cheat_undo_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("N64_CHEAT_UNDO");
        on = !(e && e[0] == '0');
    }
    return on;
}

static void cheat_words_clear(void)
{
    free(cheat_words);
    free(cheat_word_slots);
    cheat_words = NULL;
    cheat_word_slots = NULL;
    cheat_words_count = cheat_words_cap = 0;
    cheat_undo_pending = cheat_later_runs = 0;
}

static uint32_t* cheat_word_slot(uint32_t index)
{
    size_t m = 2 * cheat_words_cap - 1, i = (index * UINT32_C(2654435761)) & m;
    while (cheat_word_slots[i] && cheat_words[cheat_word_slots[i] - 1].index != index)
        i = (i + 1) & m;
    return &cheat_word_slots[i];
}

static void cheat_words_rehash(void)
{
    size_t i;
    memset(cheat_word_slots, 0, 2 * cheat_words_cap * sizeof(*cheat_word_slots));
    for (i = 0; i < cheat_words_count; ++i)
        *cheat_word_slot(cheat_words[i].index) = (uint32_t)i + 1;
}

static cheat_word_t* cheat_word_get(uint32_t index, uint32_t now)
{
    uint32_t* slot;
    if (cheat_words_count == cheat_words_cap) {
        size_t cap = cheat_words_cap ? 2 * cheat_words_cap : 256;
        cheat_word_t* w = realloc(cheat_words, cap * sizeof(*w));
        uint32_t* s;
        if (w == NULL)
            return NULL;
        cheat_words = w;
        s = realloc(cheat_word_slots, 2 * cap * sizeof(*s));
        if (s == NULL)
            return NULL;
        cheat_word_slots = s;
        cheat_words_cap = cap;
        cheat_words_rehash();
    }
    slot = cheat_word_slot(index);
    if (*slot == 0) {
        cheat_word_t* e = &cheat_words[cheat_words_count++];
        e->index = index;
        e->mask = 0;
        e->later = 0;
        e->orig = e->last = now;
        *slot = (uint32_t)cheat_words_count;
    }
    return &cheat_words[*slot - 1];
}

/* the bytes of an RDRAM word a 16-bit or 8-bit code writes */
static uint32_t cheat_code_mask(uint32_t address, int bits)
{
    return bits == 16 ? UINT32_C(0xFFFF) << (address & 2 ? 0 : 16) : UINT32_C(0xFF) << (8 * (3 - (address & 3)));
}

/* a cheat is about to change the bytes [mask] of the word at [index] to those of [value] */
static void cheat_word_note(struct r4300_core* r4300, uint32_t index, uint32_t mask, uint32_t value)
{
    uint32_t now;
    cheat_word_t* e;
    if (!cheat_undo_on())
        return;
    now = r4300->rdram->dram[index];
    e = cheat_word_get(index, now);
    if (e == NULL)
        return;
    /* bytes no cheat wrote here yet: what the game has there now */
    e->orig = (e->orig & (e->mask | ~mask)) | (now & mask & ~e->mask);
    e->last = (e->last & ~mask) | (value & mask);
    e->mask |= mask;
}

/* each VI, before the cheats write */
static void cheat_words_vi(struct r4300_core* r4300)
{
    size_t i;
    for (i = 0; i < cheat_words_count; ++i) {
        cheat_word_t* e = &cheat_words[i];
        uint32_t now = r4300->rdram->dram[e->index];
        if (!e->later && ((now ^ e->last) & e->mask))
            e->orig = e->last = now;
    }
}

static void update_address_16bit(struct r4300_core* r4300, uint32_t address, uint16_t new_value)
{
    uint16_t* p = (uint16_t*)(((unsigned char*)r4300->rdram->dram + ((address & 0xFFFFFF)^S16)));
    /* mask out bit 24 which is used by GS codes to specify 8/16 bits */
    uint32_t inv_address = address & 0xfeffffff;
    if (!address_installed(r4300, address))
        return;
    if (*p == new_value) {
        if (cheat_stats_on()) cheat_stat_write(r4300, inv_address, 2, 1);
        return;
    }
    if (cheat_stats_on()) cheat_stat_write(r4300, inv_address, 2, 0);
    if (!(address & 1))
        cheat_word_note(r4300, (address & 0xFFFFFF) >> 2, cheat_code_mask(address, 16),
                        (uint32_t)new_value << (address & 2 ? 0 : 16));
    *p = new_value;
    invalidate_r4300_cached_code(r4300, inv_address, 2);
}

static void update_address_8bit(struct r4300_core* r4300, uint32_t address, uint8_t new_value)
{
    uint8_t* p = (uint8_t*)(((unsigned char*)r4300->rdram->dram + ((address & 0xFFFFFF)^S8)));
    if (!address_installed(r4300, address))
        return;
    if (*p == new_value) {
        if (cheat_stats_on()) cheat_stat_write(r4300, address, 1, 1);
        return;
    }
    if (cheat_stats_on()) cheat_stat_write(r4300, address, 1, 0);
    cheat_word_note(r4300, (address & 0xFFFFFF) >> 2, cheat_code_mask(address, 8),
                    (uint32_t)new_value << (8 * (3 - (address & 3))));
    *p = new_value;
    invalidate_r4300_cached_code(r4300, address, 1);
}

static int address_equal_to_8bit(struct r4300_core* r4300, uint32_t address, uint8_t value)
{
    return read_address_8bit(r4300, address) == value;
}

static int address_equal_to_16bit(struct r4300_core* r4300, uint32_t address, uint16_t value)
{
    return read_address_16bit(r4300, address) == value;
}

/* individual application - returns 0 if we are supposed to skip the next cheat
 * (only really used on conditional codes)
 */
static int execute_cheat(struct r4300_core* r4300, uint32_t address, uint32_t value, uint32_t* old_value)
{
    switch (address & 0xFF000000)
    {
    case 0x80000000:
    case 0x88000000:
    case 0xA0000000:
    case 0xA8000000:
    case 0xF0000000:
        /* if pointer to old value is valid and uninitialized, write current value to it */
        if (old_value && (*old_value == CHEAT_CODE_MAGIC_VALUE)) {
            *old_value = read_address_8bit(r4300, address);
        }
        update_address_8bit(r4300, address, (uint8_t)value);
        return 1;
    case 0x81000000:
    case 0x89000000:
    case 0xA1000000:
    case 0xA9000000:
    case 0xF1000000:
        /* if pointer to old value is valid and uninitialized, write current value to it */
        if (old_value && (*old_value == CHEAT_CODE_MAGIC_VALUE)) {
            *old_value = read_address_16bit(r4300, address);
        }
        update_address_16bit(r4300, address, (uint16_t)value);
        return 1;
    case 0xD0000000:
    case 0xD8000000:
        return address_equal_to_8bit(r4300, address, (uint8_t)value);
    case 0xD1000000:
    case 0xD9000000:
        return address_equal_to_16bit(r4300, address, (uint16_t)value);
    case 0xD2000000:
    case 0xDB000000:
        return !(address_equal_to_8bit(r4300, address, (uint8_t)value));
    case 0xD3000000:
    case 0xDA000000:
        return !(address_equal_to_16bit(r4300, address, (uint16_t)value));
    case 0xEE000000:
        /* most likely, this doesnt do anything. */
        execute_cheat(r4300, 0xF1000318, 0x0040, NULL);
        execute_cheat(r4300, 0xF100031A, 0x0000, NULL);
        return 1;
    default:
        return 1;
    }
}

static cheat_t *find_or_create_cheat(struct cheat_ctx* ctx, const char *name)
{
    cheat_t *cheat;
    int found = 0;

    list_for_each_entry_t(cheat, &ctx->active_cheats, cheat_t, list) {
        if (strcmp(cheat->name, name) == 0) {
            found = 1;
            break;
        }
    }

    if (found)
    {
        /* delete any pre-existing cheat codes */
        cheat_code_t *code, *safe;

        list_for_each_entry_safe_t(code, safe, &cheat->cheat_codes, cheat_code_t, list) {
            list_del(&code->list);
            free(code);
        }

        cheat->enabled = 0;
        cheat->was_enabled = 0;
    }
    else
    {
        cheat = malloc(sizeof(*cheat));
        cheat->name = strdup(name);
        cheat->enabled = 0;
        cheat->was_enabled = 0;
        INIT_LIST_HEAD(&cheat->cheat_codes);
        list_add_tail(&cheat->list, &ctx->active_cheats);
    }

    return cheat;
}


/* public functions */
void cheat_init(struct cheat_ctx* ctx)
{
    ctx->mutex = NULL; //SDL_CreateMutex();
    INIT_LIST_HEAD(&ctx->active_cheats);
    cheat_words_clear();
}

void cheat_uninit(struct cheat_ctx* ctx)
{
    if (ctx->mutex != NULL) {
        //SDL_DestroyMutex(ctx->mutex);
    }
    ctx->mutex = NULL;
    cheat_words_clear();
}

void cheat_apply_cheats(struct cheat_ctx* ctx, struct r4300_core* r4300, int entry)
{
    cheat_t *cheat;
    cheat_code_t *code;
    int cond_failed;
    
    if (list_empty(&ctx->active_cheats))
        return;

    cheat_stats_vi();
    cheat_words_vi(r4300);

    list_for_each_entry_t(cheat, &ctx->active_cheats, cheat_t, list) {
        if (cheat->enabled)
        {
            cheat->was_enabled = 1;
            switch(entry)
            {
            case ENTRY_BOOT:
                list_for_each_entry_t(code, &cheat->cheat_codes, cheat_code_t, list) {
                    /* code should only be written once at boot time */
                    if ((code->address & 0xF0000000) == 0xF0000000) {
                        execute_cheat(r4300, code->address, code->value, &code->old_value);
                    }
                }
                break;
            case ENTRY_VI:
                /* a cheat starts without failed preconditions */
                cond_failed = 0;

                list_for_each_entry_t(code, &cheat->cheat_codes, cheat_code_t, list) {
                    /* conditional cheat codes */
                    if ((code->address & 0xF0000000) == 0xD0000000)
                    {
                        /* if code needs GS button pressed and it's not, skip it */
                        if (((code->address & 0xFF000000) == 0xD8000000 ||
                                    (code->address & 0xFF000000) == 0xD9000000 ||
                                    (code->address & 0xFF000000) == 0xDA000000 ||
                                    (code->address & 0xFF000000) == 0xDB000000) &&
                                !event_gameshark_active()) {
                            /* if condition false, skip next code non-test code */
                            cond_failed = 1;
                        }

                        /* if condition false, skip next code non-test code */
                        if (!execute_cheat(r4300, code->address, code->value, NULL)) {
                            cond_failed = 1;
                        }
                    }
                    else {
                        /* preconditions were false for this non-test code
                         * reset the condition state and skip the cheat
                         */
                        if (cond_failed) {
                            cond_failed = 0;
                            continue;
                        }

                        switch (code->address & 0xFF000000) {
                        /* GS button triggers cheat code */
                        case 0x88000000:
                        case 0x89000000:
                        case 0xA8000000:
                        case 0xA9000000:
                            if (event_gameshark_active()) {
                                execute_cheat(r4300, code->address, code->value, NULL);
                            }
                            break;
                            /* normal cheat code */
                        default:
                            /* exclude boot-time cheat codes */
                            if ((code->address & 0xF0000000) != 0xF0000000) {
                                execute_cheat(r4300, code->address, code->value, &code->old_value);
                            }
                            break;
                        }
                    }
                }
                break;
            default:
                break;
            }
        }
        /* if cheat was enabled, but is now disabled, restore old memory values */
        else if (cheat->was_enabled)
        {
            cheat->was_enabled = 0;
            switch(entry)
            {
            case ENTRY_VI:
                list_for_each_entry_t(code, &cheat->cheat_codes, cheat_code_t, list) {
                    /* set memory back to old value and clear saved copy of old value */
                    if(code->old_value != CHEAT_CODE_MAGIC_VALUE)
                    {
                        execute_cheat(r4300, code->address, code->old_value, NULL);
                        code->old_value = CHEAT_CODE_MAGIC_VALUE;
                    }
                }
                break;
            default:
                break;
            }
        }
    }
}


/* the RDRAM word a code writes and its bytes there; 0: it writes none */
static uint32_t cheat_code_word(uint32_t address, uint32_t* index)
{
    switch (address & 0xFF000000)
    {
    case 0x80000000: case 0x88000000: case 0xA0000000: case 0xA8000000: case 0xF0000000:
        *index = (address & 0xFFFFFF) >> 2;
        return cheat_code_mask(address, 8);
    case 0x81000000: case 0x89000000: case 0xA1000000: case 0xA9000000: case 0xF1000000:
        *index = (address & 0xFFFFFF) >> 2;
        return cheat_code_mask(address, 16);
    case 0xEE000000: /* see execute_cheat */
        *index = 0x318 >> 2;
        return UINT32_C(0xFFFFFFFF);
    default:
        return 0;
    }
}

/* Joey64: the frontend is replacing the cheat list (cheat_delete_all, then the new codes); cheat_undo_removed follows
 * at the start of the next frame, when the list is whole. */
void cheat_list_changing(void)
{
    cheat_undo_pending = 1;
}

static cheat_word_t* cheat_word_find(uint32_t index)
{
    uint32_t e = cheat_words_cap ? *cheat_word_slot(index) : 0;
    return e ? &cheat_words[e - 1] : NULL;
}

/* free memory a cheat filled: this word and the four on each side are 0 without the cheats */
static int cheat_word_free(struct r4300_core* r4300, uint32_t index)
{
    uint32_t i, first = index < 4 ? 0 : index - 4;
    for (i = first; i <= index + 4 && i < (r4300->rdram->dram_size >> 2); ++i) {
        cheat_word_t* e = cheat_word_find(i);
        uint32_t v = r4300->rdram->dram[i];
        if (e != NULL)
            v = (v & ~e->mask) | (e->orig & e->mask);
        if (v != 0)
            return 0;
    }
    return 1;
}

/* the stretch of words around [index] cheats wrote, gaps of up to 4 words (a cheat's 0 on 0 has no entry) */
static void cheat_stretch(uint32_t index, uint32_t* first, uint32_t* last)
{
    uint32_t gap;
    *first = *last = index;
    for (gap = 1; gap <= 5 && *first >= gap; ++gap)
        if (cheat_word_find(*first - gap)) { *first -= gap; gap = 0; }
    for (gap = 1; gap <= 5; ++gap)
        if (cheat_word_find(*last + gap)) { *last += gap; gap = 0; }
}

static int cheat_word_back(struct r4300_core* r4300, const cheat_word_t* e, uint32_t bytes)
{
    uint32_t* p = &r4300->rdram->dram[e->index];
    if (((*p ^ e->last) & e->mask) || !((e->orig ^ e->last) & bytes))
        return 0;
    *p = (*p & ~bytes) | (e->orig & bytes);
    invalidate_r4300_cached_code(r4300, UINT32_C(0x80000000) | (e->index << 2), 4);
    return 1;
}

/* Joey64: at the start of every frame: after a new cheat list, puts back what the codes no longer in it changed (see
 * cheat_word_t). A code whose button isn't held, or a cheat's code that waits for a condition, is in the list all the
 * same. */
void cheat_undo_removed(struct cheat_ctx* ctx, struct r4300_core* r4300)
{
    cheat_t *cheat;
    cheat_code_t *code;
    uint32_t* keep; /* the bytes of each word the new list writes */
    uint32_t index, mask, first, last;
    size_t i, n = 0;
    unsigned back = 0, left = 0, later = 0;
    int why;

    if (cheat_later_runs > 0 && --cheat_later_runs < CHEAT_LATER_TRIES) {
        for (i = 0; i < cheat_words_count; ++i) {
            if (cheat_words[i].later)
                cheat_word_back(r4300, &cheat_words[i], cheat_words[i].mask);
            if (!cheat_words[i].later || cheat_later_runs > 0)
                cheat_words[n++] = cheat_words[i];
        }
        cheat_words_count = n;
        if (cheat_later_runs == 0)
            cheat_words_rehash();
        n = 0;
    }

    if (!cheat_undo_pending)
        return;
    why = cheat_undo_pending;
    cheat_undo_pending = 0;
    if (cheat_words_count == 0 || (keep = calloc(cheat_words_count, sizeof(*keep))) == NULL)
        return;

    list_for_each_entry_t(cheat, &ctx->active_cheats, cheat_t, list) {
        if (!cheat->enabled)
            continue;
        list_for_each_entry_t(code, &cheat->cheat_codes, cheat_code_t, list) {
            if ((mask = cheat_code_word(code->address, &index)) != 0) {
                cheat_word_t* e = cheat_word_find(index);
                if (e != NULL)
                    keep[e - cheat_words] |= mask;
            }
        }
    }

    /* what goes back later: words in free memory, and the code a removed jump led to */
    for (i = 0; i < cheat_words_count; ++i) {
        cheat_word_t* e = &cheat_words[i];
        if (e->mask & keep[i]) {
            e->later = 0;
            continue;
        }
        if (cheat_word_free(r4300, e->index))
            e->later = 1;
        if (e->mask == UINT32_C(0xFFFFFFFF) && (e->last >> 27) == 1) { /* J, JAL */
            cheat_word_t* to = cheat_word_find((e->last & 0x3FFFFFF) & (0xFFFFFF >> 2));
            if (to == NULL)
                continue;
            cheat_stretch(to->index, &first, &last);
            if (e->index >= first && e->index <= last)
                continue; /* a jump inside that code */
            for (index = first; index <= last; ++index) {
                cheat_word_t* w = cheat_word_find(index);
                if (w != NULL && !(w->mask & keep[w - cheat_words]))
                    w->later = 1;
            }
        }
    }

    for (i = 0; i < cheat_words_count; ++i) {
        cheat_word_t e = cheat_words[i];
        uint32_t undo = e.mask & ~keep[i];
        int changed = ((r4300->rdram->dram[e.index] ^ e.last) & e.mask) != 0; /* the game has written the word since */
        if (e.later) {
            later++;
            cheat_words[n++] = e;
            continue;
        }
        if (undo != 0 && changed)
            left++;
        else if (undo != 0)
            back += cheat_word_back(r4300, &e, undo);
        if (e.mask & keep[i]) {
            e.mask &= keep[i];
            cheat_words[n++] = e;
        }
    }
    free(keep);
    cheat_words_count = n;
    cheat_words_rehash();
    if (later != 0)
        cheat_later_runs = CHEAT_LATER_RUNS;
    if (why == 1 || (why == 2 && back + later + left != 0))
        DebugMessage(M64MSG_INFO, "cheats: %s: %u words put back, %u more in a second, %u left (the game changed them), %u still in use",
                     why == 1 ? "list changed" : "state loaded", back, later, left, (unsigned)(n - later));
}

/* Joey64: the console was reset: its memory is no longer what the table was made from */
void cheat_originals_forget(void)
{
    cheat_words_clear();
}

/* The table as the frontend keeps it with a state: little-endian words, a head (magic, version, entries, runs until
 * the cheat code still in memory goes back, a sum over those two and the entries) and four for each entry. */
#define CHEAT_KEPT_MAGIC UINT32_C(0x4F48434A) /* JCHO */
#define CHEAT_KEPT_VERSION 1
#define CHEAT_KEPT_HEAD 5
#define CHEAT_KEPT_LATER UINT32_C(0x80000000) /* in an entry's index */
#define CHEAT_KEPT_MAX 0x40000

static uint32_t cheat_kept_sum(uint32_t sum, uint32_t v)
{
    return ((sum << 5 | sum >> 27) ^ v) * UINT32_C(2654435761);
}

static uint32_t cheat_kept_get(const uint8_t* p, size_t word)
{
    p += 4 * word;
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void cheat_kept_put(uint8_t* p, size_t word, uint32_t v)
{
    p += 4 * word;
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* for the app, between frames, right after it took a state: the table's size in bytes (0: no cheat changed anything),
 * written to [out] when it fits in [cap] */
__attribute__((visibility("default"))) size_t joey64_cheat_originals(void* out, size_t cap)
{
    const size_t size = 4 * (CHEAT_KEPT_HEAD + 4 * cheat_words_count);
    uint32_t sum = cheat_kept_sum((uint32_t)cheat_words_count, (uint32_t)cheat_later_runs);
    size_t i, at = CHEAT_KEPT_HEAD;
    if (cheat_words_count == 0 || cheat_words_count > CHEAT_KEPT_MAX)
        return 0;
    if (out == NULL || cap < size)
        return size;
    for (i = 0; i < cheat_words_count; ++i) {
        const cheat_word_t* e = &cheat_words[i];
        const uint32_t v[4] = { e->index | (e->later ? CHEAT_KEPT_LATER : 0), e->mask, e->orig, e->last };
        int k;
        for (k = 0; k < 4; ++k, ++at) {
            cheat_kept_put(out, at, v[k]);
            sum = cheat_kept_sum(sum, v[k]);
        }
    }
    cheat_kept_put(out, 0, CHEAT_KEPT_MAGIC);
    cheat_kept_put(out, 1, CHEAT_KEPT_VERSION);
    cheat_kept_put(out, 2, (uint32_t)cheat_words_count);
    cheat_kept_put(out, 3, (uint32_t)cheat_later_runs);
    cheat_kept_put(out, 4, sum);
    return size;
}

/* its entries into the empty table; 0 when it isn't one this can read */
static int cheat_originals_read(struct r4300_core* r4300, const uint8_t* p, size_t size, int loaded)
{
    const uint32_t words = (uint32_t)(r4300->rdram->dram_size >> 2);
    uint32_t sum;
    size_t i, n;
    if (size < 4 * CHEAT_KEPT_HEAD || cheat_kept_get(p, 0) != CHEAT_KEPT_MAGIC || cheat_kept_get(p, 1) != CHEAT_KEPT_VERSION)
        return 0;
    n = cheat_kept_get(p, 2);
    if (n == 0 || n > CHEAT_KEPT_MAX || size != 4 * (CHEAT_KEPT_HEAD + 4 * n) || cheat_kept_get(p, 3) > CHEAT_LATER_RUNS)
        return 0;
    sum = cheat_kept_sum((uint32_t)n, cheat_kept_get(p, 3));
    for (i = CHEAT_KEPT_HEAD; i < CHEAT_KEPT_HEAD + 4 * n; ++i)
        sum = cheat_kept_sum(sum, cheat_kept_get(p, i));
    if (sum != cheat_kept_get(p, 4))
        return 0;
    for (i = 0; i < n; ++i) {
        const size_t at = CHEAT_KEPT_HEAD + 4 * i;
        const uint32_t index = cheat_kept_get(p, at) & ~CHEAT_KEPT_LATER, mask = cheat_kept_get(p, at + 1), last = cheat_kept_get(p, at + 3);
        cheat_word_t* e;
        if (index >= words || mask == 0)
            return 0;
        if (loaded && ((r4300->rdram->dram[index] ^ last) & mask))
            continue; /* not the cheat's value here: the next VI finds what the game has */
        e = cheat_word_get(index, 0);
        if (e == NULL || e->mask != 0)
            return 0;
        e->mask = mask;
        e->orig = cheat_kept_get(p, at + 2);
        e->last = last;
        e->later = (cheat_kept_get(p, at) & CHEAT_KEPT_LATER) != 0;
    }
    cheat_later_runs = (int)cheat_kept_get(p, 3);
    return 1;
}

/* for the app, between frames, right after it loaded a state: the table kept with it, or none (size 0). [loaded] 1: a
 * state the player went to; what cheats that are off now had changed goes back at the next frame. 2: the same for
 * rewind, not logged. 0: back from a run-ahead frame, everything exactly as it was. */
__attribute__((visibility("default"))) void joey64_cheat_originals_set(const void* data, size_t size, int loaded)
{
    if (!cheat_undo_on() || (size == 0 && cheat_words_count == 0))
        return;
    cheat_words_count = 0;
    cheat_later_runs = 0;
    if (cheat_words_cap)
        cheat_words_rehash();
    if (size != 0 && !cheat_originals_read(&g_dev.r4300, data, size, loaded)) {
        DebugMessage(M64MSG_WARNING, "cheats: the list of originals with this state can't be read, not used");
        cheat_words_count = 0;
        cheat_later_runs = 0;
        if (cheat_words_cap)
            cheat_words_rehash();
    }
    if (loaded)
        cheat_undo_pending = 1 + loaded;
}

void cheat_delete_all(struct cheat_ctx* ctx)
{
    cheat_t *cheat, *safe_cheat;
    cheat_code_t *code, *safe_code;

    if (list_empty(&ctx->active_cheats))
        return;

    list_for_each_entry_safe_t(cheat, safe_cheat, &ctx->active_cheats, cheat_t, list) {
        free(cheat->name);

        list_for_each_entry_safe_t(code, safe_code, &cheat->cheat_codes, cheat_code_t, list) {
            list_del(&code->list);
            free(code);
        }
        list_del(&cheat->list);
        free(cheat);
    }
}

int cheat_set_enabled(struct cheat_ctx* ctx, const char* name, int enabled)
{
    cheat_t *cheat = NULL;

    if (list_empty(&ctx->active_cheats))
        return 0;

    list_for_each_entry_t(cheat, &ctx->active_cheats, cheat_t, list) {
        if (strcmp(name, cheat->name) == 0)
        {
            cheat->enabled = enabled;
            return 1;
        }
    }

    return 0;
}

int cheat_add_new(struct cheat_ctx* ctx, const char* name, m64p_cheat_code* code_list, int num_codes)
{
    cheat_t *cheat;
    int i, j;

    /* create a new cheat function or erase the codes in an existing cheat function */
    cheat = find_or_create_cheat(ctx, name);
    if (cheat == NULL)
    {
        return 0;
    }

    /* default for new cheats is enabled */
    cheat->enabled = 1;

    for (i = 0; i < num_codes; i++)
    {
        /* if this is a 'patch' code, convert it and dump out all of the individual codes */
        if ((code_list[i].address & 0xFFFF0000) == 0x50000000 && i < num_codes - 1)
        {
            int code_count = ((code_list[i].address & 0xFF00) >> 8);
            int incr_addr = code_list[i].address & 0xFF;
            int incr_value = code_list[i].value;
            int cur_addr = code_list[i+1].address;
            int cur_value = code_list[i+1].value;
            i += 1;
            for (j = 0; j < code_count; j++)
            {
                cheat_code_t *code = malloc(sizeof(*code));
                code->address = cur_addr;
                code->value = cur_value;
                code->old_value = CHEAT_CODE_MAGIC_VALUE;
                list_add_tail(&code->list, &cheat->cheat_codes);
                cur_addr += incr_addr;
                cur_value += incr_value;
            }
        }
        else
        {
            /* just a normal code */
            cheat_code_t *code = malloc(sizeof(*code));
            code->address = code_list[i].address;
            code->value = code_list[i].value;
            code->old_value = CHEAT_CODE_MAGIC_VALUE;
            list_add_tail(&code->list, &cheat->cheat_codes);
        }
    }

    return 1;
}

static char *strtok_compat(char *str, const char *delim, char **saveptr)
{
    char *p;

    if (str == NULL)
        str = *saveptr;

    if (str == NULL)
        return NULL;

    str += strspn(str, delim);
    if ((p = strpbrk(str, delim)) != NULL) {
        *saveptr = p + 1;
        *p = '\0';
    } else {
        *saveptr = NULL;
    }
    return str;
}

static int cheat_parse_hacks_code(char *code, m64p_cheat_code **hack)
{
    char *saveptr = NULL;
    char *input, *token;
    int num_codes;
    m64p_cheat_code *hackbuf;
    int ret;

    *hack = NULL;

    /* count number of possible cheatcodes */
    input = code;
    num_codes = 0;
    while ((strchr(input, ','))) {
        input++;
        num_codes++;
    }
    num_codes++;

    /* allocate buffer */
    hackbuf = malloc(sizeof(*hackbuf) * num_codes);
    if (!hackbuf)
        return 0;

    /* parse cheatcodes */
    input = code;
    num_codes = 0;
    while ((token = strtok_compat(input, ",", &saveptr))) {
        input = NULL;

        ret = sscanf(token, "%08" SCNx32 " %04X", &hackbuf[num_codes].address,
                (unsigned int*)&hackbuf[num_codes].value);
        if (ret == 2)
            num_codes++;
    }

    if (num_codes == 0)
        free(hackbuf);
    else
        *hack = hackbuf;

    return num_codes;
}

int cheat_add_hacks(struct cheat_ctx* ctx, const char* rom_cheats)
{
    char *cheat_raw = NULL;
    char *saveptr = NULL;
    char *input, *token;
    unsigned int i = 0;
    int num_codes;
    char cheatname[32];
    m64p_cheat_code *hack;

    if (!rom_cheats)
        return 0;

    /* copy ini entry for tokenizing */
    cheat_raw = strdup(rom_cheats);
    if (!cheat_raw)
        goto out;

    /* split into cheats for the cheat engine */
    input = cheat_raw;
    while ((token = strtok_compat(input, ";", &saveptr))) {
        input = NULL;

        snprintf(cheatname, sizeof(cheatname), "HACK%u", i);
        cheatname[sizeof(cheatname) - 1] = '\0';

        /* parse and add cheat */
        num_codes = cheat_parse_hacks_code(token, &hack);
        if (num_codes <= 0)
            continue;

        cheat_add_new(ctx, cheatname, hack, num_codes);
        free(hack);
        i++;
    }

out:
    free(cheat_raw);
    return 0;
}
