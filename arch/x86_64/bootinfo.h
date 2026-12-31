/* What the boot loader hands to the kernel on x86-64. The UEFI entry (efi.c) fills one from the firmware; for
 * a Multiboot loader boot.c builds the same structure from the Multiboot information, so the kernel has one
 * way in. start.S passes its physical address in rdi and BOOT_INFO_MAGIC in rsi. The kernel copies it before
 * any allocator runs (the memory it sits in is ordinary usable RAM afterwards). */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "bootfb.h"
#include "ramrange.h"        /* struct boot_mem and its types */
#include "ab.h"

#define BOOT_INFO_MAGIC 0x6333626f6f743031ull   /* "c3boot01" */
#define BOOT_INFO_VERSION 3             /* raised with every change of struct boot_info */
#define BOOT_MEM_MAX    256
#define BOOT_MIRRORS    2


/* How the firmware reached that disk (bootpath.h) */
#define BOOT_BUS_UNKNOWN  0             /* USB, something else, or not said: USB is waited for first */
#define BOOT_BUS_INTERNAL 1             /* SATA or NVMe */

struct boot_info {
    uint64_t magic;
    uint32_t version, size;             /* BOOT_INFO_VERSION and sizeof(struct boot_info) */
    uint32_t checksum;                  /* boot_info_sum() of the structure where the kernel finds it */
    uint64_t rsdp;                      /* physical address of the ACPI RSDP, 0 if the loader did not find it */
    bool     have_fb;                   /* the firmware left a framebuffer on screen (GOP) */
    struct boot_fb fb;
    uint32_t nmirror;                   /* other outputs the firmware drives: the boot log is shown on them too */
    struct boot_fb mirror[BOOT_MIRRORS];
    bool     have_boot_disk;            /* the image came from a GPT disk: */
    uint8_t  disk_guid[16];             /*   the disk's GUID from its GPT header (bytes as on disk) */
    uint8_t  esp_guid[16];              /*   the unique GUID of the partition the image was read from (the ESP) */
    uint8_t  boot_bus;                  /*   BOOT_BUS_*; in what was padding: an older loader leaves it 0 */
    uint32_t kexec_count;               /* kernels started without the firmware since it ran: 0 for the first */
    uint64_t bootlog_phys;              /* BOOTLOG_SIZE bytes holding this boot's log so far, or 0 */
    uint32_t nmem;
    struct boot_mem mem[BOOT_MEM_MAX];  /* from the loader: sorted by base, adjacent ranges of one type merged */
};

/* FNV-1a over every byte but the checksum's own */
static inline uint32_t boot_info_sum(const struct boot_info *bi)
{
    const uint8_t *p = (const uint8_t *)bi;
    size_t skip = offsetof(struct boot_info, checksum);
    uint32_t h = 0x811c9dc5u;
    for (size_t i = 0; i < sizeof(*bi); i++)
        if (i - skip >= sizeof(bi->checksum)) h = (h ^ p[i]) * 0x01000193u;
    return h;
}

/* The last thing a loader does to the structure: nothing may change it afterwards */
static inline void boot_info_seal(struct boot_info *bi)
{
    bi->magic = BOOT_INFO_MAGIC;
    bi->version = BOOT_INFO_VERSION;
    bi->size = sizeof(*bi);
    bi->checksum = boot_info_sum(bi);
}

/* Is this a whole structure of this kernel's version? */
static inline bool boot_info_ok(const struct boot_info *bi)
{
    return bi->magic == BOOT_INFO_MAGIC && bi->version == BOOT_INFO_VERSION && bi->size == sizeof(*bi) &&
           bi->checksum == boot_info_sum(bi);
}

extern struct boot_info boot_info;      /* the kernel's copy (boot.c) */
/* What the loader of an installed disk said about the slot it started (ab.h); all zero otherwise. Not part of
 * struct boot_info: the UEFI stage of the started image writes it into the kernel it copies, so a kernel started
 * by kexec, which was not loaded from a slot, has none. */
extern struct ab_handoff x86_ab_handoff;
/* The GPT disk GUID (16 bytes as stored on disk) of the disk the image was started from, or NULL when the
 * loader did not say (Multiboot, network boot): the root filesystem is then looked for as in development. */
const uint8_t *boot_disk_guid(void);
void boot_report(void);
/* boot_info as the loader handed it over, before the kernel reserved parts of its memory map */
const struct boot_info *x86_boot_info_as_handed_over(void);
/* The screen of a UEFI boot (soc/qemu-pc/bootcon.c): start writing the kernel log on it, or take it back */
void bootcon_start(void);
void bootcon_take(void);                 /* print what a UEFI loader handed over */
