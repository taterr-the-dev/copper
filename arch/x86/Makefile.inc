SFILES += arch/x86/boot.s \
          arch/x86/isr.s \
          arch/x86/switch.s \
          arch/x86/syscall.s \
          arch/x86/smp_trampoline.s

CFILES += arch/x86/kernel/syscall.c \
          arch/x86/kernel/vm.c \
          arch/x86/kernel/gdt.c \
          arch/x86/kernel/idt.c \
          arch/x86/kernel/irq.c \
          arch/x86/kernel/timer.c \
          arch/x86/kernel/pic.c \
          arch/x86/kernel/pit.c \
          arch/x86/kernel/pmm.c \
          arch/x86/kernel/proc.c \
          arch/x86/kernel/multiboot.c \
          arch/x86/kernel/exec.c \
          arch/x86/kernel/user.c \
          arch/x86/kernel/acpi_arch.c \
          arch/x86/kernel/pci.c \
          arch/x86/kernel/percpu.c \
          arch/x86/kernel/smp.c \
          arch/x86/kernel/tlb.c \
          arch/x86/kernel/arch.c \
          arch/x86/kernel/rtc.c \
          arch/x86/kernel/spinlock.c

ifeq ($(CONFIG_LAPIC),y)
    CFILES += arch/x86/kernel/lapic.c arch/x86/kernel/ioapic.c
endif
