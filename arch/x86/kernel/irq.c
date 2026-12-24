#include <autoconf.h>
#include <kernel/console.h>
#include <kernel/interrupts.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/string.h>
#include <kernel/timer.h>
#ifdef CONFIG_SCHED
#include <kernel/proc.h>
#include <kernel/vm.h>
#endif
#include <kernel/acpi.h>
#include <kernel/percpu.h>
#include <kernel/smp.h>
#ifdef CONFIG_LAPIC
#include <kernel/lapic.h>
#include <kernel/ioapic.h>
#endif

extern void timer_tick(void);
extern void keyboard_irq(void);
extern uint64_t debug_syscall_ret;
extern void lapic_send_eoi(void);

void hex64(uint64_t v) {
  for (int i = 60; i >= 0; i -= 4) {
    int d = (v >> i) & 15;
    con_putc(d < 10 ? '0' + d : 'a' + d - 10);
  }
}
extern void put_u64(uint64_t v);

typedef void (*irq_handler_t)(void);
static irq_handler_t irq_handlers[16] = {0};
static uint8_t irq_affinity[16] = {0};
static uint8_t irq_active_low[16] = {0};
static uint8_t irq_level[16] = {0};
static uint8_t irq_polarity_fixed[16] = {0};
static uint8_t irq_trigger_fixed[16] = {0};

void irq_register(int irq, irq_handler_t handler) {
  if (irq >= 0 && irq < 16) {
    irq_handlers[irq] = handler;
  }
}

void irq_init(void) {
  for (int i = 0; i < 16; i++) {
    irq_affinity[i] = 0;
    irq_active_low[i] = 0;
    irq_level[i] = 0;
    irq_polarity_fixed[i] = 0;
    irq_trigger_fixed[i] = 0;
  }
  for (int i = 0; i < acpi.irq_override_count; i++) {
    struct acpi_irq_override *o = &acpi.irq_overrides[i];
    if (o->bus != 0 || o->source >= 16)
      continue;
    uint8_t pol = o->flags & 3;
    uint8_t trig = (o->flags >> 2) & 3;
    if (pol == 3) {
      irq_active_low[o->source] = 1;
      irq_polarity_fixed[o->source] = 1;
    } else if (pol == 1) {
      irq_active_low[o->source] = 0;
      irq_polarity_fixed[o->source] = 1;
    }
    if (trig == 3) {
      irq_level[o->source] = 1;
      irq_trigger_fixed[o->source] = 1;
    } else if (trig == 1) {
      irq_level[o->source] = 0;
      irq_trigger_fixed[o->source] = 1;
    }
  }
}

void irq_enable(int irq) {
  if (irq < 0 || irq >= 16)
    return;
#ifdef CONFIG_LAPIC
  if (ioapic_active() &&
      ioapic_route_irq((uint32_t)irq, (uint8_t)(32 + irq), irq_affinity[irq],
                       irq_active_low[irq], irq_level[irq], 0) == 0)
    return;
#endif
  pic_clear_mask((uint8_t)irq);
}

void irq_disable(int irq) {
  if (irq < 0 || irq >= 16)
    return;
#ifdef CONFIG_LAPIC
  if (ioapic_active() &&
      ioapic_mask_irq((uint32_t)irq) == 0)
    return;
#endif
  pic_set_mask((uint8_t)irq);
}

int irq_set_affinity(int irq, uint32_t cpu) {
  if (irq < 0 || irq >= 16 || cpu >= (uint32_t)acpi.cpu_count)
    return -1;
  irq_affinity[irq] = (uint8_t)cpu;
#ifdef CONFIG_LAPIC
  if (ioapic_active())
    return ioapic_set_affinity_irq((uint32_t)irq, cpu);
#endif
  return 0;
}

int irq_set_trigger(int irq, int active_low, int level) {
  if (irq < 0 || irq >= 16)
    return -1;
  if (!irq_polarity_fixed[irq])
    irq_active_low[irq] = active_low ? 1 : 0;
  if (!irq_trigger_fixed[irq])
    irq_level[irq] = level ? 1 : 0;
  return 0;
}

static int vector_to_signal(uint64_t vec) {
  switch (vec) {
  case 0:
  case 7:
  case 16:
  case 19:
    return SIGFPE;
  case 1:
  case 3:
    return SIGTRAP;
  case 6:
    return SIGILL;
  case 17:
    return SIGBUS;
  case 8:
  case 18:
    return 0;
  default:
    return SIGSEGV;
  }
}

