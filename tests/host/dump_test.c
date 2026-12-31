/* Host test of the Intel register dump (drivers/intel/igd_dump.c), started the way it is on a machine: through
 * intel_igd_open(). It is linked without the driver (igd.c, igd_c3os.c), as a dump build is.
 *
 * The dump must write nothing. The mock BAR0 is mapped read-only, so a register or GTT write ends the test with
 * a fault, and every function that writes PCI configuration space or changes the device counts as a failure.
 * Registers that must not be read are mapped without any access. */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "kernel.h"
#include "pci.h"
#include "iommu.h"
#include "bootfb.h"
#include "display.h"
#include "igd_regs.h"
#include "intel_gpu.h"
#include "igd_dump_regs.h"
#include "test.h"

#define MMIO_PHYS   0x6000000000ull
#define AP_PHYS     0x4000000000ull
#define W 1920
#define H 1080
#define PITCH (W * 4)
#define SURF 0x00100000u                        /* GTT offset of the firmware's framebuffer */
#define STOLEN 0x80000000ull
#define PAGES ((PITCH * H + 4095) / 4096)
#define HOST_PAGE 0x4000u                       /* protection granule: 16 KB on Apple silicon, a multiple of 4 KB */

/* ---- the mock machine ---- */

static uint8_t *mmio;
static uint32_t cmd, power_state;
static struct pci_dev gpu;
static struct boot_fb bfb;
static int cfg_reads, maps, writes;
static size_t mapped;

static char klog[64 * 1024];
static int echo_fd = -1;
void kprintf(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (echo_fd >= 0 && write(echo_fd, line, strlen(line)) < 0) _exit(1);
    strncat(klog, line, sizeof(klog) - strlen(klog) - 1);
}
void task_sleep(uint32_t ms) { }
int task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack, int prio, struct tty *tty) { fn(arg); return 0; }
void sem_init(sem_t *s, int count) { s->count = count; }
bool sem_wait_timeout(sem_t *s, uint32_t ms) { return false; }
void sem_post(sem_t *s) { }

void *arch_map_io(uint64_t phys, size_t size, int cache)
{
    maps++;
    mapped = size;
    return phys == MMIO_PHYS && cache == IO_UNCACHED ? mmio : NULL;
}
const struct boot_fb *platform_boot_fb(void) { return bfb.addr ? &bfb : NULL; }

const struct pci_dev *pci_at(unsigned bus, unsigned dev, unsigned fn) { return !bus && dev == 2 && !fn ? &gpu : NULL; }
uint32_t pci_cfg_r32(const struct pci_dev *d, unsigned off)
{
    cfg_reads++;
    switch (off) {
    case IGD_PCI_COMMAND:  return cmd | 0x00100000;                     /* status: capability list */
    case IGD_PCI_BAR0:     return (uint32_t)MMIO_PHYS | 4;
    case IGD_PCI_BAR0 + 4: return (uint32_t)(MMIO_PHYS >> 32);
    case IGD_PCI_BAR2:     return (uint32_t)AP_PHYS | 0xc;
    case IGD_PCI_BAR2 + 4: return (uint32_t)(AP_PHYS >> 32);
    default:               return 0;
    }
}
uint16_t pci_cfg_r16(const struct pci_dev *d, unsigned off)
{
    cfg_reads++;
    if (off == IGD_PCI_GGC) return 3 << IGD_GGC_GGMS_SHIFT;
    return off == 0x44 ? (uint16_t)power_state : (uint16_t)(pci_cfg_r32(d, off & ~3u) >> (8 * (off & 2)));
}
uint8_t pci_cfg_r8(const struct pci_dev *d, unsigned off) { cfg_reads++; return off == IGD_PCI_IRQ_LINE ? 11 : 0; }
unsigned pci_find_cap(const struct pci_dev *d, unsigned id, unsigned after) { return id == IGD_PCI_CAP_PM ? 0x40 : 0; }

static enum iommu_state remap_state;
static bool remap_announced;
enum iommu_state iommu_translation(unsigned segment, uint8_t bus, uint8_t devfn)
{
    remap_announced = !segment && !bus && devfn == 2 << 3 && strstr(klog, "read DMA remapping state of 00:02.0") != NULL;
    return remap_state;
}

/* everything that would change the device */
void pci_cfg_w8(const struct pci_dev *d, unsigned off, uint8_t v) { writes++; }
void pci_cfg_w16(const struct pci_dev *d, unsigned off, uint16_t v) { writes++; }
void pci_cfg_w32(const struct pci_dev *d, unsigned off, uint32_t v) { writes++; }
void pci_enable(const struct pci_dev *d) { writes++; }
bool pci_bar(const struct pci_dev *d, unsigned n, struct pci_bar *out) { writes++; return false; }
void *pci_map_bar(const struct pci_dev *d, unsigned n, int cache, struct pci_bar *out) { writes++; return NULL; }
int  pci_irq_request(const struct pci_dev *d, void (*h)(void *), void *arg) { writes++; return -1; }
void *dma_alloc(size_t size, size_t align, unsigned flags, uint64_t *phys) { writes++; return NULL; }

