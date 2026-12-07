/*
 * us-unixwin-device.c
 *
 * Written by
 *  LouDnl <vice@mail.loudai.nl>
 *
 * Based on vice code written by
 *  Simon White <sidplay2@yahoo.com>
 *  Marco van den Heuvel <blackystardust68@yahoo.com>
 *
 * This file is part of VICE, modified from the other hardware sid sources.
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

#if defined(HAVE_USBSID)

#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdint.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h> /* TIMESPEC */
#include <time.h> /* TIMESPEC */

#include "alarm.h"
#include "archdep_tick.h"
#include "us-unixwin.h"
#include "usbsid.h"
#include "log.h"
#include "maincpu.h"
#include "machine.h"
#include "resources.h"
#include "sid-resources.h"
#include "types.h"

#include "USBSIDInterface.h"
#include "USBSIDManagerInterface.h"

/* Read modes (SidUSBSIDReadMode)
 * 0: threaded cycled writes, reads return the last written value
 * 1: unthreaded writes and synchronous reads of every register, for clone
 *    configuration tools, no cycle exact writes or digis */
#define US_READMODE_NORMAL 0
#define US_READMODE_EXACT  1

/* Read loop batching for read mode 1 (firmware v0.8.1+ with batch read): code the
 * CPU runs from SID space, e.g. the SIDKick-pico SYS 54301 loader, reads
 * the same SID addresses every loop iteration. Once US_LOOP_REPEATS
 * identical iterations are seen, every following iteration is read with
 * one readmulti_USBSID() round trip. An iteration starts after its largest
 * backward address step (the jump back), the last batch then ends with
 * the loop's last read */
#define US_LOOP_HIST     192  /* SID read addresses remembered */
#define US_LOOP_REPEATS    3  /* Identical iterations before batching */
#define US_LOOP_MIN        8  /* Shortest iteration batched, in reads */
#define US_LOOP_MAX       63  /* Longest iteration, readmulti_USBSID() limit */
#define US_LOOP_DISTINCT   4  /* Different registers an iteration needs */
#define US_LOOP_GAP      256  /* CPU cycles between two loop reads, more: loop left */

/* Multiboard: boards listed in SidUSBSIDBoards open through one USBSIDmgr.
 * One board: VICE SID number = SID slot, as before multiboard support.
 * Two or more: VICE SID numbers map to (board, SID slot on that board) in
 * manager order, FMOpl slots left out */
#define US_SIDTYPE_FMOPL   4  /* USBSIDlogicalslot sid_type of an FMOpl slot */
#define US_ENUM_MAX        8  /* Attached boards kept in enumerate cache */
#define US_ENUM_MAX_AGE    (2 * TICK_PER_SECOND)  /* Cache age before UI queries enumerate again */
#define US_LIST_LEN      (USBSID_MAX_BOARDS * USBSID_SERIAL_LEN)  /* SidUSBSIDBoards copy */

static int rc = -1, sids_found = -1, no_sids = -1;
static int r_audiomode = -1, audiomode = -1;
static int r_readmode = -1, readmode = -1;
static int buffsize = -1, diffsize = -1;
static int r_buffsize = -1, r_diffsize = -1;
const int d_buffsize = 8192, d_diffsize = 64;
static uint8_t sid_registers[0x20 * US_MAXSID];
static int usid_chipno = -1;

static CLOCK usid_alarm_clk;
static alarm_t *usid_alarm = NULL;
static long raster_rate;
static long us_clockrate = 0;                      /* Last machine clock rate, applied again on open */

static log_t usbsid_log = LOG_DEFAULT;

/* Open boards */
static USBSIDmgr usbsid_mgr = NULL;
static int us_nboards = 0;                         /* Boards open in usbsid_mgr */
static USBSIDitf us_itf[USBSID_MAX_BOARDS];        /* Board handles, owned by usbsid_mgr */
static CLOCK us_board_clk[USBSID_MAX_BOARDS];      /* Per board cycle clock, was usid_main_clk */
static int us_map_board[US_MAXSID];                /* VICE chipno -> board */
static int us_map_slot[US_MAXSID];                 /* VICE chipno -> SID slot on its board */
static char us_open_list[US_LIST_LEN];             /* SidUSBSIDBoards of last open attempt */

/* Enumerate cache, empty serials of claimed boards filled from previous enumerate */
static USBSIDdevinfo us_enum[US_ENUM_MAX];
static int us_enum_n = -1;                         /* -1: never enumerated */
static tick_t us_enum_tick = 0;                    /* tick_now() of last enumerate */

