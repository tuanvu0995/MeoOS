/* What the boot loader says about the machine: the kernel's copy of struct boot_info (bootinfo.h), and the
 * choice of the RAM range for the heap. A Multiboot 1 information structure is converted into a boot_info
 * here; the UEFI entry delivers one. */
#include "kernel.h"
#include "bootinfo.h"
#include "bootlog.h"

struct boot_info boot_info;
__attribute__((section(".data"))) struct ab_handoff x86_ab_handoff;      /* bootinfo.h */
static struct boot_info handed_over;

const struct boot_info *x86_boot_info_as_handed_over(void) { return &handed_over; }
uint64_t x86_kernel_phys;

extern uint8_t _start[], _end[];

struct mb_info { uint32_t flags, mem_lower, mem_upper, boot_device, cmdline, mods_count, mods_addr, syms[4],
                 mmap_length, mmap_addr; };

static uint64_t ram_left_out;          /* usable bytes the table had no room for, or that could not be mapped */



/* The Multiboot memory map as a source for ram_build(). Without one: the size of the memory above 1 MB. */
static bool mb_entry(void *ctx, uint32_t i, struct boot_mem *out)
{
    const struct mb_info *mb = ctx;
    if (!(mb->flags & (1 << 6))) {
        *out = (struct boot_mem){ 0x100000, (uint64_t)mb->mem_upper * 1024, BOOT_MEM_USABLE };
        return !i && (mb->flags & 1);
    }
    for (uint32_t off = 0; off + 24 <= mb->mmap_length; ) {
        const uint32_t *e = phys_to_virt(mb->mmap_addr + off);
        if (!i--) {
            out->base = e[1] | ((uint64_t)e[2] << 32);
            out->size = e[3] | ((uint64_t)e[4] << 32);
            out->type = e[5] == 1 ? BOOT_MEM_USABLE : e[5] == 3 ? BOOT_MEM_ACPI : e[5] == 4 ? BOOT_MEM_ACPI_NVS
                                                                                            : BOOT_MEM_RESERVED;
            return true;
        }
        off += e[0] + 4;
    }
    return false;
}

/* A Multiboot loader says nothing of ACPI. On a PC with a BIOS the root pointer lies in the BIOS area, on a
 * 16-byte boundary; only reading, and only what has its signature and checksum. The UEFI stage gets it from the
 * firmware and never comes here. */
#define BIOS_AREA       0xe0000ull
#define BIOS_AREA_END   0x100000ull

static uint64_t bios_rsdp(void)
{
    for (uint64_t at = BIOS_AREA; at + 20 <= BIOS_AREA_END; at += 16) {
        const uint8_t *p = phys_to_virt(at);
        if (memcmp(p, "RSD PTR ", 8)) continue;
        uint8_t sum = 0;
        for (int i = 0; i < 20; i++) sum = (uint8_t)(sum + p[i]);
        if (!sum) return at;
    }
    return 0;
}

static void from_multiboot(const struct mb_info *mb)
{
    boot_info.magic = BOOT_INFO_MAGIC;
    ram_left_out += ram_build(boot_info.mem, &boot_info.nmem, BOOT_MEM_MAX, mb_entry, (void *)mb);
    boot_info.rsdp = bios_rsdp();
}

/* Take [base, base + size) out of the usable ranges (a framebuffer that the firmware keeps in RAM) */
static void reserve(uint64_t base, uint64_t size)
{
    ram_left_out += ram_reserve(boot_info.mem, &boot_info.nmem, BOOT_MEM_MAX, base, size);
}

/* Called first in x86_init(): the loader's data lies in RAM that the heap may get. 'data' is a physical
 * address below 4 GB (the early direct map reaches it). */
