/* The system programs as data. They are linked into the image (tools/mksysimg.py) and on most systems stay there,
 * in RAM. A system that was started from an A/B slot has the same image on the disk: then their memory goes to
 * the page pool and a program is read from the slot when it is run, through the page cache, which drops what
 * nobody maps when memory is short. Every page read is checked against its SHA-256 sum, made with the image and so
 * covered by the signature the loader checked. docs/system/demand-loaded-system.md. */
#include "proc.h"
#include "pagecache.h"
#include "page.h"
#include "ab.h"
#include "sha256.h"
#include "pathbuf.h"

#define ID_BASE (1ull << 63)                    /* cache identities that no inode has */

extern const struct sysapp sysapps[];
extern uint8_t __sysimg_start[], __sysimg_end[];
const struct blockdev *platform_slot(uint64_t *at, uint64_t *size) __attribute__((weak));
/* weak: only a platform that starts from a slot needs it */
void arch_mm_make_data(uintptr_t start, uintptr_t end) __attribute__((weak));

static const struct blockdev *disk;             /* set: the image's memory has been given up */
static uint64_t image_at, image_size;           /* the running image on the disk */
static volatile bool damaged;

bool sysimg_released(void) { return disk != NULL; }
bool sysimg_damaged(void)  { return damaged; }

/* Do the whole pages at buf, those of sa from byte off on, hold what they held when the image was made? */
bool sysimg_sums_match(const uint8_t *sums, uint64_t off, const uint8_t *buf, uint32_t len)
{
    for (uint32_t at = 0; at < len; at += PAGE_SIZE) {
        struct sha256 s;
        uint8_t sum[32];
        sha256_init(&s);
        sha256_update(&s, buf + at, PAGE_SIZE);
        sha256_final(&s, sum);
        if (memcmp(sum, sums + (off + at) / PAGE_SIZE * 32, 32)) return false;
    }
    return true;
}

/* struct pgsource: off is on a page, and buf holds n bytes in whole pages */
static int slot_pread(void *h, uint64_t off, void *buf, uint32_t n)
{
    const struct sysapp *sa = h;
    uint64_t size = (uint64_t)(sa->end - sa->start);
    if (off >= size) return 0;
    uint32_t len = size - off < n ? (uint32_t)(size - off) : n;
    uint32_t whole = (uint32_t)PAGE_ALIGN(len);
    uint64_t in_image = (uint64_t)((uintptr_t)sa->start - AB_LOAD_ADDR) + off;
    if (in_image + whole > image_size) return VE_IO;
    for (int attempt = 0; ; attempt++) {
        if (blk_read_bytes(disk, image_at + in_image, buf, whole)) {
            if (attempt) { kprintf("[sysimg] %s: cannot read the running slot\n", sa->name); return VE_IO; }
        } else if (sysimg_sums_match(sa->sums, off, buf, whole)) {
            return (int)len;
        } else if (attempt) {
            damaged = true;
            kprintf("[sysimg] %s: the running slot does not hold what was loaded (checksum mismatch)\n", sa->name);
            return VE_IO;
        }
    }
}

static const struct pgsource slot_source = { .pread = slot_pread };

int sysimg_open(const struct sysapp *sa, struct pgfile **out)
{
    PATH_BUF(path);
    if (!path) return -C3_ENOMEM;
    ksnprintf(path, VPATH_MAX, "/system/apps/%s", sa->name);
    return pagecache_open_source(&slot_source, (void *)(uintptr_t)sa, ID_BASE | (uint64_t)(sa - sysapps + 1), path, out);
}

int sysimg_read(const struct sysapp *sa, uint64_t off, void *dst, uint64_t n)
{
    uint64_t size = (uint64_t)(sa->end - sa->start);
    if (off > size || n > size - off) return -C3_EINVAL;
    if (!disk) { memcpy(dst, sa->start + off, n); return 0; }
    struct pgfile *file;
    task_nokill_enter();                        /* the reference is this call's alone */
    int r = sysimg_open(sa, &file) ? -C3_ENOMEM : 0;
    if (!r) {
        uint8_t *d = dst;
        while (n && !r) {
            uint32_t in = (uint32_t)(off & (PAGE_SIZE - 1));
            uint64_t len = n < PAGE_SIZE - in ? n : PAGE_SIZE - in;
            uint8_t *page = pagecache_page(file, off - in);
            if (!page) { r = -C3_EIO; break; }
            memcpy(d, page + in, len);
            page_free(page);
            d += len; off += len; n -= len;
        }
        pagecache_unref(file);
    }
    task_nokill_leave();
    return r;
}

void sysimg_release(void)
{
    uint64_t at, size;
    const struct blockdev *d = platform_slot ? platform_slot(&at, &size) : NULL;
    if (!d || !arch_mm_make_data || (uint64_t)((uintptr_t)__sysimg_end - AB_LOAD_ADDR) > size) return;
    arch_mm_make_data((uintptr_t)__sysimg_start, (uintptr_t)__sysimg_end);
    if (!page_pool_add(__sysimg_start, __sysimg_end)) return;
    disk = d;
    image_at = at;
    image_size = size;
    kprintf("[sysimg] system programs are read from the running slot; %u KB given to the page pool\n",
            (unsigned)((__sysimg_end - __sysimg_start) >> 10));
}