/* SID count per board serial for board selector, kept across close.
 * Filled at open for opened boards and by a probe open for other boards.
 * numsids -1: probe failed, tried again only after its board left
 * enumerate list and came back */
typedef struct us_sidcount_s {
    char serial[USBSID_SERIAL_LEN];
    int numsids;
} us_sidcount_t;

static us_sidcount_t us_sidcount[US_ENUM_MAX];
static int us_sidcount_n = 0;

/* Read loop batching state, read mode 1 */
static int loop_ok = 0;                    /* Firmware has batch read (v0.8.1+) */
static uint8_t loop_hist[US_LOOP_HIST];    /* Last SID read addresses */
static int loop_hist_n = 0;
static uint8_t loop_addr[US_LOOP_MAX];     /* Addresses of one iteration */
static uint8_t loop_val[US_LOOP_MAX];      /* Values of the current batch */
static int loop_len = 0;                   /* 0: not batching */
static int loop_pos = 0;                   /* Next value in loop_val */
static int loop_have = 0;                  /* Values in loop_val */
static uint8_t loop_lead[US_LOOP_MAX];     /* Single reads up to the iteration start */
static int loop_lead_n = 0;
static int loop_lead_pos = 0;
static long loop_batches = 0;
static CLOCK loop_last_clk = 0;            /* maincpu_clk at the last SID read */
static int loop_board = 0;                 /* Board of reads in loop_hist */

/* pre declarations */
static void usbsid_alarm_handler(CLOCK offset, void *data);
static void us_loop_reset(const char *why);

/**
 * @brief: Enable read loop batching when the firmware supports batch read (v0.8.1+, read mode 1).
 */
static void us_loop_start(void)
{
    int fwver;

    if (usbsid_mgr == NULL || us_nboards < 1) {  /* Not open yet, us_device_open() starts it */
        return;
    }
    loop_board = 0;  /* us_loop_board() follows reads to other boards */
    fwver = getfirmwareversionint_USBSIDMgr(usbsid_mgr, loop_board);
    loop_ok = (fwver >= USBSID_FW_VERSION_BATCH_READ);
    loop_len = loop_pos = loop_have = loop_hist_n = 0;
    if (loop_ok) {
        log_message(usbsid_log, "Read loop batching enabled (batch read)");
    } else {
        log_message(usbsid_log, "Read loop batching off: firmware older than v0.8.1, no batch read (version %d)", fwver);
    }
}

/**
 * @brief: Follow read mode 1 reads to whichever board owns a SID.
 *
 * Read history and batches hold board local addresses of one board, a
 * read on another board starts over with that board's batch read support.
 *
 * @param board: board index of a read
 */
static void us_loop_board(int board)
{
    if (board == loop_board) {
        return;
    }
    us_loop_reset("read on another board");
    loop_board = board;
    loop_ok = (getfirmwareversionint_USBSIDMgr(usbsid_mgr, board) >= USBSID_FW_VERSION_BATCH_READ);
}

/**
 * @brief: SID count of a board open in usbsid_mgr.
 *
 * @param serial: board serial
 * @param numsids: destination, set only when board is open
 * @return: 1 board open in usbsid_mgr, 0 not open
 */
static int us_open_numsids(const char *serial, int *numsids)
{
    int b;

    for (b = 0; usbsid_mgr != NULL && b < us_nboards; b++) {
        USBSIDboardinfo info;

        if (getboardinfo_USBSIDMgr(usbsid_mgr, b, &info)
            && strcmp(info.serial, serial) == 0) {
            *numsids = info.numsids;
            return 1;
        }
    }
    return 0;
}

/**
 * @brief: Index of a serial in the SID count cache, -1 if absent.
 */
static int us_sidcount_find(const char *serial)
{
    int i;

    for (i = 0; i < us_sidcount_n; i++) {
        if (strcmp(us_sidcount[i].serial, serial) == 0) {
            return i;
        }
    }
    return -1;
}

/**
 * @brief: Store SID count of a serial, a full cache drops it.
 */
static void us_sidcount_set(const char *serial, int numsids)
{
    int i;

    if (serial[0] == '\0') {
        return;
    }
    i = us_sidcount_find(serial);
    if (i < 0) {
        if (us_sidcount_n >= US_ENUM_MAX) {
            return;
        }
        size_t n = strlen(serial);

        if (n >= sizeof(us_sidcount[0].serial)) {
            n = sizeof(us_sidcount[0].serial) - 1;
        }
        i = us_sidcount_n++;
        memcpy(us_sidcount[i].serial, serial, n);
        us_sidcount[i].serial[n] = '\0';
    }
    us_sidcount[i].numsids = numsids;
}

