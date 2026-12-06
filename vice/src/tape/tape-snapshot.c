/*
 * tape-snapshot.c - Tape snapshot module.
 *
 * Written by
 *  Andreas Matthies <andreas.matthies@gmx.net>
 *  groepaz <groepaz@gmx.net>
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
#include <stdlib.h>

#include "archdep.h"
#include "datasette.h"
#include "lib.h"
#include "log.h"
#include "resources.h"
#include "snapshot.h"
#include "t64.h"
#include "tap.h"
#include "tape-snapshot.h"
#include "tape.h"
#include "types.h"
#include "zfile.h"


/* Logging.  */
static log_t tape_snapshot_log = LOG_DEFAULT;

/* T64IMAGE 1.1 snapshot module format:

   type  | name                             | description
   ------------------------------------------------------
   DWORD | t64_size                         |
   ARRAY | t64 file data                    |
*/

#define T64IMAGE_SNAP_MAJOR 1
#define T64IMAGE_SNAP_MINOR 1

static void tape_snapshot_open_log(void)
{
    if (tape_snapshot_log == LOG_DEFAULT) {
        tape_snapshot_log = log_open("Tape Snapshot");
    }
}

/* Write the whole tape image file `ftap' into a new snapshot module `name':
   a DWORD with the size followed by the file data. The file position is kept.

   Returns 0 on success, -1 on error. */
static int tape_snapshot_write_image_module(snapshot_t *s, FILE *ftap,
                                            const char *name,
                                            uint8_t major, uint8_t minor)
{
    snapshot_module_t *m;
    long pos;
    long size;
    uint8_t buffer[256];
    size_t len;
    int ret = -1;

    if (ftap == NULL) {
        log_error(tape_snapshot_log, "%s: tape image file is not open.", name);
        return -1;
    }

    m = snapshot_module_create(s, name, major, minor);
    if (m == NULL) {
        return -1;
    }

    /* remember current position */
    pos = ftell(ftap);
    if (pos < 0 || fseek(ftap, 0, SEEK_END) != 0) {
        log_error(tape_snapshot_log, "%s: cannot move to the end of the tape image.", name);
        goto out;
    }
    size = ftell(ftap);
    if (size < 0) {
        log_error(tape_snapshot_log, "%s: cannot get the size of the tape image.", name);
        goto out;
    }
    if (SMW_DW(m, (uint32_t)size) < 0) {
        log_error(tape_snapshot_log, "%s: cannot write the size of the tape image.", name);
        goto out;
    }

    if (fseek(ftap, 0, SEEK_SET) != 0) {
        log_error(tape_snapshot_log, "%s: cannot move to the start of the tape image.", name);
        goto out;
    }

    /* copy the file to the snapshot module */
    while (size > 0) {
        len = fread(buffer, 1, sizeof(buffer), ftap);
        if (len == 0) {
            /* the file got shorter, or a read error */
            log_error(tape_snapshot_log, "%s: cannot read the tape image.", name);
            goto out;
        }
        if ((long)len > size) {
            len = (size_t)size;
        }
        if (SMW_BA(m, buffer, (unsigned int)len) < 0) {
            log_error(tape_snapshot_log, "%s: cannot write the tape image.", name);
            goto out;
        }
        size -= (long)len;
    }
    ret = 0;

out:
    /* restore position */
    if (pos >= 0) {
        fseek(ftap, pos, SEEK_SET);
    }
    if (snapshot_module_close(m) < 0) {
        ret = -1;
    }
    return ret;
}

static int tape_snapshot_write_t64image_module(int port, snapshot_t *s)
{
    t64_t *t64 = (t64_t*)tape_image_dev[port]->data;

    return tape_snapshot_write_image_module(s,
                                            t64 != NULL ? t64->fd : NULL,
                                            "T64IMAGE",
                                            T64IMAGE_SNAP_MAJOR,
                                            T64IMAGE_SNAP_MINOR);
}


/* Read the tape image stored in snapshot module `name' into a temporary
   file and attach that to the datasette at `port'. The temporary file is
   deleted when the image is detached again.

   Returns 0 when the image was attached, 1 if the snapshot has no such
   module, and -1 on error. */
