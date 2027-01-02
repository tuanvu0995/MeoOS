/* System apps that are updated on their own (docs/system/app-kernel-split.md): the signed record app.sys, and what the
 * package installer and the loader call. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define SYSAPP_ROOT         "/data/system/apps"     /* <id>/current: app.elf and app.sys of the updated copy */
#define SYSAPP_ELF          "app.elf"
#define SYSAPP_RECORD       "app.sys"
#define SYSAPP_MAGIC        "SENAPPS1"
#define SYSAPP_SIGN_PURPOSE "c3os-system-app"       /* signed message: purpose, 0, SHA-256 (tools/c3sign.py) */
#define SYSAPP_PAGE         4096u
#define SYSAPP_MAX_SIZE     (32u << 20)             /* of app.elf */
#define SYSAPP_SIG_LEN      64u

/* app.sys, little endian: this header, then a SHA-256 of each SYSAPP_PAGE bytes of app.elf (the last page filled
 * up with zeros), then an Ed25519 signature by the OS vendor's key over purpose and SHA-256(header and sums). */
struct sysapp_record {
    char     magic[8];              /* SYSAPP_MAGIC, no NUL */
    uint32_t format;                /* 1 */
    uint32_t header_size;           /* sizeof(struct sysapp_record) */
    uint32_t abi;                   /* the interface version it was built for (include/c3os_abi.h) */
    uint32_t version;               /* major << 20 | minor << 10 | patch, as in a package */
    uint32_t arch;                  /* 1 aarch64, 2 x86_64, as in a package */
    uint32_t flags;                 /* 0 */
    uint64_t size;                  /* bytes of app.elf */
    char     id[32];                /* NUL padded */
    uint32_t floor;                 /* versions below this are unsafe: not run once this was installed; 0: none */
    uint8_t  reserved[20];          /* 0 */
};
_Static_assert(sizeof(struct sysapp_record) == 96, "app.sys header");

/* For the package installer. `staging` is a directory of the data partition that holds app.elf and app.sys, taken
 * from a package whose signature by the vendor key was checked. Checks the record (signature, id, processor,
 * interface, the pages of app.elf, a version above the factory one and not below the highest ever installed), then
 * makes it the updated copy, replacing the one that was there. The copy is written anew inside the protected folder,
 * so staging is not trusted afterwards; its two files are removed. 0, or a PKG_E_* code (include/pkg.h); staging is
 * left alone on failure. `approved`: the SHA-256 of the app.sys an administrator approved, checked against the bytes
 * that are used, because staging may be changed after the installer looked at it; NULL where no approval is needed. */
int sysapp_install(const char *id, const char *staging, const uint8_t approved[32]);
/* Remove the updated copy, so that the factory one runs; refused (PKG_E_DOWNGRADE) if that one is below the floor.
 * Runs no removal hook. The caller sees to the administrator's approval of a program. */
int sysapp_revert(const char *id);

/* Versions as in the record, 0: none */
struct sysapp_state {
    uint32_t factory, current;              /* the copy in the system image, and the updated one */
    uint32_t running;                       /* the one a start takes now */
    uint32_t highest, floor;                /* a lower version than these is not installed */
};
/* PKG_E_ID: not an app that is updated on its own, or a build that runs no updates */
int sysapp_query(const char *id, struct sysapp_state *st);
const char *sysapp_id_at(int i);            /* the apps that are updated on their own; NULL after the last */
/* Is this resolved path the folder of the updated copies or inside it, or a folder above it? Only the installer
 * writes there (sysapp_writing()): the file system refuses everybody else, kernel tasks included (fs/vfs.c). */
bool sysapp_protected(const char *abs);
bool sysapp_parent(const char *abs);
bool sysapp_writing(void);
