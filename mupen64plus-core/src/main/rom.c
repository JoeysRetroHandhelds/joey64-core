/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rom.c                                                   *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2008 Tillin9                                            *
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

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __STDC_FORMAT_MACROS
#include <inttypes.h>

#define M64P_CORE_PROTOTYPES 1
#include "api/callbacks.h"
#include "api/config.h"
#include "api/m64p_config.h"
#include "api/m64p_types.h"
#include "device/dd/disk.h"
#include "backends/file_storage.h"
#include "device/device.h"
#include "main.h"
#include "md5.h"
#include "osal/preproc.h"
#include "osd/osd.h"
#include "rom.h"
#include "util.h"

#define CHUNKSIZE 1024*128 /* Read files 128KB at a time. */

/* Number of cpu cycles per instruction */
enum { DEFAULT_COUNT_PER_OP = 2 };
/* by default, extra mem is enabled */
enum { DEFAULT_DISABLE_EXTRA_MEM = 0 };
/* Default SI DMA duration */
enum { DEFAULT_SI_DMA_DURATION = 0x900 };
/* Default AI DMA modifier */
enum { DEFAULT_AI_DMA_MODIFIER = 100 };
/* Unknown ROMs (mostly hacks, some DMA from odd cart addresses) skip the hardware's PI DMA alignment, as in
   M64Plus FZ; ROMs in the database align unless their entry says ForceAlignmentOfPiDma=0 */
enum { DEFAULT_FORCE_ALIGNMENT_OF_PI_DMA = 0 };

static romdatabase_entry* ini_search_by_md5(md5_byte_t* md5);

static _romdatabase g_romdatabase;

/* Global loaded rom size. */
int g_rom_size = 0;

m64p_rom_header   ROM_HEADER;
rom_params        ROM_PARAMS;
m64p_rom_settings ROM_SETTINGS;
int               ROM_LIBDRAGON = 0;

/* libdragon's open source IPL3 names itself in the boot code (the first 4 KB, here in the N64's byte order) */
static int rom_has_libdragon_boot(const uint8_t* rom, size_t size)
{
    static const char mark[] = "Libdragon IPL3";
    const size_t n = sizeof(mark) - 1;
    size_t i;
    if (size < 0x1000)
        return 0;
    for (i = 0x40; i + n <= 0x1000; ++i)
        if (memcmp(rom + i, mark, n) == 0)
            return 1;
    return 0;
}

static m64p_system_type rom_country_code_to_system_type(uint16_t country_code);

static unsigned char rom_homebrew_savetype_to_savetype(uint8_t save_type);
static int rom_savetype_from_game_id(void);

static const uint8_t Z64_SIGNATURE[4] = { 0x80, 0x37, 0x12, 0x40 };
static const uint8_t V64_SIGNATURE[4] = { 0x37, 0x80, 0x40, 0x12 };
static const uint8_t N64_SIGNATURE[4] = { 0x40, 0x12, 0x37, 0x80 };

/* Tests if a file is a valid N64 rom by checking the first 4 bytes and size */
static int is_valid_rom(const unsigned char *buffer, unsigned int size)
{
    if ((memcmp(buffer, Z64_SIGNATURE, sizeof(Z64_SIGNATURE)) == 0)
     || (memcmp(buffer, V64_SIGNATURE, sizeof(V64_SIGNATURE)) == 0 && size % 2 == 0)
     || (memcmp(buffer, N64_SIGNATURE, sizeof(N64_SIGNATURE)) == 0 && size % 4 == 0))
        return 1;
    else
        return 0;
}

/* Joey64 (2026-11-10): Super Mario Star Road and other SM64 hacks built with old tools carry a bad G_SETCOMBINE,
 * FC 12 7F FF FF FF F8 38, that accurate renderers (parallel-RDP, angrylion, real hardware plugins) draw as black.
 * Newer GLideN64 works around it at draw time (GLideN64 issue 1745); the RetroPie forum fix (topic 17605) replaces
 * it in the ROM with FC 12 18 24 FF 33 FF FF, the combine the same hacks use everywhere else. Done here in memory,
 * after the MD5 so hashes (RetroAchievements, game list) stay those of the file. N64_COMBINE_FIX=0 turns it off.
 * Matched at any offset, as the forum patch did: in Star Road Deluxe a fifth of them are not 4-byte aligned.
 * Only in SM64-based ROMs (game code NSM) and only past the first 1 MB + 4 KB: Body Harvest uses the same combine
 * in real display lists (6 times, the first at 0x31E08), and a change in the first megabyte fails the boot code's
 * checksum, so the game hangs at a black screen (duo-cfix-compat, 2026-11-10). Star Road's start at 0x1142B9.
 * Not in Super Mario 64 itself (U 635A2BFF, J 4EAA3D0E, E A03CF036, Shindou D6FBA4A8): it has the command 18 times
 * and draws right with it; the hacks keep those 18 and add their own in new areas. */
static void fix_bad_setcombine(uint8_t* rom, size_t len)
{
    static const uint8_t bad[8]  = { 0xFC, 0x12, 0x7F, 0xFF, 0xFF, 0xFF, 0xF8, 0x38 };
    static const uint8_t good[8] = { 0xFC, 0x12, 0x18, 0x24, 0xFF, 0x33, 0xFF, 0xFF };
    const char* e = getenv("N64_COMBINE_FIX");
    size_t i, n = 0;
    if (e != NULL && !strcmp(e, "0"))
        return;
    if (len < 0x40 || rom[0x3B] != 'N' || rom[0x3C] != 'S' || rom[0x3D] != 'M')
        return;
    {
        uint32_t crc1 = (uint32_t)rom[0x10] << 24 | (uint32_t)rom[0x11] << 16 | (uint32_t)rom[0x12] << 8 | rom[0x13];
        if (crc1 == 0x635A2BFF || crc1 == 0x4EAA3D0E || crc1 == 0xA03CF036 || crc1 == 0xD6FBA4A8)
            return;
    }
    for (i = 0x101000; i + 8 <= len; ++i)
    {
        if (rom[i] == 0xFC && rom[i + 1] == 0x12 && !memcmp(rom + i, bad, 8))
        {
            memcpy(rom + i, good, 8);
            ++n;
            i += 7;
        }
    }
    if (n > 0)
        DebugMessage(M64MSG_INFO, "Joey64: replaced %u bad SetCombine commands (FC127FFFFFFFF838)", (unsigned)n);
}

