/* PCI / PCI Express for device drivers. The core (drivers/pci.c) is the same on every architecture; a
 * platform that has PCI supplies the small platform_pci_* hook at the end of this file.
 *
 * Rules the core keeps (drivers may rely on them):
 *   - Enumeration only reads. It never resets a device, never turns memory decoding off and never moves a
 *     BAR that the firmware assigned (a firmware framebuffer lives behind such a BAR). A BAR is sized, and
 *     assigned if the firmware left it at zero and the platform gave a window, when a driver first asks for
 *     it with pci_bar() or pci_map_bar().
 *   - The first call scans the bus and every other caller waits for it; a BAR is sized and placed in one
 *     piece. Drivers may therefore start on different cores at the same time. Each device has one driver:
 *     writes to its configuration space are not locked against each other.
 *   - All functions may be called from task context. Handlers given to pci_irq_request() run in interrupt
 *     context with interrupts off. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct pci_dev {
    uint8_t  bus, devfn;                /* devfn = device << 3 | function */
    uint16_t vendor, device;
    uint8_t  class, subclass, prog_if, revision;
    uint8_t  header;                    /* header type without the multi-function bit: 0 device, 1 bridge */
};
#define PCI_DEV(d)  ((d)->devfn >> 3)
#define PCI_FN(d)   ((d)->devfn & 7)

/* Registers of a device's configuration space that more than one driver reads */
#define PCI_SUBSYSTEM_VENDOR    0x2c
#define PCI_SUBSYSTEM_ID        0x2e

/* ---- finding devices ---- */
#define PCI_ANY (-1)
struct pci_match { int vendor, device, class, subclass, prog_if; };     /* PCI_ANY in a field matches everything */
/* The nth (0, 1, ...) device that matches, in bus order; NULL when there are no more.
 * Examples: { 0x8086, PCI_ANY, 0x03, PCI_ANY, PCI_ANY } an Intel display controller;
 *           { PCI_ANY, PCI_ANY, 0x0c, 0x03, 0x30 } an xHCI controller. */
const struct pci_dev *pci_find(const struct pci_match *m, unsigned nth);
const struct pci_dev *pci_at(unsigned bus, unsigned dev, unsigned fn);  /* by address, e.g. 00:02.0; NULL if absent */
unsigned pci_count(void);                                               /* devices found */
const struct pci_dev *pci_get(unsigned i);                              /* 0 .. pci_count() - 1 */

/* ---- configuration space: any offset, 0-255 always, 256-4095 when the platform has ECAM (else reads give
 * all ones and writes are dropped) ---- */
uint8_t  pci_cfg_r8(const struct pci_dev *d, unsigned off);
uint16_t pci_cfg_r16(const struct pci_dev *d, unsigned off);
uint32_t pci_cfg_r32(const struct pci_dev *d, unsigned off);
void     pci_cfg_w8(const struct pci_dev *d, unsigned off, uint8_t v);
void     pci_cfg_w16(const struct pci_dev *d, unsigned off, uint16_t v);
void     pci_cfg_w32(const struct pci_dev *d, unsigned off, uint32_t v);
/* Offset of a capability, or 0. 'after' continues a search (0 = from the start). */
unsigned pci_find_cap(const struct pci_dev *d, unsigned id, unsigned after);
unsigned pci_find_ext_cap(const struct pci_dev *d, unsigned id, unsigned after);    /* needs ECAM */

/* ---- base address registers ---- */
enum { PCI_BAR_IO = 1, PCI_BAR_64 = 2, PCI_BAR_PREFETCH = 4 };
struct pci_bar { uint64_t addr, size; unsigned flags; };
/* Describe BAR n (0-5). False if it is not implemented, is the upper half of a 64-bit BAR, or could not be
 * assigned. Sizing writes to the BAR for an instant, so only the driver of the device should call this. */
bool  pci_bar(const struct pci_dev *d, unsigned n, struct pci_bar *out);
/* Map a memory BAR and return a pointer to it; NULL on failure. 'cache' is IO_UNCACHED (registers) or
 * IO_WRITE_COMBINE (a framebuffer or aperture), see arch_map_io() in hal.h. */
void *pci_map_bar(const struct pci_dev *d, unsigned n, int cache, struct pci_bar *out);
/* Map the first 'size' bytes of a memory BAR uncached, where the firmware put it: nothing is written to the
 * configuration space, for a device that runs already. NULL if the firmware left the BAR empty or decoding off. */
