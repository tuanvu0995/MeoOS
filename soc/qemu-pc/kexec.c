/* Starting another kernel without the firmware (docs/kernel/kexec.md): "kexec <file> <sha256>" reads a c3os.bin,
 * checks it, shuts the system down as for a restart, stops every device's DMA and enters the new kernel at
 * start64 with the boot_info the UEFI stage handed to this one. Nothing is written to the stick's kernel or to
 * the firmware: a power cycle starts the kernel on the stick again.
 *
 * Every image carries the header below, so that any build can be started. The command and its code are only in
 * a build made with KEXEC=1. */
#include "disks.h"
#include "kernel.h"
#include "bootinfo.h"
#include "layout.h"

#define KX_MAGIC 0x31584b534f4e4553ull          /* "SENOSKX1" */

struct kexec_header {
    uint64_t magic;
    char version[16];                           /* C3OS_VERSION, shown before the jump */
    uint32_t boot_info_version, boot_info_size; /* the handover structure the kernel understands */
    uint64_t base, load_end, end, entry;        /* link addresses: _start, _load_end, _end, start64 */
};

extern uint8_t _start[], _load_end[], _end[], start64[];

/* In the first pages of the file (soc/qemu-pc/link.ld) */
__attribute__((section(".kexechdr"), used, aligned(16)))
static const struct kexec_header header = {
    KX_MAGIC, C3OS_VERSION, BOOT_INFO_VERSION, sizeof(struct boot_info), (uintptr_t)_start, (uintptr_t)_load_end, (uintptr_t)_end, (uintptr_t)start64
};

#ifdef CONFIG_KEXEC
#include "confirm.h"
#include "pci.h"
#include "sha256.h"
#include "shell.h"
#include "vfs.h"
#include "c3os.h"
#include "bootlog.h"
#include "soc.h"
#include "update.h"
#include "ab.h"
#include "display.h"
#include "igd_guard.h"
#include "gpu.h"

#define KX_MAX      (32u << 20)
#define HDR_WITHIN  (64u * 1024)
#define MB2         0x200000ull
#define ASK_MS      60000

static struct {
    uint64_t pml4, info, entry;                 /* physical addresses, ready before anything is stopped */
    void *block, *tables, *boot;                /* what they point into: given back when the answer is no */
    char version[16];                           /* of the new kernel, printable */
    uint8_t sum[32];
    bool busy;
} kx;

static uint64_t phys_of(const void *p) { return virt_to_phys(p); }

/* The two marks of a lost driver are also there in a build without the guard: the display alone may still read
 * this kernel's pages. */
static bool gpu_uses_memory(void)
{
    return igd_guard_kexec_refused() || gpu_driver_is_lost() || display_native_is_lost();
}

/* The last step, run by system_handover() when everything is on disk */
static void jump(void)
{
    platform_listing_wait();
    arch_irq_save();
    display_restore_firmware(true);                    /* the next kernel draws into the firmware's buffer */
    bool stopped = pci_stop_all();
    if (gpu_uses_memory()) stopped = false;             /* lost since the question: its driver could not stop it */
#ifdef KEXEC_TEST_STUCK
    stopped = false;                                    /* a test build: as if a device would not stop */
#endif
    if (!stopped) {
        kprintf("[kexec] a device did not stop: restarting through the firmware instead\n");
        platform_reboot();
    }
    outb(0x21, 0xff);                                   /* the 8259s and the timer are silent */
    outb(0xa1, 0xff);
    lapic_stop();
    kprintf("[kexec] ---- a new kernel starts ----\n");
    /* Onto tables that map the first 4 GB at 0 (and keep this kernel's image), then to the new start64 */
    __asm__ volatile("cli\n\t"
                     "mov %%cr4, %%rax\n\t" "and $~0x80, %%rax\n\t" "mov %%rax, %%cr4\n\t"     /* no global pages */
                     "mov %0, %%cr3\n\t"
                     "jmp *%1"
                     : : "r"(kx.pml4), "r"(kx.entry), "D"(kx.info), "S"((uint64_t)BOOT_INFO_MAGIC) : "rax", "memory");
    for (;;) { }
}

/* ---- reading and checking the file ---- */

static void go_task(void *arg)
{
    task_sleep(500);                    /* let the message reach whoever asked (an SSH session) */
    system_handover(jump);
}