/* Joey64 (2026-12-01): SM64 hacks with the "skip the Mario head" intro tweak stay black for good (Shining Stars v3.0,
 * and BS (64), Note Block Troll Run, Shadow the Hedgehog, Sand Temple Scramble from the SimpleFlips 6 pack). The
 * tweak cuts the Mario-head level script (level_intro_entry_2: INIT_LEVEL, BLACKOUT(TRUE), the loads, ...) short with
 * an EXIT_AND_EXECUTE to the file select, so the script's own BLACKOUT(FALSE) never runs and libultra keeps
 * VI_STATE_BLACK: __osViSwapContext writes H_START = 0 every frame and the VI shows nothing while the game plays on
 * (RDRAM dump, RG 476H: the level script sat in the file select's CALL_LOOP, VI context state 0x39 against a working
 * hack's 0x19). Emulators that ignore H_START show the game. The fix turns that BLACKOUT(TRUE) into BLACKOUT(FALSE),
 * in memory after the MD5 as fix_bad_setcombine does; the file select fades in from white as usual. Matched only in
 * SM64-based ROMs (game code NSM), past the first 1 MB + 4 KB, 4-byte aligned, where BLACKOUT(TRUE) follows
 * INIT_LEVEL and the commands after it reach LOAD_MARIO_HEAD and then an EXIT_AND_EXECUTE or JUMP before any AREA
 * or BLACKOUT: the vanilla script has its AREA and BLACKOUT(FALSE) first and is left alone. N64_BLACKOUT_FIX=0 off. */
static void fix_intro_blackout(uint8_t* rom, size_t len)
{
    const char* e = getenv("N64_BLACKOUT_FIX");
    size_t i, n = 0;
    if (e != NULL && !strcmp(e, "0"))
        return;
    if (len < 0x40 || rom[0x3B] != 'N' || rom[0x3C] != 'S' || rom[0x3D] != 'M')
        return;
    for (i = 0x101000; i + 16 <= len; i += 4)
    {
        size_t p;
        int k, head = 0, cut = 0;
        if (rom[i] != 0x1B || rom[i + 1] != 0x04 || rom[i + 2] != 0 || rom[i + 3] != 0 ||
            rom[i + 4] != 0x34 || rom[i + 5] != 0x04 || rom[i + 6] != 0x01 || rom[i + 7] != 0x00)
            continue;
        p = i + 8;
        for (k = 0; k < 12 && p + 2 <= len; ++k)
        {
            uint8_t cmd = rom[p], size = rom[p + 1];
            if (size < 4 || size > 0x40 || (size & 3) || p + size > len)
                break;
            if (cmd == 0x19) head = 1;                            /* LOAD_MARIO_HEAD */
            else if (cmd == 0x1F || cmd == 0x34) break;           /* AREA, BLACKOUT: the vanilla script */
            else if (cmd == 0x01 || cmd == 0x05) { cut = head; break; } /* EXIT_AND_EXECUTE, JUMP */
            p += size;
        }
        if (cut)
        {
            rom[i + 6] = 0x00;
            ++n;
            DebugMessage(M64MSG_INFO, "Joey64: intro script at 0x%X skips the Mario head with the screen blacked out: BLACKOUT(FALSE) put in", (unsigned)i);
        }
    }
    (void)n;
}

/* Joey64 (2026-12-08): SM64 hacks built with old SM64 Editor versions (v1.9.3S and its era) set the camera frustum's
 * far plane to a negative number: geo layout command 0A 01 <fov> <near> 96 96 <fn>, far = -26986. libultra's
 * guPerspective then gives perspNorm 0xFFFF (it does so whenever near + far <= 2), and the game hands that to the
 * microcode (G_MW_PERSPNORM), which scales W by it before its fixed-point reciprocal. HLE renderers do the vertex
 * maths in floats and never read perspNorm, so the hacks look right there; the real RSP (parallel-RSP, cxd4, a real
 * N64) gets wrong depths and warped triangles: SM64 Last Impact's file-select pad and its SELECT A FILE sign are cut
 * along a line under the floor on every LLE setup and every driver. The Origami64 console-compatibility page gives
 * the fix: a positive far, 0x7F7F (32639). Done here in memory after the MD5, as fix_bad_setcombine does. 0x7F7F
 * rather than 0x7FFF: perspNorm is 131072 / (near + far), so far 32767 with near 100 gives 3.99, cut to 3, and the
 * file select kept more stray dotted lines than with 32639 or 26986 (both 4; RP5, lifar3-rp5). The depth curve stays
 * nearly as it was (near 100: 0.9926 - 199/d before, 1.0061 - 201/d after) and only geometry past 32639 is clipped.
 * Matched only in SM64-based ROMs (game code NSM), past the first 1 MB + 4 KB, 4-byte aligned, the 0A 01 form with a
 * 0x80xxxxxx camera function and 0 < near < 2000; vanilla SM64 has no negative far. N64_FAR_FIX=0 turns it off. */
static void fix_negative_far(uint8_t* rom, size_t len)
{
    const char* e = getenv("N64_FAR_FIX");
    size_t i, n = 0;
    if (e != NULL && !strcmp(e, "0"))
        return;
    if (len < 0x40 || rom[0x3B] != 'N' || rom[0x3C] != 'S' || rom[0x3D] != 'M')
        return;
    for (i = 0x101000; i + 12 <= len; i += 4)
    {
        int fov, near_, far_;
        if (rom[i] != 0x0A || rom[i + 1] != 0x01 || rom[i + 8] != 0x80)
            continue;
        fov = (int16_t)(rom[i + 2] << 8 | rom[i + 3]);
        near_ = (int16_t)(rom[i + 4] << 8 | rom[i + 5]);
        far_ = (int16_t)(rom[i + 6] << 8 | rom[i + 7]);
        if (fov < 1 || fov > 179 || near_ <= 0 || near_ >= 2000 || far_ >= 0)
            continue;
        rom[i + 6] = 0x7F;
        rom[i + 7] = 0x7F;
        ++n;
    }
    if (n > 0)
        DebugMessage(M64MSG_INFO, "Joey64: %u camera frustums with a negative far plane set to far 32639", (unsigned)n);
}

/* Copies the source block of memory to the destination block of memory while
 * switching the endianness of .v64 and .n64 images to the .z64 format, which
 * is native to the Nintendo 64. The data extraction routines and MD5 hashing
 * function may only act on the .z64 big-endian format.
 *
 * IN: src: The source block of memory. This must be a valid Nintendo 64 ROM
 *          image of 'len' bytes.
 *     len: The length of the source and destination, in bytes.
 * OUT: dst: The destination block of memory. This must be a valid buffer for
 *           at least 'len' bytes.
 *      imagetype: A pointer to a byte that gets updated with the value of
 *                 V64IMAGE, N64IMAGE or Z64IMAGE according to the format of
 *                 the source block. The value is undefined if 'src' does not
 *                 represent a valid Nintendo 64 ROM image.
 */
static void swap_copy_rom(void* dst, const void* src, size_t len, unsigned char* imagetype)
{
    if (memcmp(src, V64_SIGNATURE, sizeof(V64_SIGNATURE)) == 0)
    {
        size_t i;
        const uint16_t* src16 = (const uint16_t*) src;
        uint16_t* dst16 = (uint16_t*) dst;

        *imagetype = V64IMAGE;
        /* .v64 images have byte-swapped half-words (16-bit). */
        for (i = 0; i < len; i += 2)
        {
            *dst16++ = m64p_swap16(*src16++);
        }
    }
    else if (memcmp(src, N64_SIGNATURE, sizeof(N64_SIGNATURE)) == 0)
    {
        size_t i;
        const uint32_t* src32 = (const uint32_t*) src;
        uint32_t* dst32 = (uint32_t*) dst;

        *imagetype = N64IMAGE;
        /* .n64 images have byte-swapped words (32-bit). */
        for (i = 0; i < len; i += 4)
        {
            *dst32++ = m64p_swap32(*src32++);
        }
    }
    else {
        *imagetype = Z64IMAGE;
        memcpy(dst, src, len);
    }
}

