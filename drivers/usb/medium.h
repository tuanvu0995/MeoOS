/* The medium of a USB disk with removable media (a card reader): what the answer to TEST UNIT READY means and
 * what the periodic look (usb_msc_service() in usb_msc.c) does about it. Written from the SCSI Primary Commands
 * standard (SPC-4, sense keys and additional sense codes). Pure, so it is tested on the development computer
 * (tests/host/usb_medium_test.c). */
#pragma once
#include <stdbool.h>

#define SENSE_NOT_READY      0x2
#define SENSE_UNIT_ATTENTION 0x6
#define ASC_NO_MEDIUM        0x3a       /* MEDIUM NOT PRESENT */

enum medium {
    MEDIUM_READY,       /* a medium is in and answers */
    MEDIUM_NONE,        /* the slot is empty */
    MEDIUM_WAIT,        /* not ready for another reason: ask again later */
    MEDIUM_CHANGED,     /* unit attention: perhaps another medium */
    MEDIUM_ERROR,       /* no usable answer */
};

/* status: of the command (0 good, 1 check condition, -1 transport error); key, asc: from REQUEST SENSE after a
 * check condition, key -1 if that failed too */
static inline enum medium medium_of(int status, int key, int asc)
{
    if (!status) return MEDIUM_READY;
    if (status > 0 && key == SENSE_UNIT_ATTENTION) return MEDIUM_CHANGED;
    if (status > 0 && key == SENSE_NOT_READY) return asc == ASC_NO_MEDIUM ? MEDIUM_NONE : MEDIUM_WAIT;
    return MEDIUM_ERROR;
}

enum medium_action { MEDIUM_KEEP, MEDIUM_DROP, MEDIUM_TAKE };

/* listed: a medium is a disk now; retired: a command on it saw that it can no longer be trusted. A listed disk
 * is dropped only on proof that its medium is gone or may be another; a passing error keeps it. */
static inline enum medium_action medium_poll(bool listed, bool retired, enum medium now)
{
    if (!listed) return now == MEDIUM_READY ? MEDIUM_TAKE : MEDIUM_KEEP;
    if (retired || now == MEDIUM_NONE || now == MEDIUM_CHANGED) return MEDIUM_DROP;
    return MEDIUM_KEEP;
}
