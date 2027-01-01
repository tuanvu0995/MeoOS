/* QEMU "virt" machine: addresses and interrupt numbers */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#include "hal.h"        /* mmio_read8/16/32, mmio_write8/16/32 (arch.h), KERNEL_VA_OFFSET */

/* Where the kernel reaches the device whose registers are at the physical address pa */
#define DEVICE(pa)     ((uintptr_t)(pa) + KERNEL_HIGH_BASE)     /* arch.h: the first gigabyte is in the upper half */

#define GICD_BASE      DEVICE(0x08000000)
#define GICC_BASE      DEVICE(0x08010000)      /* GICv2 CPU interface */
#define GICR_BASE      DEVICE(0x080a0000)      /* GICv3 redistributors: one per core, GICR_STRIDE apart */
#define GICR_STRIDE    0x20000u
#define UART0_BASE     DEVICE(0x09000000)
#define RTC_BASE       DEVICE(0x09010000)      /* PL031 real-time clock */
#define FWCFG_BASE     DEVICE(0x09020000)
#define VIRTIO_BASE    DEVICE(0x0a000000)      /* 32 virtio-mmio slots, 0x200 bytes each */
#define VIRTIO_SLOTS   32
#define DTB_ADDR       0x40000000u      /* QEMU puts the device tree at the start of RAM */

#define IRQ_IPI        0                /* SGI 0: interrupt from another core (reschedule, smp_call_others) */
#define IRQ_TIMER_VIRT 27               /* PPI 11: virtual timer, one per core */
#define IRQ_UART0      33               /* SPI 1 */
#define IRQ_VIRTIO0     48               /* SPI 16 + slot: one interrupt per virtio-mmio slot */

/* QEMU fw_cfg, memory mapped: 16-bit selector and 64-bit DMA address registers are big-endian */
static inline void    fwcfg_select(uint16_t sel) { mmio_write16(FWCFG_BASE + 8, __builtin_bswap16(sel)); }
static inline uint8_t fwcfg_read8(void)          { return mmio_read8(FWCFG_BASE); }
static inline void    fwcfg_dma(uint64_t addr)
{
    mmio_write32(FWCFG_BASE + 16, __builtin_bswap32((uint32_t)(addr >> 32)));
    mmio_write32(FWCFG_BASE + 20, __builtin_bswap32((uint32_t)addr));         /* writing the low half starts the transfer */
}

/* implemented in soc/qemu-virt */
void uart_init(void);
void uart_putc_raw(char c);
void uart_isr(void);
void gic_init(void);                    /* boot core: distributor and its own CPU interface */
void gic_cpu_init(void);                /* on each core: its CPU interface (and redistributor), IPI and timer interrupt */
void gic_enable(unsigned irq);          /* a PPI/SGI number enables it for the calling core only */
void gic_send_ipi(int cpu, uint64_t mpidr);
void timer_start(void);
void timer_enable(bool on);             /* the calling core's tick */
void timer_oneshot(uint64_t us);       /* in place of the tick; 0: nothing */
void timer_ack(void);
uint64_t timer_now_us(void);
uint32_t gic_ack(void);                 /* what the controller reports; the interrupt number is the low 10 bits */
void gic_eoi(uint32_t ack);
void virtio_mmio_isr(unsigned irq);    /* drivers/bus/virtio_mmio.c */
void platform_irq_enable(unsigned irq);
void pci_intx_dispatch(unsigned irq);   /* pci_host.c: a GIC interrupt that may be a PCI INTx line */