/**
 * @brief: Drop SID counts of serials missing from the enumerate cache.
 *
 * A board that leaves and comes back is probed again.
 */
static void us_sidcount_prune(void)
{
    int i, j, found;

    for (i = 0; i < us_sidcount_n; ) {
        for (found = 0, j = 0; j < us_enum_n; j++) {
            if (strcmp(us_enum[j].serial, us_sidcount[i].serial) == 0) {
                found = 1;
                break;
            }
        }
        if (found) {
            i++;
            continue;
        }
        us_sidcount_n--;
        if (i < us_sidcount_n) {
            us_sidcount[i] = us_sidcount[us_sidcount_n];
        }
    }
}

/**
 * @brief: Probe open of every enumerated board without a cached SID count.
 *
 * Boards claimed by usbsid_mgr are skipped, their count comes from
 * usbsid_mgr. A passive open (no mute, bus clear or clock query) reads
 * SID count, a failed probe is cached as -1 and not repeated.
 */
static void us_sidcount_probe(void)
{
    int i, n;

    for (i = 0; i < us_enum_n; i++) {
        const char *serial = us_enum[i].serial;
        USBSIDitf itf;

        if (serial[0] == '\0' || us_sidcount_find(serial) >= 0
            || us_open_numsids(serial, &n)) {
            continue;
        }
        n = -1;
        itf = create_USBSID();
        if (itf != NULL) {
            setpassive_USBSID(itf, true);
            settargetserial_USBSID(itf, serial);
            if (init_USBSID(itf, false, false) >= 0) {
                n = getnumsids_USBSID(itf);
                if (n <= 0) {
                    n = -1;
                }
            }
            close_USBSID(itf);
        }
        us_sidcount_set(serial, n);
        if (n > 0) {
            log_message(usbsid_log, "Board %s: %d SIDs (probed)", serial, n);
        } else {
            log_message(usbsid_log, "Board %s: SID count unknown (probe failed)", serial);
        }
    }
}

/**
 * @brief: Refresh enumerate cache and SID counts of unclaimed boards.
 *
 * UI queries (SDL menu redraws) call this often, a cache younger than
 * US_ENUM_MAX_AGE is kept unless force is set. Enumerate claims no board,
 * it also runs while boards are claimed. A claimed board can report an
 * empty serial (Windows WinUSB allows one open handle), its serial is
 * taken from a previous entry with same bus and port path.
 *
 * @param force: 1 enumerates regardless of cache age and skips probing (device open)
 */
static void us_enum_refresh(int force)
{
    USBSIDdevinfo prev[US_ENUM_MAX];
    int n, i, j, nprev;

    if (force || us_enum_n < 0 || tick_now_delta(us_enum_tick) >= US_ENUM_MAX_AGE) {
        nprev = (us_enum_n > 0) ? us_enum_n : 0;
        memcpy(prev, us_enum, sizeof(prev));
        n = enumerate_USBSID(us_enum, US_ENUM_MAX);
        if (n < 0) {
            n = 0;
        }
        if (n > US_ENUM_MAX) {
            log_warning(usbsid_log, "%d boards attached, only first %d listed", n, US_ENUM_MAX);
            n = US_ENUM_MAX;
        }
        for (i = 0; usbsid_mgr != NULL && i < n; i++) {
            if (us_enum[i].serial[0] != '\0') {
                continue;
            }
            for (j = 0; j < nprev; j++) {
                if (prev[j].bus == us_enum[i].bus
                    && prev[j].port_path_len == us_enum[i].port_path_len
                    && memcmp(prev[j].port_path, us_enum[i].port_path, prev[j].port_path_len) == 0) {
                    memcpy(us_enum[i].serial, prev[j].serial, sizeof(us_enum[i].serial));
                    break;
                }
            }
        }
        us_enum_n = n;
        us_enum_tick = tick_now();
        us_sidcount_prune();
    }
    if (!force) {  /* Device open probes nothing, boards about to be opened */
        us_sidcount_probe();
    }
}

/**
 * @brief: Current SidUSBSIDBoards value, "" if unset or not registered.
 */
static const char *us_boards_resource(void)
{
    const char *boards = NULL;

    if (resources_get_string("SidUSBSIDBoards", &boards) < 0 || boards == NULL) {
        return "";
    }
    return boards;
}

/**
 * @brief: Split a SidUSBSIDBoards copy into serials, in place.
 *
 * Spaces around a serial are cut, empty and repeated entries skipped,
 * at most USBSID_MAX_BOARDS serials are kept.
 *
 * @param list: writable copy of a comma separated serial list
 * @param serials: destination, USBSID_MAX_BOARDS entries
 * @return: number of serials
 */
