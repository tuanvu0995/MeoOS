/* The part of the SenFS library that kernel/disk_mount.c uses to read a label, stood in for by the test */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define SENFS_ERR_IO      (-5)
#define SENFS_PROBE_SENFS 1
struct senfs_bdev {
    int      (*read)(void *ctx, uint64_t block, uint32_t count, void *buf);
    uint64_t (*size)(void *ctx);
    void      *ctx;
    uint32_t   max_blocks;
};
struct senfs_mem { void *(*alloc)(void *ctx, size_t n); void (*free)(void *ctx, void *p); };
struct senfs_probe_info { int kind; char label[32]; };
int senfs_probe(const struct senfs_bdev *dev, const struct senfs_mem *mem, struct senfs_probe_info *out);