/* Hacks made for flash carts with 1 Mbit of SRAM, by the MD5 of the whole ROM: nothing a game does at run time tells
 * them apart for certain, as a 256 Kbit cart may be read through its mirrors. */
int rom_has_large_sram(void)
{
    static const char* const roms[] = {
        "B462D28FF29E50A1781A90D875C049A3" /* WWF Hulkamania 64 (Beta 1 Bugfix, Full Save Version): 0x08000000 to 0x0800FC30 */
    };
    size_t i;
    for (i = 0; i < sizeof(roms) / sizeof(roms[0]); ++i)
        if (!strcmp(ROM_SETTINGS.MD5, roms[i]))
            return 1;
    return 0;
}

/* Joey64: per-game ROM word patches, in memory after the MD5 as fix_bad_setcombine does, so save states, hashes and the
 * game list keep the file's own. A game is matched by its header CRCs and every word's original value; another dump
 * is left alone. The header checksum stays as dumped (the boot code here doesn't check it). N64_WORD_FIX=0 off.
 * The words come from gopher64 (GPL-3.0, github.com/gopher64/gopher64, src/device/cart/patches.rs, which lists the
 * issue each fixes).
 *
 * Pro Mahjong Kiwame 64: gopher64 1452 (ares issue 2321): with a Controller Pak in, the Pak menu after the title builds
 * display lists that overlap, and the game stops on a bare blue background (with no pak it plays and saves nothing).
 * The patch lets the Pak thread run before the frame loop, then submits and waits for the RSP to finish reading before
 * flipping buffers. It needs the CountPerOp 1 both revisions have in mupen64plus.ini: at 2 the next frame's list starts
 * before the last one is drawn, the CPU never idles, and the thread that reads the buttons never runs. */
struct rom_word { uint32_t offset, was, now; };
static const struct rom_word kiwame_words[] = {        /* (Japan), MD5 7995D76F4CE236B0F0289F47AE523D32 */
    { 0x0014A0, 0x11000005, 0x110067D4 }, { 0x0014A4, 0x00000000, 0x3C098005 }, { 0x0014CC, 0x0C002CBD, 0x06112A89 },
    { 0x00C150, 0x00000000, 0xAD180004 }, { 0x01B3F4, 0x00000000, 0x8D29242C }, { 0x01B3F8, 0x00000000, 0x3C0A8016 },
    { 0x01B3FC, 0x00000000, 0x354A18C0 }, { 0x01B400, 0x00000000, 0x152A982D }, { 0x01B404, 0x00000000, 0x00008025 },
    { 0x01B414, 0x00000000, 0x0C002CBD }, { 0x01B418, 0x00000000, 0x2410FFFF }, { 0x01B41C, 0x00000000, 0x8C2A347C },
    { 0x01B420, 0x00000000, 0x314A0002 }, { 0x01B424, 0x00000000, 0x1540FFFD }, { 0x01B42C, 0x00000000, 0x0800022E },
    { 0x1F5A10, 0x2418003C, 0x24180051 }
};
static const struct rom_word kiwame_rev1_words[] = {   /* (Japan) (Rev 1), MD5 B42F62483F7CA2AAC5AF911175463DB8 */
    { 0x0014A0, 0x11000005, 0x110067D4 }, { 0x0014A4, 0x00000000, 0x3C098005 }, { 0x0014CC, 0x0C002CBD, 0x06112A89 },
    { 0x00C150, 0x00000000, 0xAD180004 }, { 0x01B3F4, 0x00000000, 0x8D29244C }, { 0x01B3F8, 0x00000000, 0x3C0A8016 },
    { 0x01B3FC, 0x00000000, 0x354A30E0 }, { 0x01B400, 0x00000000, 0x152A982D }, { 0x01B404, 0x00000000, 0x00008025 },
    { 0x01B414, 0x00000000, 0x0C002CBD }, { 0x01B418, 0x00000000, 0x2410FFFF }, { 0x01B41C, 0x00000000, 0x8C2A349C },
    { 0x01B420, 0x00000000, 0x314A0002 }, { 0x01B424, 0x00000000, 0x1540FFFD }, { 0x01B42C, 0x00000000, 0x0800022E },
    { 0x1F5B40, 0x2418003C, 0x24180051 }
};
static const struct { uint32_t crc1, crc2; const struct rom_word* words; size_t count; } word_fixes[] = {
    { 0x9BA10C4E, 0x0408ABD3, kiwame_words, sizeof(kiwame_words) / sizeof(kiwame_words[0]) },
    { 0x0AE2B37C, 0xFBC174F0, kiwame_rev1_words, sizeof(kiwame_rev1_words) / sizeof(kiwame_rev1_words[0]) }
};

static uint32_t rom_word_at(const uint8_t* rom, size_t at)
{
    return (uint32_t)rom[at] << 24 | (uint32_t)rom[at + 1] << 16 | (uint32_t)rom[at + 2] << 8 | rom[at + 3];
}

static void fix_words(uint8_t* rom, size_t len)
{
    const char* e = getenv("N64_WORD_FIX");
    size_t g, i;
    int k;
    if ((e != NULL && !strcmp(e, "0")) || len < 0x40)
        return;
    for (g = 0; g < sizeof(word_fixes) / sizeof(word_fixes[0]); ++g)
    {
        const struct rom_word* w = word_fixes[g].words;
        if (rom_word_at(rom, 0x10) != word_fixes[g].crc1 || rom_word_at(rom, 0x14) != word_fixes[g].crc2)
            continue;
        for (i = 0; i < word_fixes[g].count; ++i)
            if ((size_t)w[i].offset + 4 > len || rom_word_at(rom, w[i].offset) != w[i].was)
            {
                DebugMessage(M64MSG_INFO, "Joey64: ROM words: the header matches but the word at 0x%X doesn't, left as it is", (unsigned)w[i].offset);
                return;
            }
        for (i = 0; i < word_fixes[g].count; ++i)
            for (k = 0; k < 4; ++k)
                rom[w[i].offset + k] = (uint8_t)(w[i].now >> (24 - 8 * k));
        DebugMessage(M64MSG_INFO, "Joey64: ROM words: %u put in", (unsigned)word_fixes[g].count);
        return;
    }
}