static int us_parse_boards(char *list, const char **serials)
{
    int n = 0, i, dup;
    char *p = list;

    while (p != NULL && *p != '\0') {
        char *s = p;
        char *e = strchr(p, ',');

        if (e != NULL) {
            *e = '\0';
            p = e + 1;
        } else {
            p = NULL;
        }
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        e = s + strlen(s);
        while (e > s && (e[-1] == ' ' || e[-1] == '\t')) {
            *--e = '\0';
        }
        if (*s == '\0') {
            continue;
        }
        for (dup = 0, i = 0; i < n; i++) {
            if (strcmp(serials[i], s) == 0) {
                dup = 1;
            }
        }
        if (dup) {
            log_warning(usbsid_log, "Board serial %s listed twice, second entry skipped", s);
            continue;
        }
        if (n == USBSID_MAX_BOARDS) {
            log_warning(usbsid_log, "More than %d boards listed, %s and later skipped", USBSID_MAX_BOARDS, s);
            break;
        }
        serials[n++] = s;
    }
    return n;
}

void us_device_reset(bool us_reset)
{
    int b;

    if (sids_found > 0) {
        raster_rate = getrasterrate_USBSID(us_itf[0]);
        for (b = 0; b < us_nboards; b++) {
            us_board_clk[b] = maincpu_clk;
        }
        usid_alarm_clk = raster_rate;
        alarm_set(usid_alarm, (maincpu_clk + raster_rate));
        us_loop_reset("reset");
        if (us_reset) {
            if (readmode != US_READMODE_EXACT) {
                resetringbufferall_USBSIDMgr(usbsid_mgr);
            }
            resetallregistersall_USBSIDMgr(usbsid_mgr);
            for (b = 0; b < us_nboards; b++) {
                reset_USBSID(us_itf[b]);
            }
            log_message(usbsid_log, "Reset sent");
        }
        no_sids = -1;
        log_message(usbsid_log, "Clocks reset");
    }
    return;
}

