/* x86-64 address space layout (also included by start.S; the linker script repeats KERNEL_VMA).
 *
 *   0x0000000000000000 - 0x00007fffffffffff   lower half: nothing mapped by the kernel; it is for user processes
 *   0xffff800000000000 + physical address     direct map: usable RAM and device memory (DMAP_BASE)
 *   0xffffffff80000000 + offset in the image  the kernel image, wherever the boot loader put it (KERNEL_VMA)
 *
 * The image may sit at any 2 MB aligned physical address below 4 GB; x86_kernel_phys records it. */
#pragma once
#define KERNEL_VMA  0xffffffff80000000
#define DMAP_BASE   0xffff800000000000
#define MB_LOAD     0x200000            /* where a Multiboot loader puts the image */