m64p_error open_rom(const unsigned char* romimage, unsigned int size)
{
    md5_state_t state;
    md5_byte_t digest[16];
    romdatabase_entry* entry;
    char buffer[256];
    unsigned char imagetype;
    int i;

    /* check input requirements */
    if (romimage == NULL || !is_valid_rom(romimage, size))
    {
        DebugMessage(M64MSG_ERROR, "open_rom(): not a valid ROM image");
        return M64ERR_INPUT_INVALID;
    }

    /* ensure mem_base has enough memory allocated */
    if (init_mem_rom(size) == NULL)
        return M64ERR_NO_MEMORY;

    /* Clear Byte-swapped flag, since ROM is now deleted. */
    g_RomWordsLittleEndian = 0;
    /* allocate new buffer for ROM and copy into this buffer */
    g_rom_size = size;
    swap_copy_rom((uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), romimage, size, &imagetype);
    /* ROM is now in N64 native (big endian) byte order */

    memcpy(&ROM_HEADER, (uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), sizeof(m64p_rom_header));
    ROM_LIBDRAGON = rom_has_libdragon_boot((uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), size);

    /* Calculate MD5 hash  */
    md5_init(&state);
    md5_append(&state, (const md5_byte_t*)((uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM)), g_rom_size);
    md5_finish(&state, digest);
    for ( i = 0; i < 16; ++i )
        sprintf(buffer+i*2, "%02X", digest[i]);
    buffer[32] = '\0';
    strcpy(ROM_SETTINGS.MD5, buffer);

    fix_bad_setcombine((uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), g_rom_size);
    fix_intro_blackout((uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), g_rom_size);
    fix_negative_far((uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), g_rom_size);
    fix_words((uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), g_rom_size);

    /* add some useful properties to ROM_PARAMS */
    ROM_PARAMS.systemtype = rom_country_code_to_system_type(ROM_HEADER.Country_code);
    ROM_PARAMS.cheats = NULL;

    memcpy(ROM_PARAMS.headername, ROM_HEADER.Name, 20);
    ROM_PARAMS.headername[20] = '\0';
    trim(ROM_PARAMS.headername); /* Remove trailing whitespace from ROM name. */

    /* Remix builds share the retail ID and can retain an older header CRC.
     * Only a whole-ROM database match takes priority over the pair below. */
    const uint8_t* id = (const uint8_t*)&ROM_HEADER + 0x3b;
    const int remix = (!strcmp(ROM_PARAMS.headername, "SMASH REMIX") &&
                       (!memcmp(id, "NALE", 4) || !memcmp(id, "NALP", 4))) ||
                      (!strcmp(ROM_PARAMS.headername, "REMIX EXTRA") && !memcmp(id, "NALE", 4));
    if ((entry=ini_search_by_md5(digest)) != NULL ||
        (!remix && (entry=ini_search_by_crc(tohl(ROM_HEADER.CRC1),tohl(ROM_HEADER.CRC2))) != NULL))
    {
        strncpy(ROM_SETTINGS.goodname, entry->goodname, 255);
        ROM_SETTINGS.goodname[255] = '\0';
        ROM_SETTINGS.savetype = entry->savetype;
        ROM_SETTINGS.status = entry->status;
        ROM_SETTINGS.players = entry->players;
        ROM_SETTINGS.rumble = entry->rumble;
        ROM_SETTINGS.transferpak = entry->transferpak;
        ROM_SETTINGS.mempak = entry->mempak;
        ROM_SETTINGS.biopak = entry->biopak;
        ROM_SETTINGS.countperop = entry->countperop;
        ROM_SETTINGS.countperopdenompot = entry->countperopdenompot;
        ROM_SETTINGS.disableextramem = entry->disableextramem;
        ROM_SETTINGS.sidmaduration = entry->sidmaduration;
        ROM_SETTINGS.aidmamodifier = entry->aidmamodifier;
        ROM_SETTINGS.forcealignmentofpidma = entry->forcealignmentofpidma;
        ROM_SETTINGS.skippidmapastrdram = entry->skippidmapastrdram;
        ROM_PARAMS.cheats = entry->cheats;
    }
    else
    {
        strcpy(ROM_SETTINGS.goodname, ROM_PARAMS.headername);
        strcat(ROM_SETTINGS.goodname, " (unknown rom)");
        ROM_SETTINGS.status = 0;
        ROM_SETTINGS.players = 4;
        ROM_SETTINGS.rumble = 1;
        ROM_SETTINGS.transferpak = 0;
        ROM_SETTINGS.mempak = 1;
        ROM_SETTINGS.biopak = 0;
        ROM_SETTINGS.countperop = DEFAULT_COUNT_PER_OP;
        ROM_SETTINGS.countperopdenompot = 0;
        ROM_SETTINGS.disableextramem = DEFAULT_DISABLE_EXTRA_MEM;
        ROM_SETTINGS.sidmaduration = DEFAULT_SI_DMA_DURATION;
        ROM_SETTINGS.aidmamodifier = DEFAULT_AI_DMA_MODIFIER;
        ROM_SETTINGS.forcealignmentofpidma = DEFAULT_FORCE_ALIGNMENT_OF_PI_DMA;
        ROM_SETTINGS.skippidmapastrdram = 0;
        ROM_PARAMS.cheats = NULL;

        if (remix)
        {
            /* Unknown defaults already specify four players and rumble. */
            ROM_SETTINGS.countperop = 1;
            ROM_SETTINGS.savetype = SAVETYPE_SRAM;
            /* The NALP Remix patch runs the same 525-line, 60 Hz game as NALE.
             * Pacing it at the header's usual 50 Hz starves the audio queue. */
            if (ROM_HEADER.Country_code == 'P')
                ROM_PARAMS.systemtype = SYSTEM_NTSC;
            DebugMessage(M64MSG_INFO, "Remix header: CountPerOp=1, SRAM, four players, rumble");
        }
        else if (ROM_HEADER.Cartridge_ID == 0x4445) /* Advanced Homebrew ROM Header */
        {
            /* When current ROM has the Advanced Homebrew ROM Header, use the save type */
            ROM_SETTINGS.savetype = rom_homebrew_savetype_to_savetype(ROM_HEADER.Version >> 4);
        }
        else
        {
            /* A hack or translation keeps its game's ID: use that game's save type, else 4K EEPROM */
            int by_id = rom_savetype_from_game_id();
            ROM_SETTINGS.savetype = by_id >= 0 ? (unsigned char)by_id : SAVETYPE_EEPROM_4K;
            if (by_id >= 0)
                DebugMessage(M64MSG_INFO, "Unknown ROM: save type %d from its game ID", by_id);
        }
    }

    /* Joey64 (dev, 2026-12-01, SM64 hacks that go black): N64_SAVE_TYPE=<m64p_rom_save_type> forces the save type. */
    {
        const char *st = getenv("N64_SAVE_TYPE");
        if (st && *st) {
            ROM_SETTINGS.savetype = (unsigned char)atoi(st);
            DebugMessage(M64MSG_INFO, "Save type forced to %d (N64_SAVE_TYPE)", ROM_SETTINGS.savetype);
        }
    }

    /* print out a bunch of info about the ROM */
    DebugMessage(M64MSG_INFO, "Goodname: %s", ROM_SETTINGS.goodname);
    DebugMessage(M64MSG_INFO, "Name: %s", ROM_HEADER.Name);
    imagestring(imagetype, buffer);
    DebugMessage(M64MSG_INFO, "MD5: %s", ROM_SETTINGS.MD5);
    DebugMessage(M64MSG_INFO, "CRC: %08" PRIX32 " %08" PRIX32, tohl(ROM_HEADER.CRC1), tohl(ROM_HEADER.CRC2));
    DebugMessage(M64MSG_INFO, "Imagetype: %s", buffer);
    DebugMessage(M64MSG_INFO, "Rom size: %d bytes (or %d Mb or %d Megabits)", g_rom_size, g_rom_size/1024/1024, g_rom_size/1024/1024*8);
    DebugMessage(M64MSG_VERBOSE, "ClockRate = %" PRIX32, tohl(ROM_HEADER.ClockRate));
    DebugMessage(M64MSG_INFO, "Version: %" PRIX32, tohl(ROM_HEADER.Release));
    if(tohl(ROM_HEADER.Manufacturer_ID) == 'N')
        DebugMessage(M64MSG_INFO, "Manufacturer: Nintendo");
    else
        DebugMessage(M64MSG_INFO, "Manufacturer: %" PRIX32, tohl(ROM_HEADER.Manufacturer_ID));
    DebugMessage(M64MSG_VERBOSE, "Cartridge_ID: %" PRIX16, ROM_HEADER.Cartridge_ID);
    countrycodestring(ROM_HEADER.Country_code, buffer);
    DebugMessage(M64MSG_INFO, "Country: %s", buffer);
    DebugMessage(M64MSG_VERBOSE, "PC = %" PRIX32, tohl(ROM_HEADER.PC));
    DebugMessage(M64MSG_VERBOSE, "Save type: %d", ROM_SETTINGS.savetype);

    return M64ERR_SUCCESS;
}