int us_device_open(void)
{
    char list[US_LIST_LEN];
    const char *serials[USBSID_MAX_BOARDS];
    int nserials, b, i, total;
    bool threaded;

    usbsid_log = log_open("USBSID");

    if (!sids_found) {
        /* Last open failed, try again only with another board list */
        if (!us_device_list_changed()) {
            return -1;
        }
        sids_found = -1;
    }

    if (sids_found > 0) {
        return sids_found;
    }

    sids_found = 0;

    log_debug(usbsid_log, "Detecting boards");

    if (usbsid_mgr == NULL) {
        /* Gather settings from resources */
        resources_get_int("SidUSBSIDReadMode", &r_readmode);
        resources_get_int("SidUSBSIDAudioMode", &r_audiomode);
        resources_get_int("SidUSBSIDDiffSize", &r_diffsize);
        resources_get_int("SidUSBSIDBufferSize", &r_buffsize);
        /* Apply settings to local variables */
        readmode = r_readmode;
        audiomode = r_audiomode;
        diffsize = r_diffsize;
        buffsize = r_buffsize;

        /* Board list, empty: first attached board only */
        strncpy(us_open_list, us_boards_resource(), sizeof(us_open_list) - 1);
        us_open_list[sizeof(us_open_list) - 1] = '\0';
        us_enum_refresh(1);  /* No board claimed yet, always fresh */
        memcpy(list, us_open_list, sizeof(list));
        nserials = us_parse_boards(list, serials);
        if (nserials == 0) {
            serials[0] = (us_enum_n > 0) ? us_enum[0].serial : "";  /* "": first board by bus/port */
            nserials = 1;
        }

        usbsid_mgr = create_USBSIDMgr();
        if (usbsid_mgr == NULL) {
            log_error(usbsid_log, "Could not create board manager");
            rc = -1;
            return rc;
        }

        /* NOTICE: Digitunes only play with threaded cycles */
        threaded = (readmode != US_READMODE_EXACT);  /* read mode: threading and cycles disabled */
        rc = openall_USBSIDMgr(usbsid_mgr, serials, (size_t)nserials, threaded, threaded) ? 0 : -1;
        if (rc >= 0) {
            if (threaded) {
                log_message(usbsid_log, "Starting in normal mode");
            } else {
                log_message(usbsid_log, "Starting in read mode");
            }
        }
        if (rc < 0) {
            close_USBSIDMgr(usbsid_mgr);
            usbsid_mgr = NULL;
            return rc;
        }

        us_nboards = boardcount_USBSIDMgr(usbsid_mgr);
        if (us_nboards > USBSID_MAX_BOARDS) {
            us_nboards = USBSID_MAX_BOARDS;
        }
        if (us_nboards < nserials) {
            log_warning(usbsid_log, "%d of %d listed boards opened, check SidUSBSIDBoards", us_nboards, nserials);
        }
        for (b = 0; b < us_nboards; b++) {
            us_itf[b] = board_USBSIDMgr(usbsid_mgr, b);
            /* Update diff and buff size if needed, manager opened with default sizes */
            if (diffsize >= 16) {
                setdiffsize_USBSID(us_itf[b], diffsize);
            }
            if (buffsize >= 256) {
                setbuffsize_USBSID(us_itf[b], buffsize);
                if (readmode != US_READMODE_EXACT && buffsize != d_buffsize) {
                    restartringbuffer_USBSID(us_itf[b]);
                }
            }
        }
        if (us_clockrate > 0) {  /* Reopen: machine parameters arrived before */
            setclockrateall_USBSIDMgr(usbsid_mgr, us_clockrate, true);
        }
        if (readmode == US_READMODE_EXACT) {
            us_loop_start();
        }
    }

    log_message(usbsid_log, "Set audio mode to %s", (audiomode == 1 ? "Stereo" : "Mono"));
    for (b = 0; b < us_nboards; b++) {
        setstereo_USBSID(us_itf[b], (audiomode == 1 ? audiomode : 0));
    }

    usid_alarm = alarm_new(maincpu_alarm_context, "usbsid", usbsid_alarm_handler, NULL);

    /* VICE chipno -> (board, slot), capped at US_MAXSID */
    sids_found = 0;
    if (us_nboards == 1) {
        USBSIDboardinfo info;

        /* One board: identity map, count = board SID count (old getnumsids_USBSID value) */
        total = getboardinfo_USBSIDMgr(usbsid_mgr, 0, &info) ? info.numsids : 0;
        if (total > US_MAXSID) {
            log_warning(usbsid_log, "%d SIDs on board, only first %d used", total, US_MAXSID);
            total = US_MAXSID;
        }
        for (i = 0; i < total; i++) {
            us_map_board[i] = 0;
            us_map_slot[i] = i;
            sids_found++;
        }
    } else {
        int unused = 0;

        total = totalsids_USBSIDMgr(usbsid_mgr);
        for (i = 0; i < total; i++) {
            USBSIDlogicalslot slot;

            if (!getlogicalslot_USBSIDMgr(usbsid_mgr, i, &slot)
                || slot.board_index < 0 || slot.board_index >= us_nboards
                || slot.local_slot < 0 || slot.local_slot > 7) {
                break;
            }
            if (slot.sid_type == US_SIDTYPE_FMOPL) {
                log_message(usbsid_log, "Board %d SID slot %d is FMOpl, skipped", slot.board_index + 1, slot.local_slot);
                continue;
            }
            if (sids_found >= US_MAXSID) {
                unused++;
                continue;
            }
            us_map_board[sids_found] = slot.board_index;
            us_map_slot[sids_found] = slot.local_slot;
            sids_found++;
        }
        if (unused > 0) {
            log_warning(usbsid_log, "%d SIDs on open boards, only first %d used", sids_found + unused, US_MAXSID);
        }
    }
    for (b = 0; b < us_nboards; b++) {
        USBSIDboardinfo info;

        if (getboardinfo_USBSIDMgr(usbsid_mgr, b, &info)) {
            log_message(usbsid_log, "Board %d serial %s: %d SIDs", b + 1,
                (info.serial[0] != '\0') ? info.serial : "unknown", info.numsids);
            us_sidcount_set(info.serial, info.numsids);  /* Board selector count after close */
        }
    }
    log_message(usbsid_log, "%d SIDs available", sids_found);
    no_sids = 0;
    log_message(usbsid_log, "Alarm set, reset sids");
    us_device_reset(false);  /* No reset on init! */
    log_message(usbsid_log, "Opened");

    return rc;
}

int us_device_close(void)
{
    log_message(usbsid_log, "Start device closing");
    loop_ok = 0;
    loop_len = loop_pos = loop_have = loop_hist_n = 0;
    loop_board = 0;
    if (usbsid_mgr != NULL) {
        int b;

        /* SID reset on every board, not only on board 1 */
        if (readmode != US_READMODE_EXACT) {
            resetringbufferall_USBSIDMgr(usbsid_mgr);
        }
        resetallregistersall_USBSIDMgr(usbsid_mgr);
        for (b = 0; b < us_nboards; b++) {
            if (us_itf[b] != NULL) {
                reset_USBSID(us_itf[b]);
            }
        }
        muteall_USBSIDMgr(usbsid_mgr);
        closeall_USBSIDMgr(usbsid_mgr);
        close_USBSIDMgr(usbsid_mgr);
        usbsid_mgr = NULL;
    }

    /* Clean up vars, board handles died with manager */
    us_nboards = 0;
    memset(us_itf, 0, sizeof(us_itf));
    alarm_destroy(usid_alarm);
    usid_alarm = 0;
    sids_found = -1;
    no_sids = -1;
    rc = -1;
    log_message(usbsid_log, "Closed");
    return 0;
}

