#include <autoconf.h>
#include <kernel/console.h>
#include <kernel/msr.h>
#include <kernel/vm.h>
#include <kernel/pmm.h>
#include <drivers/io.h>
#include <kernel/acpi.h>

#define LAPIC_BASE_MSR 0x1B
#define LAPIC_BASE_ADDR 0xFEE00000ULL
#define LAPIC_VA 0xFFFFFF0000000000ULL

#define LAPIC_ID       0x020
#define LAPIC_EOI      0x0B0
#define LAPIC_SPURIOUS 0x0F0

#define LAPIC_LVT_TIMER   0x320
#define LAPIC_TIMER_INIT  0x380
#define LAPIC_TIMER_DIV   0x3E0

#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360

#define LAPIC_TIMER_CURR  0x390

extern void put_u64(uint64_t v);

volatile uint32_t *lapic = NULL;
uint32_t lapic_timer_period = 0;

static inline uint32_t lapic_read(uint32_t reg) {
  return lapic[reg >> 2];
}

static inline void lapic_write(uint32_t reg, uint32_t val) {
  lapic[reg >> 2] = val;
}

void lapic_init(void) {
    uint64_t apic_base = rdmsr(LAPIC_BASE_MSR);
    apic_base |= (1ULL << 11);
    wrmsr(LAPIC_BASE_MSR, apic_base);
    uint64_t lapic_phys = acpi.lapic_address ? acpi.lapic_address : LAPIC_BASE_ADDR;
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    vm_map_kernel_shared(LAPIC_VA, lapic_phys, 0x1B);
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
    lapic = (volatile uint32_t *)LAPIC_VA;
    uint32_t spurious = lapic_read(LAPIC_SPURIOUS);
    spurious |= (1 << 8);
    spurious |= 0xFF;
    lapic_write(LAPIC_SPURIOUS, spurious);
    lapic_write(LAPIC_LVT_LINT0, 0x700);
    lapic_write(LAPIC_LVT_LINT1, 0x10000);
    con_puts("[LAPIC] Initialized and enabled.\n");
}

void lapic_timer_init(void) {
  extern void arch_tsc_calibrate(uint64_t, uint64_t);
  extern uint64_t arch_tsc_boot(void);
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t t0 = ((uint64_t)hi << 32) | lo;
  arch_tsc_boot();
  outb(0x61, (inb(0x61) & ~0x02) | 0x01);
  outb(0x43, 0xB0);
  outb(0x42, 11931 & 0xFF);
  outb(0x42, (11931 >> 8) & 0xFF);
  lapic_write(LAPIC_TIMER_DIV, 0x03);
  lapic_write(LAPIC_LVT_TIMER, 0x20);
  lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFF);
  while (!(inb(0x61) & 0x20));
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t t1 = ((uint64_t)hi << 32) | lo;
  arch_tsc_calibrate(t1 - t0, 10000);
  uint32_t elapsed = 0xFFFFFFFF - lapic_read(LAPIC_TIMER_CURR);
  lapic_timer_period = elapsed;
  lapic_write(LAPIC_LVT_TIMER, 0x20020);
  lapic_write(LAPIC_TIMER_INIT, elapsed);
  con_puts("[LAPIC] Timer calibrated and started.\n");
}

void lapic_timer_start_ap(void) {
  if (!lapic || !lapic_timer_period)
    return;
  lapic_write(LAPIC_TIMER_DIV, 0x03);
  lapic_write(LAPIC_LVT_TIMER, 0x20020);
  lapic_write(LAPIC_TIMER_INIT, lapic_timer_period);
}

void lapic_send_eoi(void) {
  if (lapic) {
    lapic_write(LAPIC_EOI, 0);
  }
}

uint32_t lapic_id(void) {
  if (!lapic)
    return 0;
  return lapic_read(LAPIC_ID) >> 24;
}

void lapic_send_ipi(uint32_t apic_id, uint8_t vector) {
  if (!lapic)
    return;
  lapic_write(0x310, apic_id << 24);
  lapic_write(0x300, (uint32_t)vector | 0x4000);
  for (uint32_t i = 0; i < 100000; i++) {
    if (!(lapic_read(0x300) & (1u << 12)))
      return;
    __asm__ volatile("pause");
  }
}