m64p_error close_rom(void)
{
    /* Clear Byte-swapped flag, since ROM is now deleted. */
    g_RomWordsLittleEndian = 0;
    DebugMessage(M64MSG_STATUS, "Rom closed.");

    return M64ERR_SUCCESS;
}

m64p_error open_disk(void)
{
    md5_state_t state;
    md5_byte_t digest[16];
    romdatabase_entry* entry;
    char buffer[256];
    int i;

    /* ask the core loader for DD disk filename (Joey64: the libretro build has none; the frontend's path) */
    extern char* retro_dd_path_img;
    char* dd_disk_filename = (g_media_loader.get_dd_disk == NULL)
        ? (retro_dd_path_img ? strdup(retro_dd_path_img) : NULL)
        : g_media_loader.get_dd_disk(g_media_loader.cb_data);

    /* handle the no disk case */
    if (dd_disk_filename == NULL || strlen(dd_disk_filename) == 0) {
        goto no_disk;
    }

    /* Get DD Disk size */
    size_t dd_size = 0;
    if (get_file_size(dd_disk_filename, &dd_size) != file_ok) {
        goto no_disk;
    }

    struct file_storage* fstorage = malloc(sizeof(struct file_storage));
    if (fstorage == NULL) {
        goto no_disk;
    }

    /* Try loading regular disk file */
    if (open_rom_file_storage(fstorage, dd_disk_filename) != file_ok) {
        goto free_fstorage;
    }

    /* Scan disk to deduce disk format and other parameters and expand its size for D64 */
    unsigned int format = 0;
    unsigned int development = 0;
    size_t offset_sys = 0;
    size_t offset_id = 0;
    size_t offset_ram = 0;
    size_t size_ram = 0;
    uint8_t* new_data = scan_and_expand_disk_format(fstorage->data, fstorage->size, &format, &development, &offset_sys, &offset_id, &offset_ram, &size_ram);
    if (new_data == NULL) {
        goto wrong_disk_format;
    }
    else {
        fstorage->data = new_data;
    }

    /* Calculate MD5 hash  */
    md5_init(&state);
    md5_append(&state, (const md5_byte_t*)(fstorage->data), fstorage->size);
    md5_finish(&state, digest);
    for ( i = 0; i < 16; ++i )
        sprintf(buffer+i*2, "%02X", digest[i]);
    buffer[32] = '\0';
    strcpy(ROM_SETTINGS.MD5, buffer);

    /* Look up this disk in the .ini file and fill in goodname, etc */
    if ((entry=ini_search_by_md5(digest)) != NULL)
    {
        strncpy(ROM_SETTINGS.goodname, entry->goodname, 255);
        ROM_SETTINGS.goodname[255] = '\0';
        ROM_SETTINGS.savetype = entry->savetype;
        ROM_SETTINGS.status = entry->status;
        ROM_SETTINGS.players = entry->players;
        ROM_SETTINGS.rumble = entry->rumble;
        ROM_SETTINGS.transferpak = entry->transferpak;
        ROM_SETTINGS.mempak = entry->mempak;
        ROM_SETTINGS.biopak = entry->biopak;
        ROM_SETTINGS.countperop = entry->countperop;
        ROM_SETTINGS.countperopdenompot = entry->countperopdenompot;
        ROM_SETTINGS.disableextramem = entry->disableextramem;
        ROM_SETTINGS.sidmaduration = entry->sidmaduration;
        ROM_SETTINGS.aidmamodifier = entry->aidmamodifier;
        ROM_SETTINGS.forcealignmentofpidma = entry->forcealignmentofpidma;
        ROM_SETTINGS.skippidmapastrdram = entry->skippidmapastrdram;
        ROM_PARAMS.cheats = entry->cheats;
    }
    else
    {
        strcpy(ROM_SETTINGS.goodname, "(unknown disk)");
        /* There's no way to guess the save type, but 4K EEPROM is better than nothing */
        ROM_SETTINGS.savetype = SAVETYPE_EEPROM_4K;
        ROM_SETTINGS.status = 0;
        ROM_SETTINGS.players = 4;
        ROM_SETTINGS.rumble = 1;
        ROM_SETTINGS.transferpak = 0;
        ROM_SETTINGS.mempak = 1;
        ROM_SETTINGS.biopak = 0;
        ROM_SETTINGS.countperop = DEFAULT_COUNT_PER_OP;
        ROM_SETTINGS.countperopdenompot = 0;
        ROM_SETTINGS.disableextramem = DEFAULT_DISABLE_EXTRA_MEM;
        ROM_SETTINGS.sidmaduration = DEFAULT_SI_DMA_DURATION;
        ROM_SETTINGS.aidmamodifier = DEFAULT_AI_DMA_MODIFIER;
        ROM_SETTINGS.forcealignmentofpidma = DEFAULT_FORCE_ALIGNMENT_OF_PI_DMA;
        ROM_SETTINGS.skippidmapastrdram = 0;
        ROM_PARAMS.cheats = NULL;
    }

    /* set system type */
    ROM_PARAMS.systemtype = SYSTEM_NTSC;

    /* clear rom header & size */
    memset(&ROM_HEADER, 0, sizeof(m64p_rom_header));
    ROM_LIBDRAGON = 0;
    memset(ROM_PARAMS.headername, 0, 20);
    g_rom_size = 0;

    close_file_storage(fstorage);
    free(fstorage);
    return M64ERR_SUCCESS;

wrong_disk_format:
    close_file_storage(fstorage);
    dd_disk_filename = NULL; /* already freed in close_file_storage */
free_fstorage:
    free(fstorage);
no_disk:
    if (dd_disk_filename != NULL) {
        free(dd_disk_filename);
    }

    DebugMessage(M64MSG_ERROR, "open_disk(): not a valid disk image");
    return M64ERR_INPUT_INVALID;
}

