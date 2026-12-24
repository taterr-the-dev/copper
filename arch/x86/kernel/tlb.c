#include <kernel/smp.h>
#include <kernel/percpu.h>
#include <kernel/spinlock.h>

static spinlock_t tlb_lock = SPINLOCK_INIT;
static volatile uint32_t tlb_seq;
static volatile uint64_t tlb_va;
static volatile uint64_t tlb_cr3;

static inline uint64_t tlb_read_cr3(void) {
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3 & ~0xFFFULL;
}

static inline void tlb_flush_local(uint64_t cr3, uint64_t va) {
    if (tlb_read_cr3() != cr3)
        return;
    if (va == TLB_SHOOT_ALL) {
        __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    } else {
        __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
    }
}

void tlb_service_pending(void) {
    struct percpu *pc = this_cpu();
    uint32_t seq = __atomic_load_n(&tlb_seq, __ATOMIC_ACQUIRE);
    if (!seq)
        return;
    if (__atomic_load_n(&pc->tlb_ack, __ATOMIC_RELAXED) == seq)
        return;
    uint64_t va = __atomic_load_n(&tlb_va, __ATOMIC_RELAXED);
    uint64_t cr3 = __atomic_load_n(&tlb_cr3, __ATOMIC_RELAXED);
    tlb_flush_local(cr3, va);
    __atomic_store_n(&pc->tlb_ack, seq, __ATOMIC_RELEASE);
}

void tlb_shootdown(uint64_t cr3, uint64_t va) {
    uint64_t flags = irq_save();
    cr3 &= ~0xFFFULL;
    if (va != TLB_SHOOT_ALL)
        va &= ~0xFFFULL;

    uint32_t me = this_cpu()->cpu_id;
    uint64_t mask = __atomic_load_n(&smp_online_mask, __ATOMIC_ACQUIRE) & ~(1ULL << me);
    uint64_t targets = 0;
    for (uint32_t c = 0; c < MAX_CPUS; c++) {
        if (!(mask & (1ULL << c)))
            continue;
        struct percpu *d = percpu_get_area(c);
        if (d && __atomic_load_n(&d->active_cr3, __ATOMIC_ACQUIRE) == cr3)
            targets |= 1ULL << c;
    }

    while (!spin_trylock(&tlb_lock)) {
        tlb_service_pending();
        __builtin_ia32_pause();
    }

    tlb_flush_local(cr3, va);
    if (!targets) {
        spin_unlock(&tlb_lock);
        irq_restore(flags);
        return;
    }

    __atomic_store_n(&tlb_va, va, __ATOMIC_RELAXED);
    __atomic_store_n(&tlb_cr3, cr3, __ATOMIC_RELAXED);
    uint32_t seq = __atomic_add_fetch(&tlb_seq, 1, __ATOMIC_ACQ_REL);

    for (uint32_t c = 0; c < MAX_CPUS; c++)
        if (targets & (1ULL << c))
            smp_send_ipi(c, IPI_VEC_TLB);

    for (uint64_t spin = 0; spin < (1ULL << 32); spin++) {
        uint32_t pending = 0;
        for (uint32_t c = 0; c < MAX_CPUS; c++) {
            if (!(targets & (1ULL << c)))
                continue;
            struct percpu *pc = percpu_get_area(c);
            if (!pc || __atomic_load_n(&pc->tlb_ack, __ATOMIC_ACQUIRE) != seq)
                pending = 1;
        }
        if (!pending)
            break;
        __builtin_ia32_pause();
    }

    spin_unlock(&tlb_lock);
    irq_restore(flags);
}

uint32_t tlb_selftest(uint32_t rounds) {
    uint64_t cr3 = tlb_read_cr3();
    uint32_t me = this_cpu()->cpu_id;
    uint64_t mask = __atomic_load_n(&smp_online_mask, __ATOMIC_ACQUIRE) & ~(1ULL << me);
    uint32_t targets = 0;
    for (uint32_t c = 0; c < MAX_CPUS; c++) {
        if (!(mask & (1ULL << c)))
            continue;
        struct percpu *d = percpu_get_area(c);
        if (d && __atomic_load_n(&d->active_cr3, __ATOMIC_ACQUIRE) == cr3)
            targets |= 1ULL << c;
    }
    if (!targets)
        return 0;
    for (uint32_t round = 0; round < rounds; round++) {
        uint32_t before[MAX_CPUS];
        for (uint32_t c = 0; c < MAX_CPUS; c++) {
            if (!(targets & (1ULL << c)))
                continue;
            struct percpu *d = percpu_get_area(c);
            before[c] = __atomic_load_n(&d->tlb_ack, __ATOMIC_ACQUIRE);
        }
        tlb_shootdown(cr3, 0x400000ULL + ((uint64_t)round << 12));
        for (uint32_t c = 0; c < MAX_CPUS; c++) {
            if (!(targets & (1ULL << c)))
                continue;
            struct percpu *d = percpu_get_area(c);
            if (__atomic_load_n(&d->tlb_ack, __ATOMIC_ACQUIRE) == before[c])
                return 0;
        }
    }
    return 1;
}
