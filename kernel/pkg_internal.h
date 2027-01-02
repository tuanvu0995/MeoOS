/* pkg_internal.h - what the files of the package installer give each other: kernel/pkg.c, pkg_meta.c, pkg_job.c. */
#pragma once
#include "pkg.h"

struct pkg_consent;

/* pkg_install() that also counts the bytes of the package it has read into progress (may be NULL), for who
 * pkg_take_consent() saw asking */
int pkg_install_run(const char *path, unsigned flags, struct pkg_info *out, uint8_t *icon,
                    struct pkg_progress *progress, const struct pkg_consent *consent);

/* pkg.info, as the installer writes it (kernel/pkg_meta.c) */
struct pkg_meta {
    struct pkg_info info;
    struct pkg_deps deps;                   /* library=<abi> of a library, dep=<id> <abi> <lowest vcode> of an app */
    uint8_t signer[32];                     /* the whole public key that signed it (signer=<64 hex digits>) */
    bool has_signer;                        /* false: installed before the whole key was recorded */
    char repo[PKG_REPO_ID_MAX];             /* the added repository it was installed from, or "" (repo=) */
    bool automatic;                         /* a library installed because an app needed it: it goes with the last */
    bool command_line;                      /* the package has PKG_CLI_NAME (cli=1) */
};
int  pkg_read_meta(const char *id, struct pkg_meta *m);        /* of the installed package: PKG_OK or PKG_E_NOTFOUND */
int  pkg_read_meta_at(const char *folder, const char *id, struct pkg_meta *m);     /* the same, of PKG_APPS_DIR/<folder> */
void pkg_key_hex(const uint8_t key[32], char out[65]);
bool pkg_key_parse(const char *hex, uint8_t key[32]);
int  pkg_write_meta(const char *dir, const struct pkg_meta *m);
/* Call fn for every installed package that lists library lib. False if the record of some package folder could not
 * be read: then nobody knows that the library is unused. */
bool pkg_each_user(const char *lib, void (*fn)(const struct pkg_meta *m, const struct pkg_dep *d, void *ctx), void *ctx);
bool pkg_satisfies(const struct pkg_dep *d);                   /* is what is installed good enough for this? */
/* Consumes the grant for installing version vcode of app, shown under name, with library lib ("" = none): PKG_OK or
 * PKG_E_* */
int  pkg_repo_approved(const char *id, const char *app, uint32_t vcode, const char *lib, const char *name);
bool pkg_name_taken(const char *id);                           /* a program, command or shell word (kernel/pkg.c) */

/* ---- system app updates (kernel/pkg_sysapp.c, kernel/pkg.c; docs/packages/packages.md) ---- */

/* Who asks for an installation, taken in the calling task before the work may move to another one. */
struct pkg_consent {
    bool program;                       /* a program asks: it needs an administrator's approval, root or not */
    bool given;                         /* it had one for target */
    char target[PKG_TARGET_LEN];
    /* a package file that a program without root installs: given says whether it was approved, and then */
    bool file;
    uint8_t digest[32];                 /* pkg_file_digest() of the approved file */
    char library[PKG_ID_MAX];           /* the library that comes along, or "" */
    int fd;                             /* the file, opened with the caller's own rights (pkg_install_run) */
};
/* Fill c for the package file at path: for a system app update asked for by a program, use up the approval. */
void pkg_take_consent(const char *path, struct pkg_consent *c);