m64p_error close_disk(void)
{
    DebugMessage(M64MSG_STATUS, "Disk closed.");
    return M64ERR_SUCCESS;
}

/********************************************************************************************/
/* ROM utility functions */

// Get the system type associated to a ROM country code.
static m64p_system_type rom_country_code_to_system_type(uint16_t country_code)
{
    switch (country_code)
    {
        // PAL codes
        case 0x44:
        case 0x46:
        case 0x49:
        case 0x50:
        case 0x53:
        case 0x55:
        case 0x58:
        case 0x59:
            return SYSTEM_PAL;

        // NTSC codes
        case 0x37:
        case 0x41:
        case 0x45:
        case 0x4a:
        default: // Fallback for unknown codes
            return SYSTEM_NTSC;
    }
}

// Converts the homebrew advanced rom header savetype to a m64p_rom_save_type
/* Save type by game ID (header bytes 0x3B-0x3D, e.g. "NSM") for ROMs missing from the database: ROM hacks,
 * randomizers and translations keep the original game's ID. Without this they all got EEPROM 4K, so hacks of
 * 16K EEPROM games (DK64, Banjo-Tooie, Yoshi's Story...) could not save. SRAM and FlashRAM are also auto-detected
 * by the cart on first access, but naming them avoids a wrong guess. Lists from ares
 * (mia/medium/nintendo-64.cpp, ISC license). Returns -1 when the ID is not listed. */
static const char* const kGameIdEeprom16K[] = {
    "NB7", "NGT", "NFU", "NCW", "NCZ", "ND6", "NDO", "ND2", "N3D", "NMX", "NGC", "NIM", "NNB", "NMV", "NM8",
    "NEV", "NPP", "NUB", "NPD", "NRZ", "NR7", "NEP", "NYS",
};
static const char* const kGameIdSram[] = {
    "NTE", "NVB", "NB5", "CFZ", "NFZ", "NSI", "NG6", "NGP", "NYW", "NHY", "NIB", "NPS", "NPA", "NP4", "NJ5",
    "NP6", "NPE", "NJG", "CZL", "NZL", "NKG", "NMF", "NRI", "NUT", "NUM", "NOB", "CPS", "NPM", "NRE", "NAL",
    "NT3", "NS4", "NA2", "NVP", "NWL", "NW2", "NWX",
};
static const char* const kGameIdFlash[] = {
    "NCC", "NCV", "NDA", "NAF", "NJF", "NKJ", "NZS", "NM6", "NCK", "NMQ", "NPN", "NPF", "NPO", "CP2", "NP3",
    "NRH", "NSQ", "NT9", "NW4", "NDP",
};

static int id_in(const char* id, const char* const* list, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (memcmp(id, list[i], 3) == 0)
            return 1;
    return 0;
}

static int rom_savetype_from_game_id(void)
{
    const uint8_t* h = (const uint8_t*)&ROM_HEADER;
    char id[3] = { (char)h[0x3B], (char)h[0x3C], (char)h[0x3D] };
    char region = (char)h[0x3E];
    uint8_t revision = h[0x3F];

    /* ares' per-region exceptions */
    if (memcmp(id, "NK4", 3) == 0) /* Kirby 64: early Japanese revisions use SRAM */
        return (region == 'J' && revision < 2) ? SAVETYPE_SRAM : SAVETYPE_EEPROM_16KB;
    if (memcmp(id, "ND3", 3) == 0 || memcmp(id, "ND4", 3) == 0)
        return region == 'J' ? SAVETYPE_EEPROM_16KB : SAVETYPE_EEPROM_4K;
    if (memcmp(id, "N3H", 3) == 0 && region == 'J')
        return SAVETYPE_SRAM;
    if (id_in(id, kGameIdEeprom16K, sizeof(kGameIdEeprom16K) / sizeof(kGameIdEeprom16K[0])))
        return SAVETYPE_EEPROM_16KB;
    if (id_in(id, kGameIdSram, sizeof(kGameIdSram) / sizeof(kGameIdSram[0])))
        return SAVETYPE_SRAM;
    if (id_in(id, kGameIdFlash, sizeof(kGameIdFlash) / sizeof(kGameIdFlash[0])))
        return SAVETYPE_FLASH_RAM;
    return -1;
}

static unsigned char rom_homebrew_savetype_to_savetype(uint8_t save_type)
{
    unsigned char m64p_save_type;

    switch (save_type)
    {
        default:
        case 0: /* None */
            m64p_save_type = SAVETYPE_NONE;
            break;
        case 1: /* 4K EEPROM */
            m64p_save_type = SAVETYPE_EEPROM_4K;
            break;
        case 2: /* 16K EEPROM */
            m64p_save_type = SAVETYPE_EEPROM_16KB;
            break;
        case 3: /* 256K SRAM */
        case 4: /* 768K SRAM (banked) */
        case 6: /* 1M SRAM */
            m64p_save_type = SAVETYPE_SRAM;
            break;
        case 5: /* Flash RAM */
            m64p_save_type = SAVETYPE_FLASH_RAM;
            break;
    }

    return m64p_save_type;
}

static size_t romdatabase_resolve_round(void)
{
    romdatabase_search *entry;
    romdatabase_entry *ref;
    size_t skipped = 0;

    /* Resolve RefMD5 references */
    for (entry = g_romdatabase.list; entry; entry = entry->next_entry) {
        if (!entry->entry.refmd5)
            continue;

        ref = ini_search_by_md5(entry->entry.refmd5);
        if (!ref) {
            DebugMessage(M64MSG_WARNING, "ROM Database: Error solving RefMD5s");
            continue;
        }

        /* entry is not yet resolved, skip for now */
        if (ref->refmd5) {
            skipped++;
            continue;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_GOODNAME) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_GOODNAME)) {
            entry->entry.goodname = strdup(ref->goodname);
            if (entry->entry.goodname)
                entry->entry.set_flags |= ROMDATABASE_ENTRY_GOODNAME;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_CRC) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_CRC)) {
            entry->entry.crc1 = ref->crc1;
            entry->entry.crc2 = ref->crc2;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_CRC;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_STATUS) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_STATUS)) {
            entry->entry.status = ref->status;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_STATUS;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_SAVETYPE) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_SAVETYPE)) {
            entry->entry.savetype = ref->savetype;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_SAVETYPE;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_PLAYERS) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_PLAYERS)) {
            entry->entry.players = ref->players;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_PLAYERS;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_RUMBLE) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_RUMBLE)) {
            entry->entry.rumble = ref->rumble;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_RUMBLE;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_COUNTEROP) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_COUNTEROP)) {
            entry->entry.countperop = ref->countperop;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_COUNTEROP;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_COUNTEROPDENOM) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_COUNTEROPDENOM)) {
            entry->entry.countperopdenompot = ref->countperopdenompot;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_COUNTEROPDENOM;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_FORCEALIGNMENTOFPIDMA) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_FORCEALIGNMENTOFPIDMA)) {
            entry->entry.forcealignmentofpidma = ref->forcealignmentofpidma;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_FORCEALIGNMENTOFPIDMA;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_SKIPPIDMAPASTRDRAM) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_SKIPPIDMAPASTRDRAM)) {
            entry->entry.skippidmapastrdram = ref->skippidmapastrdram;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_SKIPPIDMAPASTRDRAM;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_CHEATS) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_CHEATS)) {
            if (ref->cheats)
                entry->entry.cheats = strdup(ref->cheats);
            entry->entry.set_flags |= ROMDATABASE_ENTRY_CHEATS;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_EXTRAMEM) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_EXTRAMEM)) {
            entry->entry.disableextramem = ref->disableextramem;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_EXTRAMEM;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_TRANSFERPAK) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_TRANSFERPAK)) {
            entry->entry.transferpak = ref->transferpak;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_TRANSFERPAK;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_MEMPAK) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_MEMPAK)) {
            entry->entry.mempak = ref->mempak;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_MEMPAK;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_BIOPAK) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_BIOPAK)) {
            entry->entry.biopak = ref->biopak;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_BIOPAK;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_SIDMADURATION) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_SIDMADURATION)) {
            entry->entry.sidmaduration = ref->sidmaduration;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_SIDMADURATION;
        }

        if (!isset_bitmask(entry->entry.set_flags, ROMDATABASE_ENTRY_AIDMAMODIFIER) &&
            isset_bitmask(ref->set_flags, ROMDATABASE_ENTRY_AIDMAMODIFIER)) {
            entry->entry.aidmamodifier = ref->aidmamodifier;
            entry->entry.set_flags |= ROMDATABASE_ENTRY_AIDMAMODIFIER;
        }

        free(entry->entry.refmd5);
        entry->entry.refmd5 = NULL;
    }

    return skipped;
}

