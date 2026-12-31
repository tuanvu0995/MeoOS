/* Stand-ins for the kernel headers that fs/senfs_drv.c needs, for tests/host/test_fsd_create.c. The other
 * headers of this directory only include this one. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define OWNER_KERNEL (-1)
#define PAGE_SIZE    4096u
void *kmalloc_owner(size_t n, int owner);
void  kfree(void *p);
#define kprintf   printf
#define ksnprintf snprintf
static inline bool arch_has_crc32(void) { return false; }
size_t fsd_test_strlcpy(char *d, const char *s, size_t n);
#define strlcpy fsd_test_strlcpy
int      random_get(void *out, size_t n);
void    *page_alloc(unsigned n);
void     page_free(void *p);
void     page_free_n(void *p, unsigned n);
int      page_is_pool(const void *p);
uint64_t time_now_us(void);
uint64_t platform_time_us(void);
uint64_t platform_ram_bytes(void);
void     heap_stats(size_t *total, size_t *used, size_t *largest_free, uint32_t *blocks);

struct blockdev {
    int  (*read)(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count);
    int  (*write)(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count);
    int  (*sync)(const struct blockdev *dev);
    void (*release)(const struct blockdev *dev);
    uint32_t sector_size, max_count;
    uint64_t sectors;
    uint32_t flags;
    void    *ctx;
};
#define BLK_READONLY    8u
#define BLK_EIO     (-5)
#define BLK_RAM         32u
#define BLK_ENODEV  (-19)