/* ---- scenarios ---- */

static void set(uint32_t reg, uint32_t v) { *(uint32_t *)(mmio + reg) = v; }
static void protect(uint32_t from, uint32_t len, int prot)
{
    if (mprotect(mmio + from, len, prot)) { perror("mprotect"); exit(1); }
}

/* A firmware screen on pipe A */
static void machine(void)
{
    protect(0, IGD_MMIO_SIZE, PROT_READ | PROT_WRITE);
    memset(mmio, 0, IGD_MMIO_SIZE);
    gpu = (struct pci_dev){ .devfn = 2 << 3, .vendor = IGD_PCI_VENDOR, .device = 0x4C8B, .class = 3 };
    bfb = (struct boot_fb){ .addr = AP_PHYS + SURF, .width = W, .height = H, .pitch = PITCH, .bpp = 32,
                            .red_shift = 16, .green_shift = 8, .owner_valid = true, .owner_devfn = 2 << 3 };
    cmd = IGD_PCI_CMD_MEMORY | IGD_PCI_CMD_MASTER;
    power_state = 0;
    remap_state = IOMMU_OFF;
    set(IGD_PWR_WELL_CTL1, IGD_PWR_WELL_STATE(IGD_PW_INDEX_PIPE_A));
    set(IGD_PWR_WELL_CTL2, 0);
    set(IGD_TRANS_CONF(0), IGD_TRANS_ENABLE);
    set(IGD_PIPE_SRC(0), (W - 1) << 16 | (H - 1));
    set(IGD_PLANE_CTL(0), IGD_PLANE_ENABLE | IGD_PLANE_FMT_XRGB8888);
    set(IGD_PLANE_STRIDE(0), PITCH / 64);
    set(IGD_PLANE_SURF(0), SURF);
    for (uint32_t i = 0; i < PAGES; i++) {
        uint64_t e = (STOLEN + SURF + i * 4096ull) | IGD_PTE_PRESENT;
        memcpy(mmio + IGD_GGTT_OFFSET + (SURF / 4096 + i) * 8, &e, 8);
    }
    cfg_reads = maps = writes = 0;
    klog[0] = 0;
}

static bool no_pipes;                           /* every pipe register page without access */

/* Registers and GTT read-only from here on */
static void arm(void)
{
    protect(0, IGD_MMIO_SIZE, PROT_READ);
    if (!no_pipes) return;
    protect(0x60000, HOST_PAGE, PROT_NONE);
    protect(0x68000, HOST_PAGE, PROT_NONE);
    protect(0x70000, HOST_PAGE, PROT_NONE);
}

static void run(void)
{
    arm();
    CHECK(intel_igd_open() == NULL);                                    /* the firmware's screen stays */
    CHECK(writes == 0);
}

#define SAID(s) (strstr(klog, s) != NULL)

/* The dump asks for one run per boot: each scenario runs in a child of its own */
static void scenario(const char *name, void (*fn)(void))
{
    SECTION(name);
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) {
        test_checks = test_failures = 0;
        machine();
        fn();
        _exit(test_failures != 0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));                   /* a signal: a write or a forbidden read */
}

static void firmware_screen(void)
{
    run();
    CHECK(SAID("memory space on, bus master on"));
    CHECK(SAID("power well of pipe A: on") && SAID("power well of pipe B: off") && !SAID("pipe B\n"));
    CHECK(SAID("PLANE_SURF [0x7019c] = 0x00100000"));
    CHECK(SAID("same geometry"));
    CHECK(SAID("BAR2 + PLANE_SURF (aperture address)"));
    CHECK(SAID("2025 of 2025 entries present; physically contiguous for the first 2025"));
    CHECK(SAID("nothing was written") && maps == 1 && mapped == IGD_MMIO_SIZE);
    CHECK(SAID("DMA remapping (VT-d) for 00:02.0: off") && remap_announced);
}

/* The dump takes over nothing, so it runs whatever the state is, and says which */
static void remapping_on(void)
{
    remap_state = IOMMU_ON;
    run();
    CHECK(SAID("DMA remapping (VT-d) for 00:02.0: on") && SAID("same geometry") && SAID("done:"));
}

static void stolen_address(void)
{
    bfb.addr = STOLEN + SURF;
    run();
    CHECK(SAID("= the memory behind PLANE_SURF"));
}

static void other_address(void)
{
    bfb.addr = 0xc0000000ull;
    run();
    CHECK(SAID("MATCHES NEITHER"));
}