/* A kernel that may write other disks than its own is for the install stick alone, which the firmware starts: it
 * carries the words kernel/disks.c puts into such a build. They are compared in two parts, so that this kernel does
 * not carry them itself (tools/c3update.py looks for them). */
static bool writes_other_disks(const uint8_t *image, size_t n)
{
    static const char start[] = "+disk-", grant[] = "grant", erase[] = "erase";
    for (size_t i = 0; i + 11 <= n; i++)
        if (image[i] == '+' && !memcmp(image + i, start, 6) &&
            (!memcmp(image + i + 6, grant, 5) || !memcmp(image + i + 6, erase, 5)))
            return true;
    return false;
}

/* A system update is on trial, or installed and waiting for it */
static bool update_open(void)
{
    struct update_info u;
    update_get_info(&u);
    return u.supported && (u.trial || u.pending != AB_NONE);
}

static const char *prepare(const char *path, const uint8_t want[32])
{
    struct vstat st;
    if (!boot_info.have_fb && !boot_info.have_boot_disk) return "only after a UEFI start";
    if (vfs_stat(path, &st) || st.type != VT_FILE || st.size < 4096 || st.size > KX_MAX) return "no such file, or not a kernel's size";
    uint8_t *file = kmalloc_low(st.size, OWNER_KERNEL);
    if (!file) return "no memory";
    int fd = vfs_open(path, VO_READ);
    size_t got = 0;
    for (int n; fd >= 0 && got < st.size && (n = vfs_read(fd, file + got, (uint32_t)(st.size - got))) > 0; ) got += (size_t)n;
    if (fd >= 0) vfs_close(fd);
    const char *why = got == st.size ? NULL : "cannot read the file";

    uint8_t *sum = kx.sum;
    if (!why) {
        struct sha256 s;
        sha256_init(&s);
        sha256_update(&s, file, got);
        sha256_final(&s, sum);
        if (memcmp(sum, want, 32)) why = "the SHA-256 does not match";
    }
    const struct kexec_header *h = NULL;
    for (size_t off = 0; !why && !h && off + sizeof(*h) <= got && off < HDR_WITHIN; off += 16)
        if (((const struct kexec_header *)(file + off))->magic == KX_MAGIC) h = (const struct kexec_header *)(file + off);
    if (!why && !h) why = "not a kernel of this system";
    if (!why && (h->boot_info_version != BOOT_INFO_VERSION ||
                 h->boot_info_size != sizeof(struct boot_info))) why = "that kernel takes another boot_info";
    if (!why && (h->load_end <= h->base || h->load_end - h->base != got || h->end < h->load_end || h->end - h->base > KX_MAX ||
                 h->entry < h->base || h->entry >= h->load_end)) why = "the header does not fit the file";
    if (!why && writes_other_disks(file, got)) why = "that kernel can write other disks: it is for an install stick";
    if (why) { kfree(file); return why; }

    /* the new kernel's place, its tables and its boot_info, all below 4 GB and owned by nobody */
    size_t size = h->end - h->base;
    uint8_t *block = kmalloc_low(size + MB2, OWNER_KERNEL);
    uint8_t *tables = kmalloc_low(7 * 4096, OWNER_KERNEL);
    struct boot_info *info = kmalloc_low(sizeof(*info), OWNER_KERNEL);
    if (!block || !tables || !info) { kfree(file); kfree(block); kfree(tables); kfree(info); return "no memory"; }
    uint64_t at = (phys_of(block) + MB2 - 1) & ~(MB2 - 1);
    uint8_t *image = phys_to_virt(at);
    memcpy(image, file, got);
    memset(image + got, 0, size - got);
    *info = *x86_boot_info_as_handed_over();
    info->kexec_count++;
    boot_info_seal(info);

    uint64_t *pml4 = (uint64_t *)(((uintptr_t)tables + 4095) & ~(uintptr_t)4095), *pdpt = pml4 + 512, *pd = pdpt + 512;
    memset(pml4, 0, 6 * 4096);
    for (unsigned i = 0; i < 4 * 512; i++) pd[i] = ((uint64_t)i << 21) | 0x83;         /* present, writable, 2 MB */
    for (unsigned i = 0; i < 4; i++) pdpt[i] = phys_of(pd + i * 512) | 3;
    extern uint64_t boot_pml4[512];
    pml4[0] = phys_of(pdpt) | 3;
    pml4[(DMAP_BASE >> 39) & 511] = phys_of(pdpt) | 3;
    pml4[(KERNEL_VMA >> 39) & 511] = boot_pml4[(KERNEL_VMA >> 39) & 511];
    kx.pml4 = phys_of(pml4);
    kx.info = phys_of(info);
    kx.entry = at + (h->entry - h->base);
    kx.block = block;
    kx.tables = tables;
    kx.boot = info;
    for (size_t i = 0; i < sizeof(kx.version); i++) {
        char c = i + 1 < sizeof(kx.version) ? h->version[i] : 0;
        kx.version[i] = c && (c < ' ' || c > '~') ? '?' : c;
    }
    kfree(file);
    return NULL;
}