void boot_memory(uint64_t magic, uint64_t data)
{
    if (magic == BOOT_INFO_MAGIC) {
        /* A damaged or foreign handover says nothing that may be believed, the memory map least of all. There
         * is no console yet: restart, which after a kexec brings back the kernel on the stick. */
        if (!data || !boot_info_ok(phys_to_virt(data))) {
            outb(0xcf9, 0x02);
            outb(0xcf9, 0x06);
            for (;;) __asm__ volatile("cli; hlt");
        }
        boot_info = *(const struct boot_info *)phys_to_virt(data);
    } else if (magic == 0x2BADB002 && data)
        from_multiboot(phys_to_virt(data));
    if (boot_info.nmem > BOOT_MEM_MAX) boot_info.nmem = BOOT_MEM_MAX;
    handed_over = boot_info;
    ram_left_out += ram_clean(boot_info.mem, &boot_info.nmem, BOOT_MEM_MAX);     /* any loader's map, made orderly */
    if (boot_info.have_fb) reserve(boot_info.fb.addr, (uint64_t)boot_info.fb.pitch * boot_info.fb.height);
    if (boot_info.nmirror > BOOT_MIRRORS) boot_info.nmirror = BOOT_MIRRORS;
    for (uint32_t i = 0; i < boot_info.nmirror; i++)
        reserve(boot_info.mirror[i].addr, (uint64_t)boot_info.mirror[i].pitch * boot_info.mirror[i].height);
    if (boot_info.bootlog_phys) reserve(boot_info.bootlog_phys, BOOTLOG_SIZE);
    /* unknown loader or no memory map: assume little */
    if (!boot_info.nmem)
        ram_add(boot_info.mem, &boot_info.nmem, BOOT_MEM_MAX, x86_kernel_phys, (uint64_t)(_end - _start) + (32u << 20),
                BOOT_MEM_USABLE);
}

/* The heap's first range is the largest piece of usable RAM between 1 MB and 4 GB that does not hold the
 * image; platform_ram_more() then gives it all the rest. */
#define HEAP_LOW    0x100000ull
#define HEAP_HIGH   0xfff00000ull
static uint64_t heap_base, heap_size;

static void consider(uint64_t a, uint64_t b)
{
    if (a < HEAP_LOW) a = HEAP_LOW;
    if (b > HEAP_HIGH) b = HEAP_HIGH;
    a = (a + 0xfff) & ~0xfffull;
    b &= ~0xfffull;
    if (b > a && b - a > heap_size) { heap_base = a; heap_size = b - a; }
}

void x86_heap_range(uintptr_t *base, uintptr_t *end)
{
    if (!heap_size) {
        uint64_t k0 = x86_kernel_phys, k1 = k0 + (uint64_t)(_end - _start);
        for (uint32_t i = 0; i < boot_info.nmem; i++) {
            const struct boot_mem *m = &boot_info.mem[i];
            if (m->type != BOOT_MEM_USABLE) continue;
            uint64_t a = m->base, b = m->base + m->size;
            if (k1 <= a || k0 >= b) consider(a, b);
            else { consider(a, k0); consider(k1, b); }
        }
    }
    *base = (uintptr_t)phys_to_virt(heap_base);
    *end = (uintptr_t)phys_to_virt(heap_base + heap_size);
}

/* The usable RAM outside the image, the first megabyte and [skip, skip + skip_size), piece by piece: the n-th
 * piece of at least 1 MB as kernel addresses, mapped. Pieces below 4 GB come first. False when there is no n-th
 * piece. The pieces are listed and mapped on the first call, which every later one must give the same skip. */
static struct ram_span pieces[2 * BOOT_MEM_MAX];
static unsigned npieces;
static bool listed;

static uint64_t map_piece(void *ctx, uint64_t lo, uint64_t hi)
{
    (void)ctx;
    return x86_map_ram(lo, hi);         /* pieces above 4 GB are not mapped yet */
}