static void romdatabase_resolve(void)
{
    size_t last_skipped = (size_t)~0ULL;
    size_t skipped;

    do {
        skipped = romdatabase_resolve_round();
        if (skipped == last_skipped) {
            DebugMessage(M64MSG_ERROR, "Unable to resolve rom database entries (loop)");
            break;
        }
        last_skipped = skipped;
    } while (skipped > 0);
}

/********************************************************************************************/
/* INI Rom database functions */

void romdatabase_open(void)
{
    FILE *fPtr;
    char buffer[256];
    romdatabase_search* search = NULL;
    romdatabase_search** next_search;

    int counter, value, lineno;
    unsigned char index;
    const char *pathname = ConfigGetSharedDataFilepath("mupen64plus.ini");

    if(g_romdatabase.have_database)
        return;

    /* Open romdatabase. */
    if (pathname == NULL || (fPtr = fopen(pathname, "rb")) == NULL)
    {
        DebugMessage(M64MSG_ERROR, "Unable to open rom database file '%s'.", pathname);
        return;
    }

    g_romdatabase.have_database = 1;

    /* Clear premade indices. */
    for(counter = 0; counter < 255; ++counter)
        g_romdatabase.crc_lists[counter] = NULL;
    for(counter = 0; counter < 255; ++counter)
        g_romdatabase.md5_lists[counter] = NULL;
    g_romdatabase.list = NULL;

    next_search = &g_romdatabase.list;

    /* Parse ROM database file */
    for (lineno = 1; fgets(buffer, 255, fPtr) != NULL; lineno++)
    {
        char *line = buffer;
        ini_line l = ini_parse_line(&line);
        switch (l.type)
        {
        case INI_SECTION:
        {
            md5_byte_t md5[16];
            if (!parse_hex(l.name, md5, 16))
            {
                DebugMessage(M64MSG_WARNING, "ROM Database: Invalid MD5 on line %i", lineno);
                search = NULL;
                continue;
            }

            *next_search = (romdatabase_search*) malloc(sizeof(romdatabase_search));
            search = *next_search;
            next_search = &search->next_entry;

            memset(search, 0, sizeof(romdatabase_search));

            search->entry.goodname = NULL;
            memcpy(search->entry.md5, md5, 16);
            search->entry.refmd5 = NULL;
            search->entry.crc1 = 0;
            search->entry.crc2 = 0;
            search->entry.status = 0; /* Set default to 0 stars. */
            search->entry.savetype = SAVETYPE_EEPROM_4K;
            search->entry.players = 4;
            search->entry.rumble = 1;
            search->entry.countperop = DEFAULT_COUNT_PER_OP;
            search->entry.countperopdenompot = 0;
            search->entry.disableextramem = DEFAULT_DISABLE_EXTRA_MEM;
            search->entry.cheats = NULL;
            search->entry.transferpak = 0;
            search->entry.mempak = 1;
            search->entry.biopak = 0;
            search->entry.sidmaduration = DEFAULT_SI_DMA_DURATION;
            search->entry.aidmamodifier = DEFAULT_AI_DMA_MODIFIER;
            search->entry.forcealignmentofpidma = 1;
            search->entry.skippidmapastrdram = 0;
            search->entry.set_flags = ROMDATABASE_ENTRY_NONE;

            search->next_entry = NULL;
            search->next_crc = NULL;
            /* Index MD5s by first 8 bits. */
            index = search->entry.md5[0];
            search->next_md5 = g_romdatabase.md5_lists[index];
            g_romdatabase.md5_lists[index] = search;

            break;
        }
        case INI_PROPERTY:
            // This happens if there's stray properties before any section,
            // or if some error happened on INI_SECTION (e.g. parsing).
            if (search == NULL)
            {
                DebugMessage(M64MSG_WARNING, "ROM Database: Ignoring property on line %i", lineno);
                continue;
            }
            if(!strcmp(l.name, "GoodName"))
            {
                search->entry.goodname = strdup(l.value);
                search->entry.set_flags |= ROMDATABASE_ENTRY_GOODNAME;
            }
            else if(!strcmp(l.name, "CRC"))
            {
                char garbage_sweeper;
                if (sscanf(l.value, "%X %X%c", &search->entry.crc1,
                    &search->entry.crc2, &garbage_sweeper) == 2)
                {
                    /* Index CRCs by first 8 bits. */
                    index = search->entry.crc1 >> 24;
                    search->next_crc = g_romdatabase.crc_lists[index];
                    g_romdatabase.crc_lists[index] = search;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_CRC;
                }
                else
                {
                    search->entry.crc1 = search->entry.crc2 = 0;
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid CRC on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "RefMD5"))
            {
                md5_byte_t md5[16];
                if (parse_hex(l.value, md5, 16))
                {
                    search->entry.refmd5 = (md5_byte_t*)malloc(16*sizeof(md5_byte_t));
                    memcpy(search->entry.refmd5, md5, 16);
                }
                else
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid RefMD5 on line %i", lineno);
            }
            else if(!strcmp(l.name, "SaveType"))
            {
                if(!strcmp(l.value, "Eeprom 4KB")) {
                    search->entry.savetype = SAVETYPE_EEPROM_4K;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_SAVETYPE;
                } else if(!strcmp(l.value, "Eeprom 16KB")) {
                    search->entry.savetype = SAVETYPE_EEPROM_16K;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_SAVETYPE;
                } else if(!strcmp(l.value, "SRAM")) {
                    search->entry.savetype = SAVETYPE_SRAM;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_SAVETYPE;
                } else if(!strcmp(l.value, "Flash RAM")) {
                    search->entry.savetype = SAVETYPE_FLASH_RAM;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_SAVETYPE;
                } else if(!strcmp(l.value, "Controller Pack")) {
                    search->entry.savetype = SAVETYPE_CONTROLLER_PAK;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_SAVETYPE;
                } else if(!strcmp(l.value, "None")) {
                    search->entry.savetype = SAVETYPE_NONE;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_SAVETYPE;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid save type on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "Status"))
            {
                if (string_to_int(l.value, &value) && value >= 0 && value < 6) {
                    search->entry.status = value;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_STATUS;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid status on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "Players"))
            {
                if (string_to_int(l.value, &value) && value >= 0 && value < 8) {
                    search->entry.players = value;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_PLAYERS;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid player count on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "Rumble"))
            {
                if(!strcmp(l.value, "Yes")) {
                    search->entry.rumble = 1;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_RUMBLE;
                } else if(!strcmp(l.value, "No")) {
                    search->entry.rumble = 0;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_RUMBLE;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid rumble string on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "CountPerOp"))
            {
                if (string_to_int(l.value, &value) && value > 0 && value <= 16) { /* up to 16: a fraction (CountPerOpDenomPot) needs more than 4 */
                    search->entry.countperop = value;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_COUNTEROP;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid CountPerOp on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "CountPerOpDenomPot"))
            {
                if (string_to_int(l.value, &value) && value >= 0 && value <= 3) {
                    search->entry.countperopdenompot = value;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_COUNTEROPDENOM;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid CountPerOpDenomPot on line %i", lineno);
                }
            }
            else if (!strcmp(l.name, "SkipPiDmaPastRdram"))
            {
                search->entry.skippidmapastrdram = atoi(l.value);
                search->entry.set_flags |= ROMDATABASE_ENTRY_SKIPPIDMAPASTRDRAM;
            }
            else if (!strcmp(l.name, "ForceAlignmentOfPiDma"))
            {
                search->entry.forcealignmentofpidma = atoi(l.value);
                search->entry.set_flags |= ROMDATABASE_ENTRY_FORCEALIGNMENTOFPIDMA;
            }
            else if (!strcmp(l.name, "DisableExtraMem"))
            {
                search->entry.disableextramem = atoi(l.value);
                search->entry.set_flags |= ROMDATABASE_ENTRY_EXTRAMEM;
            }
            else if(!strncmp(l.name, "Cheat", 5))
            {
                size_t len1 = 0, len2 = 0;
                char *newcheat;

                if (search->entry.cheats)
                    len1 = strlen(search->entry.cheats);
                if (l.value)
                    len2 = strlen(l.value);

                /* initial cheat */
                if (len1 == 0 && len2 > 0)
                    search->entry.cheats = strdup(l.value);

                /* append cheat */
                if (len1 != 0 && len2 > 0) {
                    newcheat = malloc(len1 + 1 + len2 + 1);
                    if (!newcheat) {
                        DebugMessage(M64MSG_WARNING, "ROM Database: Failed to append cheat");
                    } else {
                        strcpy(newcheat, search->entry.cheats);
                        strcat(newcheat, ";");
                        strcat(newcheat, l.value);
                        free(search->entry.cheats);
                        search->entry.cheats = newcheat;
                    }
                }

                search->entry.set_flags |= ROMDATABASE_ENTRY_CHEATS;
            }
            else if(!strcmp(l.name, "Transferpak"))
            {
                if(!strcmp(l.value, "Yes")) {
                    search->entry.transferpak = 1;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_TRANSFERPAK;
                } else if(!strcmp(l.value, "No")) {
                    search->entry.transferpak = 0;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_TRANSFERPAK;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid transferpak string on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "Mempak"))
            {
                if(!strcmp(l.value, "Yes")) {
                    search->entry.mempak = 1;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_MEMPAK;
                } else if(!strcmp(l.value, "No")) {
                    search->entry.mempak = 0;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_MEMPAK;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid mempak string on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "Biopak"))
            {
                if(!strcmp(l.value, "Yes")) {
                    search->entry.biopak = 1;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_BIOPAK;
                } else if(!strcmp(l.value, "No")) {
                    search->entry.biopak = 0;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_BIOPAK;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid biopak string on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "SiDmaDuration"))
            {
                if (string_to_int(l.value, &value) && value >= 0 && value <= 0x10000) {
                    search->entry.sidmaduration = value;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_SIDMADURATION;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid SiDmaDuration on line %i", lineno);
                }
            }
            else if(!strcmp(l.name, "AiDmaModifier"))
            {
                if (string_to_int(l.value, &value) && value >= 0 && value <= 200) {
                    search->entry.aidmamodifier = value;
                    search->entry.set_flags |= ROMDATABASE_ENTRY_AIDMAMODIFIER;
                } else {
                    DebugMessage(M64MSG_WARNING, "ROM Database: Invalid AiDmaModifier on line %i", lineno);
                }
            }
            else
            {
                DebugMessage(M64MSG_WARNING, "ROM Database: Unknown property on line %i", lineno);
            }
            break;
        default:
            break;
        }
    }

    fclose(fPtr);
    romdatabase_resolve();
}

