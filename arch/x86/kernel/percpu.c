#include <kernel/percpu.h>
#include <kernel/pmm.h>
#include <kernel/msr.h>
#include <kernel/console.h>
#include <kernel/string.h>

static struct percpu percpu_areas[MAX_CPUS] __attribute__((aligned(16)));

_Static_assert(offsetof(struct percpu, kernel_stack) == 16, "percpu layout");
_Static_assert(offsetof(struct percpu, syscall_scratch) == 24, "percpu layout");

void percpu_init_bsp(void) {
    memset(&percpu_areas[0], 0, sizeof(struct percpu));
    percpu_areas[0].self = &percpu_areas[0];
    percpu_areas[0].cpu_id = 0;
    percpu_areas[0].apic_id = 0;
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    percpu_areas[0].active_cr3 = cr3 & ~0xFFFULL;
    wrmsr(MSR_GS_BASE, (uint64_t)&percpu_areas[0]);
    con_puts("[PERCPU] BSP per-CPU area initialized.\n");
}

struct percpu *percpu_get_area(uint32_t cpu_id) {
    if (cpu_id >= MAX_CPUS) return NULL;
    return &percpu_areas[cpu_id];
}