/**
 * @brief: Stop batching and forget the read history.
 *
 * @param why: reason for the log, NULL for no log line
 */
static void us_loop_reset(const char *why)
{
    if (loop_len > 0 && why != NULL) {
        log_message(usbsid_log, "Read loop batching ended (%s) after %ld batches%s",
            why, loop_batches,
            (loop_pos < loop_have) ? ", prefetched reads left unused" : "");
    }
    loop_len = loop_pos = loop_have = 0;
    loop_lead_n = loop_lead_pos = 0;
    loop_hist_n = 0;
    loop_batches = 0;
}

/**
 * @brief: Remember a single read and start batching on a repeated iteration.
 *
 * @param addr: SID address read, chip offset included
 */
static void us_loop_record(uint8_t addr)
{
    int len, i;

    if (!loop_ok) {
        return;
    }
    if (loop_hist_n == US_LOOP_HIST) {
        memmove(loop_hist, loop_hist + (US_LOOP_HIST / 2), US_LOOP_HIST / 2);
        loop_hist_n = US_LOOP_HIST / 2;
    }
    loop_hist[loop_hist_n++] = addr;

    /* Shortest len whose last US_LOOP_REPEATS iterations are identical */
    for (len = US_LOOP_MIN; len <= US_LOOP_MAX && (US_LOOP_REPEATS * len) <= loop_hist_n; len++) {
        const uint8_t *last = &loop_hist[loop_hist_n - len];
        int distinct = 0, start = 0, drop = 0, r;
        uint8_t seen[0x80];

        for (r = 1; r < US_LOOP_REPEATS; r++) {
            if (memcmp(last - (r * len), last, (size_t)len) != 0) {
                break;
            }
        }
        if (r < US_LOOP_REPEATS) {
            continue;
        }
        memset(seen, 0, sizeof(seen));
        for (i = 0; i < len; i++) {
            int d = (int)last[(i + len - 1) % len] - (int)last[i];
            if (!seen[last[i] & 0x7F]) {
                seen[last[i] & 0x7F] = 1;
                distinct++;
            }
            if (d > drop) {  /* Largest backward step: the jump back */
                drop = d;
                start = i;
            }
        }
        if (distinct < US_LOOP_DISTINCT || drop == 0) {
            continue;
        }
        /* The next reads repeat last[0..], single reads until last[start] */
        for (i = 0; i < len; i++) {
            loop_addr[i] = last[(start + i) % len];
        }
        memcpy(loop_lead, last, (size_t)start);
        loop_lead_n = start;
        loop_lead_pos = 0;
        loop_len = len;
        loop_pos = loop_have = 0;
        loop_batches = 0;
        log_message(usbsid_log, "Read loop of %d SID reads detected, batching each iteration", len);
        return;
    }
}

/**
 * @brief: Read mode 1 read, batched while a read loop runs.
 *
 * @param usbsid: handle of board owning this SID
 * @param addr: board local SID address, slot offset included
 * @return: value read
 */
static uint8_t us_exact_read(USBSIDitf usbsid, uint8_t addr)
{
    uint8_t v;
    int gap = ((maincpu_clk - loop_last_clk) > US_LOOP_GAP);

    loop_last_clk = maincpu_clk;
    if (gap) {
        us_loop_reset((loop_len > 0) ? "loop left" : NULL);
    }
    if (loop_len > 0 && loop_lead_pos < loop_lead_n) {  /* Up to the iteration start */
        if (addr == loop_lead[loop_lead_pos]) {
            loop_lead_pos++;
            return read_USBSID(usbsid, addr);
        }
        us_loop_reset("loop left");
    }
    if (loop_len > 0) {
        if (loop_pos < loop_have) {
            if (addr == loop_addr[loop_pos]) {
                return loop_val[loop_pos++];
            }
            us_loop_reset("read off the loop inside an iteration");
        } else if (addr == loop_addr[0]) {
            if (readmulti_USBSID(usbsid, loop_addr, loop_val, loop_len) == loop_len) {
                loop_have = loop_len;
                loop_pos = 1;
                loop_batches++;
                return loop_val[0];
            }
            us_loop_reset("batch read failed");
        } else {
            us_loop_reset("loop left");
        }
    }
    v = read_USBSID(usbsid, addr);
    us_loop_record(addr);
    return v;
}

