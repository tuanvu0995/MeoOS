/* QEMU "q35" PC: ports, interrupt lines and how the shared drivers reach fw_cfg and PCI */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "arch.h"

#define COM1_PORT   0x3f8
#define IRQ_TIMER   0                   /* PIT channel 0 */
#define IRQ_COM1    4

/* QEMU fw_cfg through I/O ports: selector 0x510 (little-endian), data 0x511, DMA address 0x514 (big-endian) */
/* Under a hypervisor only: on a PC these ports belong to nobody or to something else, and are left alone */
static inline bool under_hypervisor(void)
{
    uint32_t r[4];
    cpuid(1, 0, r);
    return r[2] >> 31;
}
static inline void    fwcfg_select(uint16_t sel) { if (under_hypervisor()) outw(0x510, sel); }
static inline uint8_t fwcfg_read8(void)          { return under_hypervisor() ? inb(0x511) : 0; }
static inline void    fwcfg_dma(uint64_t addr)
{
    if (!under_hypervisor()) return;
    outl(0x514, __builtin_bswap32((uint32_t)(addr >> 32)));
    outl(0x518, __builtin_bswap32((uint32_t)addr));         /* writing the low half starts the transfer */
}

/* implemented in soc/qemu-pc */
void uart_init(void);
void cpu_clock_init(unsigned core);        /* cpuclock.c */
void uart_putc_raw(char c);
void uart_isr(void);
void lapic_eoi(void);
bool lapic_ready(void);                 /* the boot processor's is in use */
bool lapic_x2(void);
uint32_t lapic_id(void);
void lapic_send(uint32_t apic_id, uint32_t command);
void lapic_secondary_init(void);
void lapic_secondary_tick(bool on);
void lapic_oneshot(uint64_t us);
void lapic_init(void);                  /* platform_init(): enable the boot processor's */
bool lapic_timer_start(void);
/* platform_irq() lines of message-signalled interrupts: above the 8259's, below VEC_IPI (arch.h) */
#define MSI_LINE0   16
#define MSI_LINES   16
void lapic_msi_irq(unsigned irq);
bool dmar_irq_remapping(void);          /* dmar.c: a remapping unit has interrupt remapping on */
void bootcon_putc(char c);
void dmar_report(void);
void acpi_power_init(void);                 /* acpi_power.c */
const char *acpi_power_off(void);
void acpi_reset(void);
uint8_t acpi_century_register(void);        /* for cmos_rtc.c; 0: none */
void acpi_battery_init(const uint8_t *dsdt, uint32_t len);    /* acpi_battery.c */
void acpi_battery_start(void);              /* once tasks run: the polling task */
struct battery;                             /* acpi_ec.h */
/* The SMC's word on a Mac's battery, AC (1, 0, -1) and lid (1 open, 0 closed, -1); from then on the SMBus is left
 * alone. */
void acpi_battery_from_smc(const struct battery *b, int ac, int lid);
void sensors_init(const uint8_t *dsdt, uint32_t len);         /* sensors.c */
void sensors_start(void);                   /* once tasks run: the polling task */
void bootcon_last_words(void);
void bootcon_take(void);                /* the log takes the screen back from the desktop */
void lapic_stop(void);
void platform_listing_wait(void);           /* platform.c: before a restart, a power-off or a kexec */
int  cmd_kexec(struct tty *t, int argc, char **argv);
