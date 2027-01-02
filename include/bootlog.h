/* The log of one boot: a header and a ring of text, every kernel log line with its uptime in front
 * (docs/platforms/pc-boot.md, "The log area in RAM"). On a UEFI PC the area is a fixed piece of RAM outside the image,
 * started by the EFI stage and found again by the next boot after a warm restart. Everywhere else it is a
 * small buffer of the kernel's own.
 *
 * One writer at a time (the kernel log holds the kernel lock); any number of readers, which take no lock.
 * The bootlog_area_* helpers depend on nothing else, so that the EFI stage can use them before there is a
 * kernel. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define BOOTLOG_MAGIC   "SENOSLOG"
#define BOOTLOG_VERSION 1u
#define BOOTLOG_SIZE    (256u * 1024)       /* the area in RAM on a PC, header included */

struct bootlog_hdr {
    char     magic[8];
    uint32_t version, header_size, capacity;
    uint32_t crc;                           /* CRC-32 of the 20 bytes before */
    uint64_t written;                       /* bytes ever appended; the ring holds the last 'capacity' of them */
    uint64_t check;                         /* ~written: a half-written or decayed counter is not believed */
    uint64_t reserved[3];
};
_Static_assert(sizeof(struct bootlog_hdr) == 64 && offsetof(struct bootlog_hdr, crc) == 20, "the log header is a format");

static inline uint32_t bootlog_crc(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t c = 0xffffffffu;
    while (n--) {
        c ^= *b++;
        for (int i = 0; i < 8; i++) c = c >> 1 ^ (0xedb88320u & -(c & 1));
    }
    return ~c;
}

/* Start an empty log in 'area' of 'size' bytes */
static inline void bootlog_area_init(void *area, uint32_t size)
{
    struct bootlog_hdr *h = area;
    for (int i = 0; i < 8; i++) h->magic[i] = BOOTLOG_MAGIC[i];
    h->version = BOOTLOG_VERSION;
    h->header_size = sizeof(*h);
    h->capacity = size - (uint32_t)sizeof(*h);
    h->crc = bootlog_crc(h, offsetof(struct bootlog_hdr, crc));
    h->written = 0;
    h->check = ~(uint64_t)0;
    for (int i = 0; i < 3; i++) h->reserved[i] = 0;
}

/* Is there a log of at most 'size' bytes in 'area' (left by an earlier boot)? */
static inline bool bootlog_area_valid(const void *area, uint32_t size)
{
    const struct bootlog_hdr *h = area;
    for (int i = 0; i < 8; i++) if (h->magic[i] != BOOTLOG_MAGIC[i]) return false;
    return h->version == BOOTLOG_VERSION && h->header_size == sizeof(*h) && h->capacity &&
           h->capacity <= size - sizeof(*h) && h->crc == bootlog_crc(h, offsetof(struct bootlog_hdr, crc)) &&
           h->check == ~h->written;
}

static inline void bootlog_area_putc(void *area, char c)
{
    struct bootlog_hdr *h = area;
    uint64_t w = h->written;
    __atomic_thread_fence(__ATOMIC_RELEASE);        /* the count that protects this byte is visible first */
    ((char *)area)[sizeof(*h) + w % h->capacity] = c;
    __atomic_store_n(&h->written, w + 1, __ATOMIC_RELEASE);
    h->check = ~(w + 1);
}

/* Write the CPU's cached lines of [p, p + n) back to RAM: a warm restart need not do it. Only the PC needs
 * this; elsewhere it does nothing. */
static inline void bootlog_area_flush(const void *p, size_t n)
{
#ifdef __x86_64__
    for (uintptr_t a = (uintptr_t)p & ~(uintptr_t)63; a < (uintptr_t)p + n; a += 64)
        __asm__ volatile("clflush (%0)" : : "r"(a) : "memory");
#else
    (void)p; (void)n;
#endif
}

/* ---- the kernel's log (kernel/bootlog.c) ---- */

/* Continue the log in 'area', which holds a valid header. Lines written before stay in the kernel's buffer. */
void   bootlog_attach(void *area);
/* Append text; "[seconds.millis] " is put in front of every line. Any context. */
void   bootlog_write(const char *text, size_t n);
void   bootlog_putc(char c);
/* Copy up to 'max' bytes of text from byte position *pos (0: the oldest kept) and advance *pos; *lost counts
 * the bytes the ring dropped before they were read. Returns the number of bytes copied, 0 when there is nothing
 * new. Takes no lock and is safe while another core or an interrupt is writing. The text is a byte stream: a
 * call may end in the middle of a line. */
size_t bootlog_read(uint64_t *pos, char *out, size_t max, uint64_t *lost);
