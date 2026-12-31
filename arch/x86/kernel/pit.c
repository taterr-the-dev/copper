#include <kernel/interrupts.h>
#include <drivers/io.h>
#include <kernel/console.h>
#include <kernel/proc.h>

volatile uint64_t timer_ticks = 0;
extern void put_u64(uint64_t v);

void pit_init(uint32_t hz) {
  uint32_t div = 1193180 / hz;
  outb(0x43, 0x36);
  outb(0x40, div & 0xFF);
  outb(0x40, (div >> 8) & 0xFF);
}

void timer_tick(void) {
  struct percpu *pc = this_cpu();
  if (pc)
    __atomic_fetch_add(&pc->ticks, 1, __ATOMIC_RELAXED);
  if (pc && pc->cpu_id != 0)
    return;
  timer_ticks++;
  int woken = 0;
  uint64_t flags;
  spin_lock_irqsave(&sched_lock, &flags);
  if (current) {
    struct task *head = sched_task_head();
    struct task *t = head->next;
    while (t != head) {
      if (t->state == T_BLOCKED && t->sleep_until > 0 && timer_ticks >= t->sleep_until) {
        t->sleep_until = 0;
        sched_wake_locked(t);
        woken++;
      }
      t = t->next;
    }
  }
  spin_unlock_irqrestore(&sched_lock, flags);
  if (woken)
    sched_kick_idle();
}