void romdatabase_close(void)
{
    if (!g_romdatabase.have_database)
        return;

    while (g_romdatabase.list != NULL)
        {
        romdatabase_search* search = g_romdatabase.list->next_entry;
        if(g_romdatabase.list->entry.goodname)
            free(g_romdatabase.list->entry.goodname);
        if(g_romdatabase.list->entry.refmd5)
            free(g_romdatabase.list->entry.refmd5);
        free(g_romdatabase.list->entry.cheats);
        free(g_romdatabase.list);
        g_romdatabase.list = search;
        }

    g_romdatabase.have_database = 0;
}

static romdatabase_entry* ini_search_by_md5(md5_byte_t* md5)
{
    romdatabase_search* search;

    if(!g_romdatabase.have_database)
        return NULL;

    search = g_romdatabase.md5_lists[md5[0]];

    while (search != NULL && memcmp(search->entry.md5, md5, 16) != 0)
        search = search->next_md5;

    if(search==NULL)
        return NULL;

    return &(search->entry);
}

romdatabase_entry* ini_search_by_crc(unsigned int crc1, unsigned int crc2)
{
    romdatabase_search* search;
    romdatabase_entry* found_entry = NULL;

    if(!g_romdatabase.have_database) 
        return NULL;

    search = g_romdatabase.crc_lists[((crc1 >> 24) & 0xff)];

    // because CRCs can be ambiguous (there can be multiple database entries with the same CRC),
    // we will prefer MD5 hashes instead. If the given CRC matches more than one entry in the
    // database, we will return no match.
    while (search != NULL)
    {
        if (search->entry.crc1 == crc1 && search->entry.crc2 == crc2)
        {
            if (found_entry != NULL)
                return NULL;
            found_entry = &search->entry;
        }
        search = search->next_crc;
    }

    return found_entry;
}