static int tape_snapshot_read_image_module(int port, snapshot_t *s,
                                           const char *name,
                                           uint8_t major_max,
                                           uint8_t minor_max)
{
    uint8_t major_version, minor_version;
    snapshot_module_t *m;
    uint8_t *buffer;
    char *filename = NULL;
    FILE *ftap;
    uint32_t size;

    m = snapshot_module_open(s, name, &major_version, &minor_version);
    if (m == NULL) {
        /* no image found */
        return 1;
    }

    if (snapshot_version_is_bigger(major_version, minor_version, major_max, minor_max)) {
        log_error(tape_snapshot_log,
                  "Snapshot module version (%d.%d) newer than %d.%d.",
                  major_version, minor_version,
                  major_max, minor_max);
    }

    if (SMR_DW(m, &size) < 0
        || size == 0
        || size > snapshot_module_get_remaining(m)) {
        log_error(tape_snapshot_log, "Invalid %s snapshot module.", name);
        snapshot_module_close(m);
        return -1;
    }

    buffer = lib_malloc(size);
    if (SMR_BA(m, buffer, size) < 0) {
        log_error(tape_snapshot_log, "Invalid %s snapshot module.", name);
        lib_free(buffer);
        snapshot_module_close(m);
        return -1;
    }
    snapshot_module_close(m);

    /* create temporary file */
    ftap = archdep_mkstemp_fd(&filename, MODE_WRITE);
    if (ftap == NULL) {
        log_error(tape_snapshot_log, "Could not create temporary file!");
        lib_free(buffer);
        return -1;
    }

    if (fwrite(buffer, size, 1, ftap) != 1) {
        log_error(tape_snapshot_log, "Could not write temporary file %s", filename);
        lib_free(buffer);
        fclose(ftap);
        archdep_remove(filename);
        lib_free(filename);
        return -1;
    }
    lib_free(buffer);
    fclose(ftap);

    if (tape_image_attach(port + 1, filename) < 0) {
        archdep_remove(filename);
        lib_free(filename);
        return -1;
    }

    /* delete the temporary file when the tape image is closed */
    if (zfile_close_action(filename, ZFILE_DEL, NULL) < 0) {
        log_warning(tape_snapshot_log, "Temporary file %s is not deleted.", filename);
    }
    lib_free(filename);
    return 0;
}

static int tape_snapshot_read_t64image_module(int port, snapshot_t *s)
{
    return tape_snapshot_read_image_module(port, s, "T64IMAGE",
                                           T64IMAGE_SNAP_MAJOR,
                                           T64IMAGE_SNAP_MINOR);
}


/* TAPIMAGE 1.0 snapshot module format:

   type  | name                             | description
   ------------------------------------------------------
   DWORD | tap_size                         |
   ARRAY | tap file data                    |
*/

#define TAPIMAGE_SNAP_MAJOR 1
#define TAPIMAGE_SNAP_MINOR 0

static int tape_snapshot_write_tapimage_module(int port, snapshot_t *s)
{
    tap_t *tap = (tap_t*)tape_image_dev[port]->data;

    return tape_snapshot_write_image_module(s,
                                            tap != NULL ? tap->fd : NULL,
                                            "TAPIMAGE",
                                            TAPIMAGE_SNAP_MAJOR,
                                            TAPIMAGE_SNAP_MINOR);
}


static int tape_snapshot_read_tapimage_module(int port, snapshot_t *s)
{
    return tape_snapshot_read_image_module(port, s, "TAPIMAGE",
                                           TAPIMAGE_SNAP_MAJOR,
                                           TAPIMAGE_SNAP_MINOR);
}


/* TAPE 1.0 snapshot module format:

   preceded by tape image snapshot module

   type  | name                             | description
   ------------------------------------------------------
   BYTE  | read_only                        |
   BYTE  | type                             |
   BYTE  | t64->current_file_number         |
   DWORD | t64->current_file_seek_position  |
   DWORD | tap->size                        |
   BYTE  | tap->version                     |
   BYTE  | tap->system                      |
   DWORD | tap->current_file_seek_position  |
   DWORD | tap->offset                      |
   DWORD | tap->cycle_counter               |
   DWORD | tap->cycle_counter_total         |
   DWORD | tap->counter                     |
   DWORD | tap->mode                        |
   DWORD | tap->read_only                   |
   DWORD | tap->has_changed                 |
*/

#define TAPE_SNAP_MAJOR 1
#define TAPE_SNAP_MINOR 0

static const char snap_module_name[] = "TAPE";

