/* The first C code on x86-64: it runs at the address the boot loader put the image at, before the kernel's
 * page tables exist. This file is compiled position independent (arch.mk) and must stay free of absolute
 * addresses: no pointers in initialised data, no calls into the rest of the kernel. The build checks that. */
#pragma GCC visibility push(hidden)
#include <stdint.h>
#include "layout.h"

#define PTE_P   1ull
#define PTE_W   2ull
#define PTE_PS  (1ull << 7)

extern uint64_t boot_pml4[512], boot_pdpt_low[512], boot_pd_low[4 * 512], boot_pdpt_kernel[512], boot_pd_kernel[512];
extern uint8_t _start[], _end[];
extern uint64_t x86_kernel_phys;

/* Build the tables start64 switches to and return the root. Everything is writable and executable here;
 * mmu_init() sets the protections once the memory map is known.
 *   KERNEL_VMA       the image, at 'phys'
 *   DMAP_BASE        the first 4 GB of physical memory (enough to reach the loader's data)
 *   0                the same 4 GB, so that the code that loads the new root keeps running; removed by mmu_init() */
uint64_t *early_paging(uint64_t phys)
{
    for (uint64_t i = 0; i < 4 * 512; i++) boot_pd_low[i] = (i << 21) | PTE_P | PTE_W | PTE_PS;
    for (uint64_t i = 0; i < 4; i++) boot_pdpt_low[i] = (uint64_t)&boot_pd_low[i * 512] | PTE_P | PTE_W;
    uint64_t n = ((uint64_t)(_end - _start) + 0x1fffff) >> 21;
    for (uint64_t i = 0; i < n && i < 512; i++) boot_pd_kernel[i] = (phys + (i << 21)) | PTE_P | PTE_W | PTE_PS;
    boot_pdpt_kernel[(KERNEL_VMA >> 30) & 511] = (uint64_t)boot_pd_kernel | PTE_P | PTE_W;
    boot_pml4[0] = (uint64_t)boot_pdpt_low | PTE_P | PTE_W;
    boot_pml4[(DMAP_BASE >> 39) & 511] = (uint64_t)boot_pdpt_low | PTE_P | PTE_W;
    boot_pml4[(KERNEL_VMA >> 39) & 511] = (uint64_t)boot_pdpt_kernel | PTE_P | PTE_W;
    x86_kernel_phys = phys;
    return boot_pml4;
}
