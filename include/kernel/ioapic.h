#ifndef _KERNEL_IOAPIC_H
#define _KERNEL_IOAPIC_H

#include <kernel/types.h>

int ioapic_init(void);
int ioapic_active(void);
uint32_t ioapic_gsi_for_irq(uint32_t irq);
int ioapic_route_irq(uint32_t irq, uint8_t vector, uint32_t cpu,
                     int active_low, int level, int masked);
int ioapic_mask_irq(uint32_t irq);
int ioapic_set_affinity_irq(uint32_t irq, uint32_t cpu);

#endif
