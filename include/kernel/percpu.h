#ifndef _KERNEL_PERCPU_H
#define _KERNEL_PERCPU_H

#include <kernel/types.h>

struct task;

#define MAX_CPUS 64

#ifndef offsetof
#define offsetof(TYPE, MEMBER) __builtin_offsetof(TYPE, MEMBER)
#endif

struct percpu {
    struct percpu *self;
    uint32_t apic_id;
    uint32_t cpu_id;
    uint64_t kernel_stack;
    uint64_t syscall_scratch;
    struct task *current;
    struct task *idle;
    volatile uint32_t need_resched;
    volatile uint32_t preempts;
    void *gdt_ptr;
    void *tss_ptr;
    volatile uint32_t ipi_rx;
    volatile uint32_t tlb_ack;
    volatile uint32_t resched;
    uint32_t pad2;
    volatile uint64_t active_cr3;
    struct task *switch_prev;
    volatile uint64_t ticks;
};

#define percpu_read(field) \
    ({ \
        typeof(((struct percpu *)0)->field) __val; \
        __asm__ volatile("mov %%gs:%c1, %0" : "=r"(__val) : "i"(offsetof(struct percpu, field)) : "memory"); \
        __val; \
    })

#define percpu_write(field, val) \
    do { \
        typeof(((struct percpu *)0)->field) __val = (val); \
        __asm__ volatile("mov %0, %%gs:%c1" :: "r"(__val), "i"(offsetof(struct percpu, field)) : "memory"); \
    } while (0)

static inline struct percpu *this_cpu(void) {
    return percpu_read(self);
}

static inline struct task *percpu_current(void) {
    return percpu_read(current);
}

static inline uint32_t percpu_cpu_id(void) {
    return percpu_read(cpu_id);
}

static inline void percpu_set_active_cr3(uint64_t v) {
    __asm__ volatile("mov %0, %%gs:%c1" :: "r"(v), "i"(offsetof(struct percpu, active_cr3)) : "memory");
}

static inline struct task *percpu_current_ptr(struct percpu *pc) {
    return pc->current;
}

static inline void percpu_set_current(struct task *t) {
    percpu_write(current, t);
}

static inline void percpu_set_kernel_stack(uint64_t s) {
    percpu_write(kernel_stack, s);
}

void percpu_init_bsp(void);
struct percpu *percpu_get_area(uint32_t cpu_id);

#endif