int us_device_read(uint16_t addr, int chipno)
{
    /* chipno past mapped SIDs is dropped, never lands on board 0 */
    if (chipno >= 0 && chipno < sids_found && chipno < US_MAXSID
        && us_itf[us_map_board[chipno]] != NULL) {
        uint8_t reg = (addr & 0x1F);
        int board = us_map_board[chipno];
        uint8_t baddr = (uint8_t)(reg + (us_map_slot[chipno] * 0x20));  /* Board local */
        addr = (reg + (chipno * 0x20));  /* sid_registers[] index */
        if (readmode == US_READMODE_EXACT) {
            us_loop_board(board);
            sid_registers[addr] = us_exact_read(us_itf[board], baddr);
        }
        usid_chipno = chipno;
        return sid_registers[addr];
    }
    usid_chipno = -1;
    return 0x0;
}

CLOCK us_delay(int board)
{   /* ISSUE: This should return an unsigned 64 bit integer but that makes vice stall indefinately on negative integers */
    CLOCK *usid_main_clk = &us_board_clk[board];  /* Cycles count per board */

    if (maincpu_clk < *usid_main_clk) {  /* Sync reset */
        *usid_main_clk = maincpu_clk;
        return 0;
    }
    /* USBSID-Pico has a 1 cycle overhead, so without
     * substracting 1 cycle this can cause a clicking
     * noise in cycle exact tunes or create audible
     * skips in digitunes like Sky Buster */
    CLOCK cycles = (maincpu_clk - *usid_main_clk);
    cycles = ((cycles > 1) ? (cycles - 1) : cycles);
    while (cycles > 0xffff) {
        cycles -= 0xffff;
    }
    *usid_main_clk = maincpu_clk;
    return cycles;
}

void us_device_store(uint16_t addr, uint8_t val, int chipno) /* max chipno = 1 */
{
    /* remove 0x20 address limitation, chipno past mapped SIDs is dropped */
    if (chipno >= 0 && chipno < sids_found && chipno < US_MAXSID
        && us_itf[us_map_board[chipno]] != NULL) {
        int board = us_map_board[chipno];
        uint8_t baddr = (uint8_t)((addr & 0x1F) + (us_map_slot[chipno] * 0x20));  /* Board local */
        addr = ((addr & 0x1F) + (chipno * 0x20));  /* sid_registers[] index */
        if (readmode == US_READMODE_EXACT) {
            us_loop_reset((loop_pos < loop_have) ? "SID write inside an iteration" : NULL);
            write_USBSID(us_itf[board], baddr, val);
        } else {
            CLOCK cycles = us_delay(board);
            writeringcycled_USBSID(us_itf[board], baddr, val, (uint16_t)cycles);
        }
        usid_chipno = chipno;
        sid_registers[addr] = val;
        return;
    }
    usid_chipno = -1;
    return;
}

void us_set_machine_parameter(long cycles_per_sec)
{
    us_clockrate = cycles_per_sec;  /* Kept for next open */
    if (usbsid_mgr == NULL || us_nboards < 1) {
        return;
    }
    setclockrateall_USBSIDMgr(usbsid_mgr, cycles_per_sec, true);
    raster_rate = getrasterrate_USBSID(us_itf[0]);  /* Same clock on every board */
    log_message(usbsid_log, "Clockspeed set to: %ld and rasterrate set to: %ld", cycles_per_sec, raster_rate);
    return;
}

unsigned int us_device_available(void)
{   /* Silent getter, us_device_open() logs SID count once */
    return sids_found;
}

void us_set_readmode(int val)
{
    int b;

    resources_get_int("SidUSBSIDReadMode", &r_readmode);
    if (readmode != val) {
        log_message(usbsid_log, "Set read mode from %d to %d (resource: %d)", readmode, val, r_readmode);
        readmode = val;
        if (val == US_READMODE_EXACT) {
            for (b = 0; b < us_nboards; b++) {
                disablethread_USBSID(us_itf[b]);
            }
            us_loop_start();
        } else {
            loop_ok = 0;
            us_loop_reset(NULL);
            for (b = 0; b < us_nboards; b++) {
                enablethread_USBSID(us_itf[b]);
            }
        }
    }
    return;
}

void us_set_audiomode(int val)
{   /* Gets set by x64sc from SID settings and by VSID at SID file change */
    resources_get_int("SidUSBSIDAudioMode", &r_audiomode);
    log_message(usbsid_log, "Audio mode is '%s' (resource:%d val:%d)", (r_audiomode == 1 ? "Stereo" : "Mono"), r_audiomode, val);
    audiomode = r_audiomode;

    if (usbsid_mgr != NULL) {
        setstereoall_USBSIDMgr(usbsid_mgr, audiomode);
    }
}

