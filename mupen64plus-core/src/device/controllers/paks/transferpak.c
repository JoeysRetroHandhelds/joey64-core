/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - transferpak.c                                           *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2014 Bobby Smiles                                       *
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

/* This work is based on the NRage plugin source.
 * Transfer pak emulation is certainly NOT accurate
 * but without proper reverse-engineering this as good as we can get.
 */

#include "transferpak.h"

#include "api/m64p_types.h"
#include "api/callbacks.h"

#include "device/gb/gb_cart.h"
#include "device/controllers/game_controller.h"

#include <stdlib.h>
#include <string.h>

#define RESET_MODE_CART_ENABLE_BIT UINT32_C(0x00000001)
#define RESET_MODE_PAK_ENABLE_BIT UINT32_C(0x00000080)

/* Joey64 (2026-11-16): joybus time of a Transfer Pak access, in CP0 count units, added to the SI DMA that ran it
 * (si_controller.c). A pak read or write moves 32 bytes over the joybus, about 1 ms on hardware (~54000); the core
 * finished them almost at once. Pokemon Stadium's GB Tower copies the whole Game Boy ROM while the Game Boy boot
 * logo runs and starts the game only if the copy is still running when the logo ends (PC 0x100); a copy that ended
 * first left the Game Boy stopped on the logo for good. Below ~6000 it still fails. The default is the hardware time
 * (Joey 2026-11-16: use the real N64 number): the joybus runs at 4 us a bit and a pak read sends 3 bytes and gets
 * 33 back, 288 bits = ~1.15 ms = ~54000 at the 46.875 MHz count rate. N64_TPAK_SI=<n> sets it for dev. */
#define TPAK_SI_DEFAULT 54000
uint32_t g_tpak_si_extra;

static void tpak_si_time(void)
{
    static int per = -1;
    if (per < 0) { const char* e = getenv("N64_TPAK_SI"); per = e ? atoi(e) : TPAK_SI_DEFAULT; }
    g_tpak_si_extra += (uint32_t)per;
}

static uint16_t gb_cart_address(unsigned int bank, uint16_t address)
{
    return (address & 0x3fff) | (bank * 0x4000);
}

void init_transferpak(struct transferpak* tpk, struct gb_cart* gb_cart)
{
    tpk->gb_cart = gb_cart;
}

void poweron_transferpak(struct transferpak* tpk)
{
    tpk->enabled = 0;
    tpk->bank = 0;
    tpk->cart_enabled = 0;
    tpk->reset_state = 3;

    if (tpk->gb_cart != NULL) {
        poweron_gb_cart(tpk->gb_cart);
    }
}

void change_gb_cart(struct transferpak* tpk, struct gb_cart* gb_cart)
{
    tpk->enabled = 0;
    tpk->cart_enabled = 0;
    tpk->reset_state = 3;
    tpk->gb_cart = gb_cart;

    if (gb_cart != NULL) {
        poweron_gb_cart(gb_cart);
    }
}

static void plug_transferpak(void* pak)
{
    struct transferpak* tpk = (struct transferpak*)pak;
    poweron_transferpak(tpk);
}

static void unplug_transferpak(void* pak)
{
}

