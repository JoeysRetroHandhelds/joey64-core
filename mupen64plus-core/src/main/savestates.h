/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - savestates.h                                            *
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

#ifndef __SAVESTAVES_H__
#define __SAVESTAVES_H__

typedef enum _savestates_job
{
    savestates_job_nothing,
    savestates_job_load,
    savestates_job_save
} savestates_job;

typedef enum _savestates_type
{
    savestates_type_unknown,
    savestates_type_m64p,
    savestates_type_pj64_zip,
    savestates_type_pj64_unc
} savestates_type;

savestates_job savestates_get_job(void);
void savestates_set_job(savestates_job j, savestates_type t, const char *fn);
void savestates_init(void);
void savestates_deinit(void);

int savestates_load(void);
int savestates_save(void);

void savestates_select_slot(unsigned int s);
unsigned int savestates_get_slot(void);
void savestates_set_autoinc_slot(int b);
void savestates_inc_slot(void);

#ifndef __LIBRETRO__
int savestates_save_m64p(const struct device* dev, char *filepath);
int savestates_load_m64p(struct device* dev, char *filepath);
#else
int savestates_save_m64p(const struct device* dev, void *data);
int savestates_load_m64p(struct device* dev, const void *data);
/* Joey64: set by libretro.c around run-ahead's own saves and loads (the TLB tables' skip) */
void savestates_ra_release(void);
extern int savestates_ra_context; /* 1: run-ahead's own state, 2: and copy-on-write (smart sync on), 3: netplay rollback's, RDRAM copied by a worker */
/* set by libretro.c: parallel-RDP's scissor, two words read (restore 0) or put back; null words: a state without them */
extern void (*savestates_rdp_scissor)(uint32_t *words, int restore);
/* What the RSP plugin keeps between two runs (registers, vector unit, delay slot), in states since 1.12: returns the
 * size in bytes and, with a buffer, copies it out (restore 0) or puts it back (1). NULL with a plugin without it. */
#define SAVESTATES_RSP_REGS_MAX 1536
extern size_t (*savestates_rsp_regs)(void *buf, int restore);
extern void (*savestates_rdp_settle)(void); /* set by libretro.c: parallel-RDP's settle for run-ahead */
extern void (*savestates_load_settle)(void); /* the same before any other load */
extern int savestates_rewind_save; /* set by libretro.c: this save is a moment of the frontend's rewind recording */
/* audit 3 L2: the next save writes savestates_ra_gen into its mark (0: none); a load leaves the state's in
 * savestates_loaded_gen */
extern unsigned int savestates_ra_gen, savestates_loaded_gen;
#endif

#endif /* __SAVESTAVES_H__ */