static void deliver_user_exception(struct int_frame *f) {
  int sig = vector_to_signal(f->int_no);
  if (!sig || !current) {
    panic_frame(f);
    return;
  }
  uint64_t bit = 1ULL << sig;
  uint64_t old_rip = f->rip;
  __atomic_fetch_or(&current->sig_pending, bit, __ATOMIC_ACQ_REL);
  deliver_signals(f);
  if (f->rip == old_rip) {
    __atomic_fetch_and(&current->sig_pending, ~bit, __ATOMIC_ACQ_REL);
    kill_current(sig);
  }
}

void isr_handler(struct int_frame *f) {
  if (f->int_no >= 240) {
    struct percpu *pc = this_cpu();
    if (f->int_no == IPI_VEC_PING) {
      __atomic_fetch_add(&pc->ipi_rx, 1, __ATOMIC_ACQ_REL);
    } else if (f->int_no == IPI_VEC_RESCHED) {
      __atomic_fetch_add(&pc->resched, 1, __ATOMIC_ACQ_REL);
      __atomic_store_n(&pc->need_resched, 1, __ATOMIC_RELEASE);
    } else if (f->int_no == IPI_VEC_TLB) {
      tlb_service_pending();
    }
#ifdef CONFIG_LAPIC
    lapic_send_eoi();
#endif
    return;
  }

  if (f->int_no < 32) {
#ifdef CONFIG_SCHED
    if (f->int_no == 14 && current) {
      uint64_t cr2;
      __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
      if ((f->err & 1) && (f->err & 2)) {
        int cr = vm_cow_handle((uint64_t *)current->cr3, cr2);
        if (cr > 0) {
          return;
        }
        if (cr < 0) {
          if ((f->cs & 3) == 3) {
            con_puts("[OOM] PID ");
            hex64(current->pid);
            con_puts(" killed\n");
            kill_current(SIGKILL);
            return;
          }
          panic_frame(f);
        }
        if (cr == 0 && (f->cs & 3) == 0 &&
            vm_user_fixup_write(current->cr3, cr2)) {
          return;
        }
      }

      if (!(f->err & 1) && cr2 >= 0x10000 && cr2 < 0x0000800000000000ULL) {
        if (cr2 >= 0x0000700000200000ULL && cr2 < 0x0000700000300000ULL) {
          if ((f->cs & 3) == 3) {
            deliver_user_exception(f);
            return;
          }
        }

        extern int handle_file_page_fault(uint64_t addr, uint64_t err_code);
        if (handle_file_page_fault(cr2, f->err)) {
          return;
        }

        uint64_t pg = pmm_alloc();
        if (pg) {
          int mr = vm_map_if_absent((uint64_t *)current->cr3, cr2 & ~0xFFFULL, pg, 0x07);
          if (mr <= 0)
            pmm_free(pg);
          __asm__ volatile("invlpg (%0)" ::"r"(cr2) : "memory");
          if (mr >= 0)
            return;
        }
      }
      if ((f->cs & 3) == 3) {
        deliver_user_exception(f);
        return;
      }
    }

    if ((f->cs & 3) == 3) {
      deliver_user_exception(f);
      return;
    }
#endif
    panic_frame(f);
  }

  uint8_t irq = f->int_no - 32;
  if (irq == 0) {
    timer_tick();
    if (current) {
      if (f->cs & 3)
        current->utime_ticks++;
      else
        current->stime_ticks++;
    }
#ifdef CONFIG_LAPIC
    lapic_send_eoi();
#else
    timer_send_eoi();
#endif
#ifdef CONFIG_SCHED
    if (current)
      sched_tick();
#endif
#ifdef CONFIG_SCHED
    if ((f->cs & 3) == 3 && current) {
      deliver_signals(f);
    }
#endif
    return;
  }
  if (irq < 16) {
    if (irq_handlers[irq]) {
      irq_handlers[irq]();
    } else if (irq == 1) {
      keyboard_irq();
    }
    if (acpi.initialized && irq == acpi.sci_interrupt) {
        acpi_sci_handler();
    }
#ifdef CONFIG_LAPIC
    if (ioapic_active()) {
      lapic_send_eoi();
    } else {
      pic_sendEOI(irq);
      lapic_send_eoi();
    }
#else
    pic_sendEOI(irq);
#endif
  }

#ifdef CONFIG_SCHED
  if ((f->cs & 3) == 3 && current) {
    deliver_signals(f);
  }
#endif
}

void sched_preempt_check(void) {
#ifdef CONFIG_SCHED
  struct percpu *pc = this_cpu();
  if (pc && current &&
      __atomic_exchange_n(&pc->need_resched, 0, __ATOMIC_ACQ_REL)) {
    __atomic_fetch_add(&pc->preempts, 1, __ATOMIC_RELAXED);
    schedule();
  }
#endif
}
