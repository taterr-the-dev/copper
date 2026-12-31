#include <kernel/smp.h>
#include <kernel/acpi.h>
#include <kernel/console.h>
#include <kernel/string.h>
#include <drivers/io.h>
#include <kernel/gdt.h>
#include <kernel/percpu.h>
#include <kernel/lapic.h>
#include <kernel/proc.h>
#include <kernel/arch.h>
#include <kernel/pmm.h>

extern uint8_t trampoline_start;
extern uint8_t trampoline_end;
extern char off_cpu_id[];
extern char off_stack[];
extern char off_cr3[];
extern void put_u64(uint64_t v);
extern volatile uint32_t *lapic;

#define TRAMP_PHYS 0x7000ULL

volatile uint32_t ap_started = 0;
volatile uint64_t smp_online_mask = 1;

int smp_cpu_online(uint32_t cpu) {
    if (cpu >= MAX_CPUS)
        return 0;
    return (__atomic_load_n(&smp_online_mask, __ATOMIC_ACQUIRE) >> cpu) & 1u;
}

uint32_t smp_online_count(void) {
    uint64_t m = __atomic_load_n(&smp_online_mask, __ATOMIC_ACQUIRE);
    uint32_t n = 0;
    while (m) {
        n += m & 1u;
        m >>= 1;
    }
    return n;
}

void smp_mark_online(uint32_t cpu) {
    if (cpu < MAX_CPUS)
        __atomic_fetch_or(&smp_online_mask, 1ULL << cpu, __ATOMIC_ACQ_REL);
}

void smp_send_ipi(uint32_t cpu, uint8_t vector) {
    if (cpu >= (uint32_t)acpi.cpu_count || cpu >= MAX_CPUS)
        return;
    if (!smp_cpu_online(cpu))
        return;
    if (cpu == percpu_cpu_id())
        return;
    lapic_send_ipi(acpi.cpu_apic_ids[cpu], vector);
}

void smp_ipi_selftest(void) {
    uint32_t count = (uint32_t)acpi.cpu_count;
    if (count > MAX_CPUS)
        count = MAX_CPUS;
    for (uint32_t c = 1; c < count; c++) {
        if (!smp_cpu_online(c))
            continue;
        struct percpu *pc = percpu_get_area(c);
        if (!pc)
            continue;
        uint32_t before = __atomic_load_n(&pc->ipi_rx, __ATOMIC_ACQUIRE);
        uint32_t got = 0;
        for (int i = 0; i < 4; i++) {
            smp_send_ipi(c, IPI_VEC_PING);
            for (uint32_t spin = 0; spin < 2000000; spin++) {
                got = __atomic_load_n(&pc->ipi_rx, __ATOMIC_ACQUIRE) - before;
                if (got >= (uint32_t)i + 1)
                    break;
                __asm__ volatile("pause");
            }
        }
        con_puts("[IPI] ping cpu ");
        put_u64(c);
        con_puts(": ");
        put_u64(got);
        con_puts("/4\n");
    }
    if (count > 1) {
        uint32_t ok = tlb_selftest(32);
        con_puts("[TLB] shootdown stress: ");
        put_u64(ok);
        con_puts("\n");
    }
}

static inline uint32_t lap_read(uint32_t r) { return lapic[r >> 2]; }
static inline void lap_write(uint32_t r, uint32_t v) { lapic[r >> 2] = v; }

static void lap_wait(void) {
    for (volatile int i = 0; i < 1000000; i++)
        if (!(lap_read(0x300) & (1 << 12))) return;
}

static void ap_lapic_init(void) {
    lap_write(0xF0, 0x1FF);
    lap_write(0x320, 0x10000);
    lap_write(0x330, 0x10000);
    lap_write(0x340, 0x10000);
    lap_write(0x350, 0x10000);
    lap_write(0x360, 0x10000);
    lap_write(0x370, 0x10000);
    lap_write(0x80, 0);
}

static volatile uint64_t smp_test_mask;
static volatile int smp_test_stop;

static void smp_test_thread(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&smp_test_stop, __ATOMIC_ACQUIRE)) {
        uint32_t cpu = percpu_cpu_id();
        if (cpu)
            __atomic_fetch_or(&smp_test_mask, 1ULL << cpu, __ATOMIC_ACQ_REL);
        yield();
    }
    kthread_exit();
}

