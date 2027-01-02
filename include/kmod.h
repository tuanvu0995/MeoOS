/* A loadable driver module: the file that tools/kmod.py makes and kernel/module.c loads (docs/drivers/driver-modules.md).
 *
 *   header | text | rodata | data | imports | relocations | signature (64 bytes)
 *
 * In memory: text at 0, rodata and data each on the next page, .bss behind data on the next 64 bytes. Offsets in
 * relocations are offsets in that image. The signature is Ed25519 by a vendor key (kernel/pkg_keys.c), or by a
 * signer of the repository the module was installed from, over KMOD_SIGN_PURPOSE, a zero byte and the SHA-256 of everything before it. All integers are little endian. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver.h"

#define KMOD_MAGIC          "MEOKMOD1"
#define KMOD_FORMAT         2               /* 1 (0.1.4): without the list of devices */
#define KMOD_SIGN_PURPOSE   "meoos-driver-module"
#define KMOD_SIG_LEN        64
#define KMOD_PAGE           4096u
#define KMOD_BSS_ALIGN      64u
#define KMOD_MAX_FILE       (1024u * 1024)
#define KMOD_MAX_IMAGE      (512u * 1024)
#define KMOD_NAME_MAX       32              /* including the NUL */
#define KMOD_IMPORT_MAX     48              /* including the NUL */

struct kmod_header {
    char     magic[8];
    uint32_t format, header_size;
    uint32_t arch;                          /* pkg_native_arch() */
    uint32_t flags;                         /* 0 */
    uint32_t text, rodata, data, bss;       /* bytes */
    uint32_t driver;                        /* offset of its struct driver, in rodata */
    uint32_t imports, relocs;               /* how many */
    uint32_t version;                       /* as C3OS_SYSVER; an installed one is used only if it is newer than the image's */
    uint8_t  interface[32];                 /* of the kernel it was built for */
    char     name[KMOD_NAME_MAX];           /* a-z, 0-9 and _ */
    uint32_t devices, ndevices;             /* offset of its struct driver_device[], in rodata, and how many */
};
_Static_assert(sizeof(struct kmod_header) == 128, "module header");

struct kmod_import { char name[KMOD_IMPORT_MAX]; };

enum { KMOD_ABS64 = 1, KMOD_ABS32S = 2, KMOD_PC32 = 3 };
#define KMOD_SELF 0xffffu                   /* import: the module itself */

struct kmod_reloc {
    uint32_t offset;                        /* where in the image */
    uint16_t type;
    uint16_t import;                        /* index of the function, or KMOD_SELF */
    int64_t  addend;                        /* with KMOD_SELF: from the start of the image */
};
_Static_assert(sizeof(struct kmod_reloc) == 16, "module relocation");

struct kmod {                               /* a checked file; points into it */
    struct kmod_header h;
    const uint8_t *text, *rodata, *data, *imports, *relocs;
    uint32_t rodata_at, data_at, bss_at, size;      /* in the image; size in whole pages */
    const uint8_t *devices;                         /* the list, checked; not aligned */
    uint32_t kind, order;                           /* of its struct driver */
    bool vendor;                                    /* signed by a vendor key, not by one of `more` */
};

/* Keys that count beside the vendor's: the signers of one repository that an administrator added */
#define KMOD_KEYS_MAX 4                     /* PKG_REPO_SIGNERS */
struct kmod_keys { uint8_t key[KMOD_KEYS_MAX][32]; int n; };

/* A driver that could be used, and whether it is (kernel/driver_match.c) */
struct driver_candidate {
    const char *name;
    const uint8_t *devices;                 /* struct driver_device[], at any address */
    uint32_t ndevices, order;
    bool in_kernel;                         /* linked in: it runs in any case */
    bool additional;                        /* the system image has no driver of this name */
    bool fits;                              /* out: one of its devices is there, or it is for USB */
    const char *rival;                      /* out: another driver has a device it would take: do not load it */
};
/* For each device: linked in, then an exact id before a class, the lower order, the image's, the name. */
void drivers_choose(struct driver_candidate *c, unsigned n, const struct driver_device *have, unsigned nhave);

/* A name that is also safe as a file name */
bool kmod_name_ok(const char *name);

/* Check a whole file: form, signature, processor, interface. NULL and *m, or why not. The file must stay unchanged
 * until kmod_load(), so it is a copy in kernel memory. more: may be NULL, then only the vendor's keys count. */
const char *kmod_open(const uint8_t *file, size_t len, const uint8_t interface[32], const struct kmod_keys *more,
                      struct kmod *m);

/* Put the image into dest (m->size bytes, writable), as it runs at address va. lookup() gives the address of an
 * exported symbol, 0: none. NULL or why not; dest is then of no use. */
const char *kmod_load(const struct kmod *m, uint8_t *dest, uint64_t va, uint64_t (*lookup)(const char *name));

/* ---- kernel/module.c ---- */
struct module_shipped { const char *name; const uint8_t *start, *end; };
extern const struct module_shipped module_shipped[];        /* of the system image (tools/mksysimg.py); ends with a NULL name */
void modules_init(void);        /* load them, once the disk is mounted and before the first drivers_start() */
/* For drivers_start() and drivers_start_all(): start the loaded drivers of a kind and order that were not tried
 * yet, all of them or until one finds its device. How many did. */
unsigned modules_start(uint32_t kind, uint32_t order, bool all);
void modules_fault(uint64_t pc, uint64_t sp);   /* trap handler: a task faults; note the module it was in */
/* The module that has this device and what became of it; NULL: none was loaded for it */
const char *modules_driver_of(const struct driver_device *have, const char **state);
bool module_given_up(const void *at);           /* `at` lies in a module that faulted or whose start took too long */
void modules_boot_done(void);   /* the services run: from here on an installed module has only to last a while */
/* Install the module of a file, or remove the installed one of a name: for the next start. `name`: out, the driver of
 * the file. repo: the id of the added repository it comes from, whose signers then count too; "": none. Anyone but
 * root needs an administrator's consent ("driver-install", "driver-remove" in session.h). NULL, or why not. */
const char *module_change(bool add, const char *what, const char *repo, char name[KMOD_NAME_MAX]);
#define MODULES_PROC_SIZE (9 * 1024)
int modules_proc(char *b, int max);                         /* the text of /proc/modules */
extern const uint8_t kmod_interface[32];                    /* made by the build: kernel/module_exports.c */
uint64_t module_symbol(const char *name);