void us_restart_ringbuffer(void)
{   /* Restarts the ringbuffer with a new value */
    int b;

    if (buffsize != d_buffsize) {
        log_message(usbsid_log, "Restarting ringbuffer with buffer size:%d & diff size:%d", buffsize, diffsize);
        for (b = 0; b < us_nboards; b++) {
            restartringbuffer_USBSID(us_itf[b]);
        }
    }
}

void us_set_buffsize(int val)
{   /* Set the ringbuffer size */
    int b;

    resources_get_int("SidUSBSIDBufferSize", &r_buffsize);
    buffsize = r_buffsize;
    if (r_buffsize != d_buffsize) {
        log_message(usbsid_log, "Setting ringbuffer size to: %d (val:%d default:%d)", buffsize, val, d_buffsize);
        for (b = 0; b < us_nboards; b++) {
            setbuffsize_USBSID(us_itf[b], buffsize);
        }
        us_restart_ringbuffer();
    }
}

void us_set_diffsize(int val)
{   /* Set the ringbuffer head to tail difference size */
    int b;

    resources_get_int("SidUSBSIDDiffSize", &r_diffsize);
    diffsize = r_diffsize;
    if (r_diffsize != d_diffsize) {
        log_message(usbsid_log, "Setting ringbuffer diff size to: %d  (val:%d default:%d)", diffsize, val, d_diffsize);
        for (b = 0; b < us_nboards; b++) {
            setdiffsize_USBSID(us_itf[b], diffsize);
        }
    }

}

static void usbsid_alarm_handler(CLOCK offset, void *data)
{
    int b;
    CLOCK next = 0;

    /* Single board rule per board: flush a board without writes for a
     * raster period, next alarm at earliest board clock + raster_rate */
    for (b = 0; b < us_nboards; b++) {
        CLOCK cycles = (usid_alarm_clk + offset) - us_board_clk[b];

        if (cycles >= raster_rate) {
            setflush_USBSID(us_itf[b]);
            us_board_clk[b] = maincpu_clk - offset;
        }
        if (b == 0 || us_board_clk[b] < next) {
            next = us_board_clk[b];
        }
    }
    if (us_nboards < 1) {
        next = maincpu_clk - offset;
    }
    usid_alarm_clk = next + raster_rate;
    alarm_set(usid_alarm, usid_alarm_clk);
    return;
}

/* ---------------------------------------------------------------------*/

void us_device_state_read(int chipno, struct sid_us_snapshot_state_s *sid_state)
{
    int b = 0;

    if (chipno >= 0 && chipno < sids_found && chipno < US_MAXSID) {
        b = us_map_board[chipno];
    }
    sid_state->usid_main_clk = us_board_clk[b];  /* Clock of board owning chipno */
    sid_state->usid_alarm_clk = usid_alarm_clk;
    sid_state->lastaccess_chipno = usid_chipno;
}

void us_device_state_write(int chipno, struct sid_us_snapshot_state_s *sid_state)
{
    int b;

    for (b = 0; b < USBSID_MAX_BOARDS; b++) {  /* Snapshot holds one clock */
        us_board_clk[b] = sid_state->usid_main_clk;
    }
    usid_alarm_clk = sid_state->usid_alarm_clk;
    usid_chipno = sid_state->lastaccess_chipno;
}

/* ---------------------------------------------------------------------*/

int us_board_count(void)
{
    us_enum_refresh(0);  /* Enumerates only when cache is old, probes new boards */
    return (us_enum_n > 0) ? us_enum_n : 0;
}

int us_board_info(int idx, char *serial, size_t len, int *numsids)
{
    int i;

    if (us_enum_n < 0) {
        us_enum_refresh(0);
    }
    if (idx < 0 || idx >= us_enum_n) {
        return -1;
    }
    if (serial != NULL && len > 0) {
        strncpy(serial, us_enum[idx].serial, len - 1);
        serial[len - 1] = '\0';
    }
    if (numsids != NULL && !us_open_numsids(us_enum[idx].serial, numsids)) {
        /* Not open: cached count, -1 if unknown */
        i = us_sidcount_find(us_enum[idx].serial);
        *numsids = (i >= 0) ? us_sidcount[i].numsids : -1;
    }
    return 0;
}

int us_device_list_changed(void)
{
    return strncmp(us_boards_resource(), us_open_list, sizeof(us_open_list) - 1) != 0;
}

#endif /* HAVE_USBSID */
