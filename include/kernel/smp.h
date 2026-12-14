#ifndef _KERNEL_SMP_H
#define _KERNEL_SMP_H
#include <kernel/types.h>

#define IPI_VEC_RESCHED 0xF0
#define IPI_VEC_TLB     0xF1
#define IPI_VEC_PING    0xF2

#define TLB_SHOOT_ALL (~0ULL)

extern volatile uint64_t smp_online_mask;

void smp_init(void);
int smp_cpu_online(uint32_t cpu);
uint32_t smp_online_count(void);
void smp_mark_online(uint32_t cpu);
void smp_send_ipi(uint32_t cpu, uint8_t vector);
void smp_ipi_selftest(void);

void tlb_shootdown(uint64_t cr3, uint64_t va);
void tlb_service_pending(void);
uint32_t tlb_selftest(uint32_t rounds);

#endif