static void smp_tick_selftest(void) {
    extern volatile uint64_t timer_ticks;
    uint64_t want = 0;
    for (uint32_t c = 1; c < MAX_CPUS; c++)
        if (smp_cpu_online(c))
            want |= 1ULL << c;
    if (!want)
        return;
    for (int i = 0; i < 6; i++)
        kthread_create(smp_test_thread, 0, "smp-test");
    uint64_t start = __atomic_load_n(&timer_ticks, __ATOMIC_ACQUIRE);
    while (__atomic_load_n(&timer_ticks, __ATOMIC_ACQUIRE) < start + 100) {
        if ((__atomic_load_n(&smp_test_mask, __ATOMIC_ACQUIRE) & want) == want)
            break;
        __asm__ volatile("pause");
    }
    __atomic_store_n(&smp_test_stop, 1, __ATOMIC_RELEASE);
    uint64_t mask = __atomic_load_n(&smp_test_mask, __ATOMIC_ACQUIRE);
    con_puts("[SMP] AP run:");
    for (uint32_t c = 1; c < MAX_CPUS; c++) {
        if (!(want & (1ULL << c)))
            continue;
        con_puts(" ");
        put_u64(c);
        con_puts((mask & (1ULL << c)) ? "+" : "-");
    }
    con_puts("\n");
    for (uint32_t c = 0; c < MAX_CPUS; c++) {
        if (!smp_cpu_online(c))
            continue;
        struct percpu *pc = percpu_get_area(c);
        con_puts("[SMP] ticks cpu ");
        put_u64(c);
        con_puts("=");
        put_u64(pc ? __atomic_load_n(&pc->ticks, __ATOMIC_ACQUIRE) : 0);
        con_puts(" r=");
        put_u64(pc ? __atomic_load_n(&pc->resched, __ATOMIC_ACQUIRE) : 0);
        con_puts(" p=");
        put_u64(pc ? __atomic_load_n(&pc->preempts, __ATOMIC_ACQUIRE) : 0);
        con_puts("\n");
    }
}

void smp_ap_c_entry(uint32_t cpu_id) {
    __asm__ volatile("cli");
    extern void gdt_init_cpu(uint32_t cpu_id);
    extern void idt_init(void);
    gdt_init_cpu(cpu_id);
    idt_init();
    arch_init_fpu();
    ap_lapic_init();
    extern struct percpu *percpu_get_area(uint32_t cpu_id);
    struct percpu *my_percpu = percpu_get_area(cpu_id);
    if (my_percpu) {
        my_percpu->self = my_percpu;
        my_percpu->cpu_id = cpu_id;
        my_percpu->apic_id = lapic ? (lapic[0x20 >> 2] >> 24) : 0;
        uint64_t ap_cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(ap_cr3));
        my_percpu->active_cr3 = ap_cr3 & ~0xFFFULL;
        uint64_t gs_base = (uint64_t)my_percpu;
        uint32_t lo = (uint32_t)(gs_base & 0xFFFFFFFF);
        uint32_t hi = (uint32_t)(gs_base >> 32);
        __asm__ volatile("wrmsr" :: "c"(0xC0000101), "a"(lo), "d"(hi));
    }
    extern void syscall_init(void);
    syscall_init();
    sched_init_cpu(cpu_id);
    lapic_timer_start_ap();
    con_puts("[SMP] CPU ");
    put_u64(cpu_id);
    con_puts(" online.\n");
    smp_mark_online(cpu_id);
    ap_started = cpu_id;
    __asm__ volatile("sti");
    for (;;) {
        schedule();
        __asm__ volatile("hlt");
    }
}

void smp_init(void) {
    con_puts("[SMP] Initializing...\n");
    size_t n = &trampoline_end - &trampoline_start;
    memcpy(phys_to_virt(TRAMP_PHYS), &trampoline_start, n);
    uint64_t *pml4 = (uint64_t *)phys_to_virt(0x8000);
    uint64_t *pdpt = (uint64_t *)phys_to_virt(0x9000);
    uint64_t *pd   = (uint64_t *)phys_to_virt(0xA000);
    memset(pml4, 0, 4096);
    memset(pdpt, 0, 4096);
    memset(pd,   0, 4096);
    pml4[0] = 0x9000 | 3;
    pml4[256] = 0x9000 | 3;
    pdpt[0] = 0xA000 | 3;
    pd[0]   = 0x0000 | 0x83;
    uint64_t kcr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(kcr3));
    for (uint32_t i = 1; i < (uint32_t)acpi.cpu_count; i++) {
        uint32_t apic = acpi.cpu_apic_ids[i];
        *(volatile uint32_t *)phys_to_virt(TRAMP_PHYS + (uintptr_t)off_cpu_id) = i;
        *(volatile uint64_t *)phys_to_virt(TRAMP_PHYS + (uintptr_t)off_stack)  = gdt_get_ap_stack(i);
        *(volatile uint64_t *)phys_to_virt(TRAMP_PHYS + (uintptr_t)off_cr3)    = kcr3;
        ap_started = 0;
        lap_write(0x310, apic << 24);
        lap_write(0x300, 0x00004500);
        lap_wait();
        for (volatile int j = 0; j < 1000000; j++);
        lap_write(0x310, apic << 24);
        lap_write(0x300, 0x00008500);
        lap_wait();
        for (volatile int j = 0; j < 1000000; j++);
        for (int s = 0; s < 2; s++) {
            lap_write(0x310, apic << 24);
            lap_write(0x300, 0x00000607);
            lap_wait();
            for (volatile int j = 0; j < 20000; j++);
        }

        for (volatile int j = 0; j < 50000000; j++)
            if (ap_started == i) break;

        if (ap_started != i) {
                con_puts("[SMP] Failed to start CPU ");
                put_u64(i);
                con_puts("\n");
            }
    }
    smp_ipi_selftest();
    smp_tick_selftest();
    con_puts("[SMP] done.\n");
}