/* Somebody at the machine has to agree: nothing has been stopped yet (include/confirm.h). NULL: yes. */
static bool dropped(void *arg)
{
    struct tty *t = arg;
    return t->hungup && t->hungup(t);
}

static const char *ask(struct tty *t)
{
    struct tty *shell = app_tty_under(t);       /* the command's terminal stands in front of the shell's */
    if (shell) t = shell;
    static char version[48], sum[2][64];
    static const char *const lines[] = { version, "SHA-256", sum[0], sum[1] };
    ksnprintf(version, sizeof(version), "Version %s", kx.version);
    for (int row = 0; row < 2; row++) {
        char *p = sum[row];
        for (int i = 0; i < 16; i++)
            p += ksnprintf(p, 4, "%02x%s", kx.sum[16 * row + i], i % 2 && i != 15 ? " " : "");
    }
    switch (confirm_ask("Start a new kernel?", lines, 4, ASK_MS, dropped, t->term ? t->term : t)) {
    case CONFIRM_ACCEPT:  return NULL;
    case CONFIRM_CANCEL:  return "cancelled at the keyboard";
    case CONFIRM_TIMEOUT: return "nobody answered at the keyboard";
    default:              return "nobody can be asked: it takes a screen and a keyboard on this machine";
    }
}

static int hex_digit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

int cmd_kexec(struct tty *t, int argc, char **argv)
{
    uint8_t want[32];
    bool upload = argc == 4 && !strcmp(argv[1], "-d");  /* a file sent for this one start: removed once read */
    if (upload) { argv++; argc--; }
    if (argc != 3 || strlen(argv[2]) != 64) return USAGE;
    for (int i = 0; i < 32; i++) {
        int hi = hex_digit(argv[2][2 * i]), lo = hex_digit(argv[2][2 * i + 1]);
        if (hi < 0 || lo < 0) return USAGE;
        want[i] = (uint8_t)(hi << 4 | lo);
    }
    if (disk_grant_held()) { tputs(t, "kexec: a disk is being written\n"); return 1; }
    if (update_open()) { tputs(t, "kexec: refused while a system update is on trial or waits for its restart\n"); return 1; }
    if (gpu_uses_memory()) { tputs(t, "kexec: refused, the GPU may still use memory; reboot instead\n"); return 1; }
    if (__atomic_exchange_n(&kx.busy, true, __ATOMIC_SEQ_CST)) { tputs(t, "kexec: one is on its way\n"); return 1; }
    task_nokill_enter();                    /* what is allocated here is given back whatever becomes of the caller */
    const char *why = prepare(argv[1], want);
    /* everything needed is in memory now: gone from the disk whatever the answer, or a dropped link */
    if (upload && vfs_remove_type(argv[1], VT_FILE)) tputs(t, "kexec: the file could not be removed\n");
    if (!why) {
        tputs(t, "kexec: the file is good; press Y on this machine's keyboard\n");
        why = ask(t);
        if (!why && gpu_uses_memory()) why = "the GPU may still use memory";
        if (!why && update_open()) why = "a system update was installed meanwhile";
        if (!why && !platform_cpus_answer()) why = "a processor core does not answer";
        if (!why && !task_create("kexec", go_task, NULL, 8192, 3, &console_tty)) why = "no free task";
        if (why) { kfree(kx.block); kfree(kx.tables); kfree(kx.boot); }
    }
    if (why) {
        tprintf(t, "kexec: %s\n", why);
        kx.busy = false;
        task_nokill_leave();
        return 1;
    }
    tputs(t, "kexec: confirmed, starting it\n");
    task_nokill_leave();
    return 0;
}
#endif
