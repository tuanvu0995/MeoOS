/* Which system slot a stage loader starts: tries, rollback and fallback (docs/system/updates.md). One decision for every
 * loader: soc/qemu-virt/boot/loader.c (ARM64) and the UEFI stage (arch/x86_64/efi.c). The loader supplies the
 * disk (struct ab_io) and how a slot is loaded. No global variable and no kernel service here: the UEFI stage runs
 * position independent. */
#pragma once
#include "ab.h"

enum ab_boot_event {                    /* for the loader's log, in the order they can happen */
    AB_BOOT_REBUILD,                    /* no valid boot state: it is rebuilt from the slots */
    AB_BOOT_STATE,                      /* the state as it was read */
    AB_BOOT_TRY,                        /* a pending slot gets a try: st->tries are left after it */
    AB_BOOT_NEVER_CONFIRMED,            /* the pending slot has no try left */
    AB_BOOT_TRIAL_REJECTED,             /* the pending slot does not verify */
    AB_BOOT_FALLBACK,                   /* the active slot does not verify: 'slot' is booted instead */
    AB_BOOT_SAVE_FAILED,                /* the boot state could not be saved */
};

/* AB_LOAD_REJECTED: what is in the slot is not a system this loader takes. AB_LOAD_UNAVAILABLE: that could not be
 * told now (a read error, no memory): the slot is not booted this time and nothing is recorded against it. */
enum ab_load { AB_LOAD_UNAVAILABLE = -1, AB_LOAD_REJECTED = 0, AB_LOAD_OK = 1 };

struct ab_boot_ops {
    /* Verify the slot and put its payload where it is started from; h: its header. */
    enum ab_load (*load)(void *ctx, int slot, struct ab_image *h);
    bool (*check)(void *ctx, int slot, struct ab_image *h);     /* the same without loading it */
    void (*erase)(void *ctx, int slot);                         /* erase the header of a slot that is given up */
    void (*event)(void *ctx, enum ab_boot_event e, int slot, const struct ab_state *st);
    void *ctx;
};

struct ab_boot {                        /* what was chosen */
    uint8_t slot;
    bool    trial;                      /* it is on trial and must be confirmed */
    uint8_t result, failed;             /* AB_RES_* of this boot, and the slot it is about (or AB_NONE) */
    struct ab_image image;              /* the header of the loaded slot */
    bool    unsaved;                    /* the boot state could not be saved at least once */
};

enum { AB_BOOT_OK = 0, AB_BOOT_NO_STATE = -1, AB_BOOT_NO_SLOT = -2 };

/* Choose, load and record. A trial is started only if its try could be saved: a system that hangs would else be
 * tried for ever. A slot is fallen back to only if the state calls it good. AB_BOOT_NO_STATE: the state is unreadable and no slot verifies; AB_BOOT_NO_SLOT: no
 * slot can be booted. Nothing is loaded then. */
int ab_boot_select(const struct ab_io *io, const struct ab_boot_ops *ops, struct ab_boot *out);