static void wells_off(void)
{
    set(IGD_PWR_WELL_CTL1, 0);
    no_pipes = true;
    run();
    CHECK(SAID("skipped pipe A: its power well is off") && SAID("skipped pipe C"));
    CHECK(SAID("done:"));
}

static void all_ones(void)
{
    set(IGD_PWR_WELL_CTL2, 0xffffffffu);
    no_pipes = true;
    run();
    CHECK(SAID("reads as all ones"));
}

static void memory_off(void)
{
    cmd = IGD_PCI_CMD_MASTER;
    run();
    CHECK(SAID("memory space OFF") && SAID("skipped all registers: memory space is off") && !maps);
}

static void asleep(void)
{
    power_state = 3;
    run();
    CHECK(SAID("not in D0") && !maps);
}

static void other_vendor(void)
{
    gpu.vendor = 0x1234;
    run();
    CHECK(SAID("not an Intel GPU: nothing read") && !maps && !cfg_reads);
}

/* An Alder Lake id: the driver does not list it, the dump reads pipe A and the table */
static void unlisted_newer(void)
{
    gpu.device = 0x4680;
    set(IGD_PWR_WELL_CTL1, 0);                  /* its wells are numbered differently: they are only printed */
    run();
    CHECK(SAID("does not list this chip (5th generation or newer)") && mapped == IGD_MMIO_SIZE);
    CHECK(SAID("PLANE_SURF [0x7019c] = 0x00100000") && !SAID("pipe B") && !SAID("interrupt control"));
    CHECK(SAID("2025 of 2025 entries present") && SAID("done:"));
}

/* A Haswell id: 4 MB of BAR0, so only the registers in its lower half, and nothing of the table */
static void unlisted_older(void)
{
    gpu.device = 0x0412;
    protect(IGD_MMIO_SIZE_OLDER, IGD_MMIO_SIZE - IGD_MMIO_SIZE_OLDER, PROT_NONE);
    mprotect(mmio, IGD_MMIO_SIZE_OLDER, PROT_READ);
    CHECK(intel_igd_open() == NULL && writes == 0);
    CHECK(mapped == IGD_MMIO_SIZE_OLDER && SAID("PLANE_SURF [0x7019c] = 0x00100000"));
    CHECK(SAID("laid out differently") && !SAID("GTT entries 2") && SAID("done:"));
}

static void unlisted_no_display(void)
{
    gpu.device = 0x0f31;                        /* Bay Trail */
    run();
    CHECK(SAID("older or Atom") && !maps && SAID("done:"));
}

static void unlisted_screen_elsewhere(void)
{
    gpu.device = 0x4680;
    bfb.owner_bus = 1;
    run();
    CHECK(SAID("its pipes may be off") && !maps);
    CHECK(SAID("done:"));
}

/* A machine that stops at a read: the log already names it */
static void hang(void)
{
    int fds[2];
    CHECK(pipe(fds) == 0);
    pid_t pid = fork();
    if (!pid) {
        close(fds[0]);
        echo_fd = fds[1];
        arm();
        protect(0x70000, HOST_PAGE, PROT_NONE);
        freopen("/dev/null", "w", stderr);
        intel_igd_open();
        _exit(0);
    }
    close(fds[1]);
    static char out[64 * 1024];
    size_t n = 0;
    for (ssize_t got; n < sizeof(out) - 1 && (got = read(fds[0], out + n, sizeof(out) - 1 - n)) > 0; ) n += (size_t)got;
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(!(WIFEXITED(status) && !WEXITSTATUS(status)));
    char *last = out;
    for (char *p = out; (p = strstr(p + 1, "[igd-dump]")) != NULL; ) last = p;
    CHECK(strstr(last, "step ") && strstr(last, "read transcoder (0x70008"));
}

int main(void)
{
    mmio = mmap(NULL, IGD_MMIO_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mmio == MAP_FAILED) { perror("mmap"); return 1; }
    scenario("firmware screen", firmware_screen);
    scenario("DMA remapping on", remapping_on);
    scenario("boot framebuffer is the stolen memory", stolen_address);
    scenario("boot framebuffer elsewhere", other_address);
    scenario("power wells off", wells_off);
    scenario("device reads as all ones", all_ones);
    scenario("memory space off", memory_off);
    scenario("device not in D0", asleep);
    scenario("another vendor's device", other_vendor);
    scenario("a newer chip that is not listed", unlisted_newer);
    scenario("an older chip that is not listed", unlisted_older);
    scenario("a chip whose display is elsewhere", unlisted_no_display);
    scenario("not listed, and the screen is not on it", unlisted_screen_elsewhere);
    scenario("hang at a read", hang);
    return test_end("dump_test");
}