void *pci_map_firmware_bar(const struct pci_dev *d, unsigned n, size_t size);
/* Turn on memory decoding and bus mastering (DMA). A driver calls this before it touches its BARs. */
void  pci_enable(const struct pci_dev *d);
/* The two halves, for a device that the firmware may have left running: clear bus mastering, enable memory
 * decoding, stop the device, give it new DMA addresses, and only then allow bus mastering again. */
void  pci_enable_memory(const struct pci_dev *d);
void  pci_set_master(const struct pci_dev *d, bool on);
bool  pci_in_use(const struct pci_dev *d);         /* a driver took it: it let it master the bus, or stops it at the end */

/* ---- stopping ----
 * Before the machine is powered off, restarted by hand or handed to another kernel, no device may still write to
 * memory. A driver whose device needs more than losing bus mastering registers one hook when it takes the
 * function. The hook may run with interrupts off: it does not sleep or take a lock, and every wait in it is
 * bounded. True: the device has no DMA left. */
typedef bool (*pci_stop_fn)(const struct pci_dev *d);
void  pci_set_stop(const struct pci_dev *d, pci_stop_fn stop);
/* Run the hook of every function that has one or that this system let master the bus, then switch bus mastering
 * off and read it back. What the firmware enabled and no driver touched is left alone. False: something did not
 * stop. */
bool  pci_stop_all(void);

/* ---- interrupts ----
 * Two calls; a driver that can live with either tries the message first. Both return a negative number if the
 * interrupt cannot be had (the driver polls). MSI-X is Planned.
 *
 * pci_irq_request(): the legacy INTx line. Level triggered and shared: the handler checks its own device.
 *
 * pci_msi_request(): one message-signalled interrupt, not shared. It is edge triggered: the handler has to
 * clear every cause it was raised for, or no other follows. 0, or negative if the function or the platform has
 * no MSI. pci_msi_release() turns it off again and forgets the handler; it takes no lock and does not sleep,
 * and pci_stop_all() does it for every function before a kexec. */
enum { PCI_IRQ_INTX = 0, PCI_IRQ_MSI = 1 };         /* which one a driver got */
int  pci_irq_request(const struct pci_dev *d, void (*handler)(void *arg), void *arg);
int  pci_msi_request(const struct pci_dev *d, void (*handler)(void *arg), void *arg);
void pci_msi_release(const struct pci_dev *d);

/* ---- memory for DMA (drivers/dma.c) ----
 * Physically contiguous, zeroed, aligned to 'align' (a power of two, e.g. 64 or 4096). *phys receives the
 * address to give to the device. DMA_BELOW_4G asks for memory a 32-bit device can reach. No IOMMU is used. */
enum { DMA_BELOW_4G = 1 };
void *dma_alloc(size_t size, size_t align, unsigned flags, uint64_t *phys);
void  dma_free(void *p);

/* ---- platform hook (soc/<soc>/): how this machine reaches PCI ----
 * x86_64: I/O ports 0xCF8/0xCFC or ECAM from the ACPI MCFG table; interrupts through the PIC or APIC.
 * ARM64:  ECAM base, bus range and memory window from the device tree; interrupts through the GIC. */
struct pci_host {
    /* Configuration space. Either 'ecam' (a mapped pointer to the ECAM area of bus_start: 1 MB per bus), or
     * the two functions (32-bit aligned access to offsets 0-255), or both. */
    uintptr_t ecam;
    uint32_t (*cfg_read)(unsigned bus, unsigned devfn, unsigned off);
    void     (*cfg_write)(unsigned bus, unsigned devfn, unsigned off, uint32_t v);
    uint8_t   bus_start, bus_end;       /* buses to scan, inclusive */
    /* Where to place memory BARs that the firmware left unassigned; mem_size 0 = never assign */
    uint64_t  mem_base, mem_size;
};
bool platform_pci_host(struct pci_host *h);     /* false: this machine has no PCI */
/* Deliver the device's legacy INTx line to handler. 0, or negative if the line cannot be routed. */
int  platform_pci_intx(const struct pci_dev *d, void (*handler)(void *arg), void *arg);
/* Allocate a message-signalled interrupt for handler: *addr and *data are what the core writes into the
 * device's MSI registers. 0, or negative if the platform has no MSI. platform_pci_msi_free() takes data. */
int  platform_pci_msi(void (*handler)(void *arg), void *arg, uint64_t *addr, uint32_t *data);
void platform_pci_msi_free(uint32_t data);
