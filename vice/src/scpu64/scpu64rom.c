/*
 * scpu64rom.c
 *
 * Written by
 *  Andreas Boose <viceteam@t-online.de>
 *
 * This file is part of VICE, the Versatile Commodore Emulator.
 * See README for copyright notice.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA
 *  02111-1307  USA.
 *
 */

#include "vice.h"

#include <stdio.h>
#include <string.h>

#include "scpu64-resources.h"
#include "scpu64mem.h"
#include "scpu64rom.h"
#include "log.h"
#include "mem.h"
#include "machine.h"
#include "resources.h"
#include "sha1.h"
#include "sysfile.h"
#include "types.h"

/* #define DEBUG_SCPUROM */

#ifdef DEBUG_SCPUROM
#define DBG(x)  log_printf x
#else
#define DBG(x)
#endif

static log_t scpu64rom_log = LOG_DEFAULT;

unsigned int scpu64rom_version = SCPU_ROM_UNKNOWN;

uint8_t scpu64rom_scpu64_rom[SCPU64_SCPU64_ROM_MAXSIZE];
unsigned int scpu64rom_kernal64_offset = 0;

/* added to resolve linking issues with LTK. LTK will disable itself if
   xscpu64 attempts to attach to it. */
uint8_t *c64memrom_basic64_rom = NULL;
uint8_t *c64memrom_kernal64_rom = NULL;
uint8_t *c64memrom_kernal64_trap_rom = NULL;

/* Flag: nonzero if the ROMs have been loaded.  */
static int rom_loaded = 0;

int scpu64rom_load_chargen(const char *rom_name)
{
    if (!rom_loaded) {
        return 0;
    }

    /* Load chargen ROM.  */

    if (sysfile_load(rom_name, machine_name, mem_chargen_rom, SCPU64_CHARGEN_ROM_SIZE, SCPU64_CHARGEN_ROM_SIZE) < 0) {
        log_error(scpu64rom_log, "Couldn't load character ROM `%s'.", rom_name);
        return -1;
    }

    return 0;
}


static unsigned char vice_scpu_rom_hash[0x14] = {
0x1a, 0xdc, 0x95, 0xbe, 0xbe, 0x9e, 0xea, 0x8c,
0x11, 0x2d, 0x40, 0xcd, 0x04, 0xab, 0x7a, 0x8d,
0x75, 0xc4, 0xf9, 0x61
};
#if 0
static unsigned char scpu_rom_hash[0x14] = {
0xb2, 0x28, 0x2a, 0xb1, 0x1a, 0x5f, 0xc5, 0x4d,
0xe8, 0xac, 0x4a, 0x92, 0x9a, 0x9e, 0x8d, 0x29,
0x11, 0xd4, 0x4c, 0xd3
};
#endif
static unsigned char scpu_rom_hash[0x14] = {
0x67, 0xdf, 0xd1, 0x9f, 0x3e, 0xb3, 0x64, 0x9d,
0x6f, 0x3f, 0x66, 0x31, 0xe4, 0x4d, 0x0b, 0xd3,
0x6b, 0x8d, 0x8d, 0x19,
};

int scpu64rom_load_scpu64(const char *rom_name)
{
    int size, i;
    unsigned char hash_out[0x20]; /* 20 bytes */

    if (!rom_loaded) {
        return 0;
    }

    DBG(("scpu64rom_load_scpu64: '%s'", rom_name ? rom_name : "<NULL>"));

    /* Load SCPU64 ROM.  */
    size = sysfile_load(rom_name, machine_name, scpu64rom_scpu64_rom, SCPU64_SCPU64_ROM_MINSIZE, SCPU64_SCPU64_ROM_MAXSIZE);
    if (size < 0 || (size & (size - 1))) {
        log_error(scpu64rom_log, "Couldn't load SCPU64 ROM `%s'.", rom_name);
        return -1;
    }

    SHA1(hash_out, scpu64rom_scpu64_rom, size);
#ifdef DEBUG_SCPUROM
    log_debug(LOG_DEFAULT, "%02x %02x %02x %02x %02x %02x %02x %02x ", hash_out[0x00], hash_out[0x01], hash_out[0x02], hash_out[0x03], hash_out[0x04], hash_out[0x05], hash_out[0x06], hash_out[0x07]);
    log_debug(LOG_DEFAULT, "%02x %02x %02x %02x %02x %02x %02x %02x ", hash_out[0x08], hash_out[0x09], hash_out[0x0a], hash_out[0x0b], hash_out[0x0c], hash_out[0x0d], hash_out[0x0e], hash_out[0x0f]);
    log_debug(LOG_DEFAULT, "%02x %02x %02x %02x %02x %02x %02x %02x ", hash_out[0x10], hash_out[0x11], hash_out[0x12], hash_out[0x13], hash_out[0x14], hash_out[0x15], hash_out[0x16], hash_out[0x17]);
    log_debug(LOG_DEFAULT, "%02x %02x %02x %02x %02x %02x %02x %02x ", hash_out[0x18], hash_out[0x19], hash_out[0x1a], hash_out[0x1b], hash_out[0x1c], hash_out[0x1d], hash_out[0x1e], hash_out[0x1f]);
#endif

    /* create ROM mirrors */
    for (i = 0 ;i < SCPU64_SCPU64_ROM_MAXSIZE - size; i += size) {
        DBG(("%d <- %d len: %d", i, SCPU64_SCPU64_ROM_MAXSIZE - size, size));
        memcpy(scpu64rom_scpu64_rom + i, scpu64rom_scpu64_rom + SCPU64_SCPU64_ROM_MAXSIZE - size, size);
    }

    scpu64rom_kernal64_offset = 0;
    /* initialize the trap rom image */
    if (memcmp(vice_scpu_rom_hash, hash_out, 0x14) == 0) {
        log_message(LOG_DEFAULT, "detected VICE SCPU replacement ROM.");
        scpu64rom_kernal64_offset = 0x4100;
        scpu64rom_version = SCPU_ROM_VICE;
    } else if (memcmp(scpu_rom_hash, hash_out, 0x14) == 0) {
        log_message(LOG_DEFAULT, "detected original SCPU ROM.");
        scpu64rom_kernal64_offset = 0xe000;
        scpu64rom_version = SCPU_ROM_V1;
    } else {
        log_warning(LOG_DEFAULT, "detected SCPU ROM is unknown, kernal traps will not work.");
    }
    DBG(("size:%d maxsize:%d kernal at:%04x", size, SCPU64_SCPU64_ROM_MAXSIZE, scpu64rom_kernal64_offset));

    if (scpu64rom_kernal64_offset) {
        /* FIXME: copy kernal into the trap ram, else the checkbytes can not be found */
        memcpy(&mem_trap_ram[0], &scpu64rom_scpu64_rom[scpu64rom_kernal64_offset], 0x2000);
    }

    mem_initialize_trap_rom();

    return 0;
}

int mem_load(void)
{
    const char *rom_name = NULL;

    if (scpu64rom_log == LOG_DEFAULT) {
        scpu64rom_log = log_open("SCPU64MEM");
    }

    rom_loaded = 1;

    if (resources_get_string("ChargenName", &rom_name) < 0) {
        return -1;
    }
    if (scpu64rom_load_chargen(rom_name) < 0) {
        return -1;
    }

    if (resources_get_string("SCPU64Name", &rom_name) < 0) {
        return -1;
    }
    if (scpu64rom_load_scpu64(rom_name) < 0) {
        return -1;
    }

    return 0;
}