int tape_snapshot_write_module(int port, snapshot_t *s, int save_image)
{
    snapshot_module_t *m;
    tap_t *tap;
    t64_t *t64;

    tape_snapshot_open_log();

    if (tape_image_dev[port] == NULL ||
        tape_image_dev[port]->name == NULL) {
        /* no image exists, early exit */
        return 0;
    }

    /* if enabled, save the actual tape image into the snapshot */
    if (save_image) {
        switch (tape_image_dev[port]->type) {
            case TAPE_TYPE_T64:
                if (tape_snapshot_write_t64image_module(port, s) < 0) {
                    return -1;
                }
                break;
            case TAPE_TYPE_TAP:
                if (tape_snapshot_write_tapimage_module(port, s) < 0) {
                    return -1;
                }
                break;
            default:
                break;
        }
    }

    m = snapshot_module_create(s, snap_module_name, TAPE_SNAP_MAJOR, TAPE_SNAP_MINOR);
    if (m == NULL) {
        return -1;
    }

    if (0
        || SMW_B(m, (uint8_t)tape_image_dev[port]->read_only) < 0
        || SMW_B(m, (uint8_t)tape_image_dev[port]->type) < 0) {
        snapshot_module_close(m);
        return -1;
    }

    switch (tape_image_dev[port]->type) {
        case TAPE_TYPE_T64:
            /* FIXME: this needs more testing and might not be complete */
            t64 = (t64_t*)tape_image_dev[port]->data;
            if (t64 == NULL
                || SMW_B(m, (uint8_t)t64->current_file_number) < 0
                || SMW_DW(m, t64->current_file_seek_position) < 0) {
                snapshot_module_close(m);
                return -1;
            }
            break;
        case TAPE_TYPE_TAP:
            tap = (tap_t*)tape_image_dev[port]->data;
            if (tap == NULL
                || SMW_DW(m, tap->size) < 0
                || SMW_B(m, tap->version) < 0
                || SMW_B(m, tap->system) < 0
                || SMW_DW(m, tap->current_file_seek_position) < 0
                || SMW_DW(m, tap->offset) < 0
                || SMW_DW(m, tap->cycle_counter) < 0
                || SMW_DW(m, tap->cycle_counter_total) < 0
                || SMW_DW(m, tap->counter) < 0
                || SMW_DW(m, tap->mode) < 0
                || SMW_DW(m, tap->read_only) < 0
                || SMW_DW(m, tap->has_changed) < 0) {
                snapshot_module_close(m);
                return -1;
            }

            break;
        default:
            break;
    }

    return snapshot_module_close(m);
}


int tape_snapshot_read_module(int port, snapshot_t *s)
{
    uint8_t major_version, minor_version;
    snapshot_module_t *m;
    unsigned int snap_type;
    tap_t *tap;
    t64_t *t64;
    int imagefound = 0;
    int rc;

    tape_snapshot_open_log();

    /* the actual image comes first */
    rc = tape_snapshot_read_tapimage_module(port, s);
    if (rc < 0) {
        return -1;
    }
    imagefound |= (rc == 0);
    rc = tape_snapshot_read_t64image_module(port, s);
    if (rc < 0) {
        return -1;
    }
    imagefound |= (rc == 0);

    if (imagefound == 0) {
        /* no tape attached */
        tape_image_detach_internal(port + 1);
        return 0;
    }

    /* read TAPE module */
    m = snapshot_module_open(s, snap_module_name,
                             &major_version, &minor_version);
    if (m == NULL) {
        /* no tape attached */
        tape_image_detach_internal(port + 1);
        return 0;
    }

    if (0
        || SMR_B_INT(m, (int *)&tape_image_dev[port]->read_only) < 0
        || SMR_B_INT(m, (int *)&snap_type) < 0) {
        snapshot_module_close(m);
        return -1;
    }

    if (snap_type != tape_image_dev[port]->type) {
        /* attached image type is not correct */
        log_error(tape_snapshot_log,
                  "No tape image attached or type not correct.");
        snapshot_module_close(m);
        return -1;
    }

    switch (tape_image_dev[port]->type) {
        case TAPE_TYPE_T64:
            /* FIXME: this needs more testing and might not be complete */
            t64 = (t64_t*)tape_image_dev[port]->data;
            if (t64 == NULL
                || SMR_B_INT(m, &t64->current_file_number) < 0
                || SMR_DW(m, (uint32_t *)&t64->current_file_seek_position) < 0) {
                snapshot_module_close(m);
                return -1;
            }
            break;
        case TAPE_TYPE_TAP:
            tap = (tap_t*)tape_image_dev[port]->data;
            if (tap == NULL
                || SMR_DW(m, (uint32_t *)&tap->size) < 0
                || SMR_B(m, &tap->version) < 0
                || SMR_B(m, &tap->system) < 0
                || SMR_DW(m, (uint32_t *)&tap->current_file_seek_position) < 0
                || SMR_DW(m, (uint32_t *)&tap->offset) < 0
                || SMR_DW(m, (uint32_t *)&tap->cycle_counter) < 0
                || SMR_DW(m, (uint32_t *)&tap->cycle_counter_total) < 0
                || SMR_DW(m, (uint32_t *)&tap->counter) < 0
                || SMR_DW(m, (uint32_t *)&tap->mode) < 0
                || SMR_DW(m, (uint32_t *)&tap->read_only) < 0
                || SMR_DW(m, (uint32_t *)&tap->has_changed) < 0) {
                snapshot_module_close(m);
                return -1;
            }

            break;
        default:
            break;
    }

    return snapshot_module_close(m);
}
