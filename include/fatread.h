/* Reading a FAT32 volume that someone else wrote, a USB stick above all (lib/fatread.c, docs/system/filesystem.md
 * "FAT32 volumes"). It never writes.
 * No heap and no kernel services: the drive is the callback of struct fatread_io and all memory is the caller's,
 * so the same code is tested on the build host (tests/host/fatread_test.c). Nothing here locks: one caller at a
 * time per volume. Every field of the volume is checked before it is used. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FATREAD_SECTOR_MAX  4096u
#define FATREAD_RUN         (32u << 10)             /* the most bytes read from the drive in one call */
#define FATREAD_BUFFER      (FATREAD_SECTOR_MAX + FATREAD_RUN)  /* what fatread_open() wants from the caller */
#define FATREAD_NAME_CAP    256                     /* a name in UTF-8 with its 0; longer names are not listed */

enum { FATREAD_EIO = -5, FATREAD_ENOENT = -2, FATREAD_ENOTDIR = -20, FATREAD_EINVAL = -22 };

struct fatread_io {
    int (*read)(void *ctx, uint64_t sector, void *buf, uint32_t count);    /* 0 or a negative error */
    void *ctx;
    uint32_t sector_size;                           /* 512, 1024, 2048 or 4096 bytes */
    uint64_t sectors;
    uint32_t max_count;                             /* the most sectors in one call */
};

struct fatread {
    struct fatread_io io;
    uint32_t spc;                                   /* sectors in a cluster */
    uint32_t fat, data;                             /* first sectors of the table and of cluster 2 */
    uint32_t clusters, root;
    uint32_t free;                                  /* clusters not in use, as the volume says; ~0: it does not */
    uint8_t *table, *run;                           /* one cached sector of the table; data on its way */
    uint32_t table_at;                              /* which sector of the table `table` holds, ~0: none */
    char label[12];                                 /* "" if the volume has none */
};

/* A file or a folder as its entry describes it */
struct fatread_node {
    uint64_t id;                                    /* its own for as long as the volume is unchanged; never 0 */
    uint32_t cluster;                               /* the first one, 0: an empty file */
    uint32_t size;                                  /* 0 for a folder */
    bool dir;
    int64_t mtime;                                  /* seconds since 1970, the stick's local time; 0: none */
};

struct fatread_dir { uint32_t first, cluster, at, clusters, index; };  /* set with fatread_rewind() */
struct fatread_file { uint32_t first, size, cluster, index; };         /* cluster number `index` of the chain */

/* 0, FATREAD_EINVAL (no FAT32 volume that can be read) or what io.read() said */
int fatread_open(struct fatread *f, const struct fatread_io *io, void *buf);
void fatread_root(const struct fatread *f, struct fatread_node *out);
void fatread_rewind(struct fatread_dir *d, const struct fatread_node *folder);
/* The next entry: 1 with name (FATREAD_NAME_CAP bytes) and node filled, 0 at the end, or an error */
int fatread_next(struct fatread *f, struct fatread_dir *d, char *name, struct fatread_node *node);
/* An absolute path ("/", "/a/b"). ASCII letters match in either case, as FAT does. */
int fatread_lookup(struct fatread *f, const char *path, struct fatread_node *out);
void fatread_start(struct fatread_file *h, const struct fatread_node *node);
/* Bytes read at `off`, short only at the end of the file, or an error */
int fatread_read(struct fatread *f, struct fatread_file *h, uint64_t off, void *buf, uint32_t n);
