/* Stand-in for arch/<arch>/arch.h in host tests that include hal.h for its types. Nothing here is called. */
#pragma once
typedef unsigned long irq_state_t;
static inline irq_state_t arch_irq_mask(void) { return 0; }
static inline void arch_irq_unmask(irq_state_t f) { (void)f; }
static inline int  arch_irq_flags_on(irq_state_t f) { return (int)f; }
static inline int  arch_irq_enabled(void) { return 1; }
static inline void arch_irq_on(void) { }