static void read_transferpak(void* pak, uint16_t address, uint8_t* data, size_t size)
{
    struct transferpak* tpk = (struct transferpak*)pak;
    uint8_t value = 0;

    DebugMessage(M64MSG_VERBOSE, "tpak read: %04x", address);

    switch(address >> 12)
    {
    case 0x8:
        /* get gb cart state (enabled/disabled) */
        value = (tpk->enabled) ? 0x84 : 0x00;

        DebugMessage(M64MSG_VERBOSE, "tpak get cart state: %02x", value);
        memset(data, value, size);
        break;

    case 0xb:
    {
        /* No Game Boy cartridge in the pak: bit 6 alone, "not inserted", as cen64 (si/pak_transfer.c) and upstream
         * mupen64plus-core's CART_NOT_INSERTED. Here it read 0x80 (a cartridge in access mode 0), so Pokemon Stadium read
         * the header from an empty slot and stopped on "There is a problem with the GB Game Pak's connector" with no way
         * on (player report, 0.2.10, Odin 2; RG 476H 2026-11-30). N64_TPAK_EMPTY_OLD=1 gives the old answer. */
        static int emptyOld = -1;
        if (emptyOld < 0) { const char* e = getenv("N64_TPAK_EMPTY_OLD"); emptyOld = e && *e == '1'; }
        if (tpk->gb_cart == NULL && tpk->enabled && !emptyOld) {
            DebugMessage(M64MSG_VERBOSE, "tpak read 0xB => 40 (no cartridge)");
            memset(data, 0x40, size);
            break;
        }
        if (tpk->gb_cart && tpk->cart_enabled) {
            value |= RESET_MODE_CART_ENABLE_BIT;
        }

        value |= (uint8_t)((tpk->reset_state & 3) << 2);
 
        if (tpk->enabled) {
            value |= RESET_MODE_PAK_ENABLE_BIT;
        }
 
        if (tpk->cart_enabled && tpk->reset_state == 3) {
            tpk->reset_state = 2;
        } else if (!tpk->cart_enabled && tpk->reset_state == 2) {
            tpk->reset_state = 1;
        } else if (!tpk->cart_enabled && tpk->reset_state == 1) {
            tpk->reset_state = 0;
        }
 
        DebugMessage(M64MSG_VERBOSE, "tpak read 0xB => %02x", value);
        memset(data, value, size);
        break;
    }

    case 0xc:
    case 0xd:
    case 0xe:
    case 0xf:
        /* read gb cart */
        if (tpk->enabled)
        {
            DebugMessage(M64MSG_VERBOSE, "tpak read cart: %04x", address);

            if (tpk->gb_cart != NULL) {
                read_gb_cart(tpk->gb_cart, gb_cart_address(tpk->bank, address), data, size);
            }
        }
        break;

    default:
        DebugMessage(M64MSG_WARNING, "Unknown tpak read: %04x", address);
    }
    tpak_si_time();
}

static void write_transferpak(void* pak, uint16_t address, const uint8_t* data, size_t size)
{
    struct transferpak* tpk = (struct transferpak*)pak;
    uint8_t value = data[size-1];

    tpak_si_time();

    DebugMessage(M64MSG_VERBOSE, "tpak write: %04x <- %02x", address, value);

    switch(address >> 12)
    {
    case 0x8:
        /* enable / disable gb cart */
        switch(value)
        {
        case 0xfe:
            tpk->enabled = 0;
            DebugMessage(M64MSG_VERBOSE, "tpak disabled");
            break;
        case 0x84:
            if (!tpk->enabled)
            {
                tpk->bank = 3;
                tpk->cart_enabled = 0;
                tpk->reset_state = 0;
            }

            tpk->enabled = 1;
            DebugMessage(M64MSG_VERBOSE, "tpak enabled");
            break;
        default:
            DebugMessage(M64MSG_WARNING, "Unknown tpak write: %04x <- %02x", address, value);
        }
        break;

    case 0xa:
        /* set gb cart bank */
        if (tpk->enabled)
        {
            tpk->bank = value > 3 ? 0 : value;
            DebugMessage(M64MSG_VERBOSE, "tpak set bank %02x", tpk->bank);
        }
        break;

    case 0xb:
        /* set gb cart access mode */
        if (tpk->enabled)
        {
            tpk->reset_state  = 3;
            tpk->cart_enabled = 1;

            if ((value & 0xfe) != 0)
            {
                DebugMessage(M64MSG_WARNING, "Unknown tpak write: %04x <- %02x", address, value);
            }
        }
        break;

    case 0xc:
    case 0xd:
    case 0xe:
    case 0xf:
        /* write gb cart */
        if (tpk->enabled)
        {
            DebugMessage(M64MSG_VERBOSE, "tpak write gb: %04x <- %02x", address, value);

            if (tpk->gb_cart != NULL) {
                write_gb_cart(tpk->gb_cart, gb_cart_address(tpk->bank, address), data, size);
            }
        }
        break;
    default:
        DebugMessage(M64MSG_WARNING, "Unknown tpak write: %04x <- %02x", address, value);
    }
}

/* Transfer pak definition */
const struct pak_interface g_itransferpak =
{
    "Transfer pak",
    plug_transferpak,
    unplug_transferpak,
    read_transferpak,
    write_transferpak
};