bool x86_ram_piece(unsigned n, uint64_t skip, uint64_t skip_size, uintptr_t *base, uintptr_t *end)
{
    if (!listed) {
        struct ram_span taken[2] = { { x86_kernel_phys, x86_kernel_phys + (uint64_t)(_end - _start) },
                                     { skip, skip + skip_size } };
        uint64_t unmapped = 0;
        npieces = ram_pieces(boot_info.mem, boot_info.nmem, taken, 2, pieces, 2 * BOOT_MEM_MAX, map_piece, NULL,
                             &unmapped);
        listed = true;
        ram_left_out += unmapped;
        if (ram_left_out)
            kprintf("[mem] %llu MB of usable RAM are left out (no room in the memory map, or for page tables)\n",
                    (unsigned long long)(ram_left_out >> 20));
    }
    if (n >= npieces) return false;
    *base = (uintptr_t)phys_to_virt(pieces[n].lo);
    *end = (uintptr_t)phys_to_virt(pieces[n].hi);
    return true;
}

/* For the boot log: the machine's usable RAM, range by range, in MB */
uint32_t x86_ram_report(void)
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < boot_info.nmem; i++) {
        const struct boot_mem *m = &boot_info.mem[i];
        if (m->type != BOOT_MEM_USABLE) continue;
        total += m->size;
        if (m->size >= (16u << 20))
            kprintf("[mem] usable %p, %u MB\n", (void *)(uintptr_t)m->base, (unsigned)(m->size >> 20));
    }
    return (uint32_t)(total >> 20);
}

/* The end of the highest range of the memory map. Asked by the Intel render driver, to tell an address
 * that could be memory from one that cannot. */
uint64_t platform_ram_top(void)
{
    uint64_t top = 0;
    for (uint32_t i = 0; i < boot_info.nmem; i++)
        if (boot_info.mem[i].base + boot_info.mem[i].size > top) top = boot_info.mem[i].base + boot_info.mem[i].size;
    return top;
}

/* ---- what else the loader handed over ---- */
const struct boot_fb *platform_boot_fb(void) { return boot_info.have_fb ? &boot_info.fb : NULL; }

const uint8_t *boot_disk_guid(void) { return boot_info.have_boot_disk ? boot_info.disk_guid : NULL; }

static void print_guid(const uint8_t *g)            /* the usual text form of the bytes on disk */
{
    kprintf("%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-", g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9]);
    for (int i = 10; i < 16; i++) kprintf("%02x", g[i]);
}

void boot_report(void)
{
    const struct boot_fb *fb = platform_boot_fb();
    if (!boot_info.rsdp && !fb && !boot_info.have_boot_disk) return;       /* Multiboot: nothing to tell */
    if (!fb && !boot_info.have_boot_disk) {                 /* Multiboot, the RSDP found by search */
        kprintf("[boot] ACPI RSDP at %p\n", (void *)(uintptr_t)boot_info.rsdp);
        return;
    }
    kprintf("[boot] UEFI: ACPI RSDP at %p", (void *)(uintptr_t)boot_info.rsdp);
    if (fb) {
        kprintf(", framebuffer %ux%u %s at %p", (unsigned)fb->width, (unsigned)fb->height, fb->red_shift == 16 ? "BGR" : "RGB",
                (void *)(uintptr_t)fb->addr);
        if (fb->owner_valid) kprintf(" of PCI %02x:%02x.%u", fb->owner_bus, fb->owner_devfn >> 3, fb->owner_devfn & 7);
    }
    kprintf("\n");
    for (uint32_t i = 0; i < boot_info.nmirror; i++)
        kprintf("[boot] the log is also shown on a %ux%u framebuffer at %p\n", (unsigned)boot_info.mirror[i].width,
                (unsigned)boot_info.mirror[i].height, (void *)(uintptr_t)boot_info.mirror[i].addr);
    if (!fb) kprintf("[boot] the firmware left no linear framebuffer: nothing is shown on screen\n");
    if (boot_info.have_boot_disk) {
        kprintf("[boot] started from GPT disk ");
        print_guid(boot_info.disk_guid);
        kprintf(", partition ");
        print_guid(boot_info.esp_guid);
        kprintf("\n");
    }
}
