#ifndef _KERNEL_LAPIC_H
#define _KERNEL_LAPIC_H
#include <kernel/types.h>
void lapic_init(void);
void lapic_timer_init(void);
void lapic_timer_start_ap(void);
void lapic_send_eoi(void);
uint32_t lapic_id(void);
void lapic_send_ipi(uint32_t apic_id, uint8_t vector);
#endif
