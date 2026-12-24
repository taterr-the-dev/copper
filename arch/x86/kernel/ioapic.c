#include <kernel/acpi.h>
#include <kernel/console.h>
#include <kernel/ioapic.h>
#include <kernel/spinlock.h>
#include <kernel/vm.h>

extern void put_u64(uint64_t v);

#define IOAPIC_VA_BASE 0xFFFFFF0000030000ULL
#define IOAPIC_REG_SEL 0x00
#define IOAPIC_REG_WIN 0x10
#define IOAPIC_REG_ID 0x00
#define IOAPIC_REG_VER 0x01
#define IOAPIC_REG_REDTBL 0x10
#define IOAPIC_MASKED (1u << 16)
#define IOAPIC_ACTIVE_LOW (1u << 13)
#define IOAPIC_LEVEL (1u << 15)

struct ioapic {
    volatile uint32_t *sel;
    volatile uint32_t *win;
    uint32_t gsi_base;
    uint32_t pins;
    spinlock_t lock;
};

static struct ioapic ioapics[ACPI_MAX_IOAPICS];
static int ioapic_count;
static int ioapic_ready;

static uint32_t ioapic_read_locked(struct ioapic *io, uint32_t reg) {
    *io->sel = reg;
    return *io->win;
}

static void ioapic_write_locked(struct ioapic *io, uint32_t reg, uint32_t val) {
    *io->sel = reg;
    *io->win = val;
}

int ioapic_init(void) {
    ioapic_count = 0;
    ioapic_ready = 0;
    int n = acpi.ioapic_count;
    if (n > ACPI_MAX_IOAPICS)
        n = ACPI_MAX_IOAPICS;
    for (int i = 0; i < n; i++) {
        uint64_t phys = acpi.ioapic_addresses[i];
        if (!phys)
            continue;
        uint64_t offset = phys & 0xFFFULL;
        uint64_t va = IOAPIC_VA_BASE + (uint64_t)ioapic_count * 0x1000ULL;
        vm_map_kernel_shared(va, phys & ~0xFFFULL, 0x1B);
        struct ioapic *io = &ioapics[ioapic_count];
        io->sel = (volatile uint32_t *)(va + offset + IOAPIC_REG_SEL);
        io->win = (volatile uint32_t *)(va + offset + IOAPIC_REG_WIN);
        io->gsi_base = acpi.ioapic_gsi_bases[i];
        spinlock_init(&io->lock);

        uint64_t flags;
        spin_lock_irqsave(&io->lock, &flags);
        uint32_t ver = ioapic_read_locked(io, IOAPIC_REG_VER);
        uint32_t id = ioapic_read_locked(io, IOAPIC_REG_ID) >> 24;
        io->pins = ((ver >> 16) & 0xFF) + 1;
        for (uint32_t pin = 0; pin < io->pins; pin++) {
            uint32_t reg = IOAPIC_REG_REDTBL + pin * 2;
            ioapic_write_locked(io, reg + 1, 0);
            ioapic_write_locked(io, reg, IOAPIC_MASKED);
        }
        spin_unlock_irqrestore(&io->lock, flags);

        con_puts("[IOAPIC] id=");
        put_u64(id);
        con_puts(" gsi=");
        put_u64(io->gsi_base);
        con_puts(" pins=");
        put_u64(io->pins);
        con_puts("\n");
        ioapic_count++;
    }
    if (!ioapic_count) {
        con_puts("[IOAPIC] none found, using legacy PIC\n");
        return 0;
    }
    ioapic_ready = 1;
    return ioapic_count;
}

int ioapic_active(void) {
    return ioapic_ready;
}

uint32_t ioapic_gsi_for_irq(uint32_t irq) {
    for (int i = 0; i < acpi.irq_override_count; i++) {
        struct acpi_irq_override *o = &acpi.irq_overrides[i];
        if (o->bus == 0 && o->source == irq)
            return o->gsi;
    }
    return irq;
}

static struct ioapic *ioapic_for_irq(uint32_t irq, uint32_t *reg_out) {
    uint32_t gsi = ioapic_gsi_for_irq(irq);
    for (int i = 0; i < ioapic_count; i++) {
        struct ioapic *io = &ioapics[i];
        if (gsi >= io->gsi_base && gsi - io->gsi_base < io->pins) {
            *reg_out = IOAPIC_REG_REDTBL + (gsi - io->gsi_base) * 2;
            return io;
        }
    }
    return NULL;
}

int ioapic_route_irq(uint32_t irq, uint8_t vector, uint32_t cpu,
                     int active_low, int level, int masked) {
    if (!ioapic_ready || cpu >= (uint32_t)acpi.cpu_count)
        return -1;
    uint32_t reg = 0;
    struct ioapic *io = ioapic_for_irq(irq, &reg);
    if (!io)
        return -1;
    uint32_t low = vector;
    if (active_low)
        low |= IOAPIC_ACTIVE_LOW;
    if (level)
        low |= IOAPIC_LEVEL;
    if (masked)
        low |= IOAPIC_MASKED;
    uint32_t high = (uint32_t)acpi.cpu_apic_ids[cpu] << 24;
    uint64_t flags;
    spin_lock_irqsave(&io->lock, &flags);
    uint32_t prev = ioapic_read_locked(io, reg);
    ioapic_write_locked(io, reg, prev | IOAPIC_MASKED);
    ioapic_write_locked(io, reg + 1, high);
    ioapic_write_locked(io, reg, low);
    spin_unlock_irqrestore(&io->lock, flags);
    return 0;
}

int ioapic_mask_irq(uint32_t irq) {
    if (!ioapic_ready)
        return -1;
    uint32_t reg = 0;
    struct ioapic *io = ioapic_for_irq(irq, &reg);
    if (!io)
        return -1;
    uint64_t flags;
    spin_lock_irqsave(&io->lock, &flags);
    uint32_t low = ioapic_read_locked(io, reg);
    ioapic_write_locked(io, reg, low | IOAPIC_MASKED);
    spin_unlock_irqrestore(&io->lock, flags);
    return 0;
}

int ioapic_set_affinity_irq(uint32_t irq, uint32_t cpu) {
    if (!ioapic_ready || cpu >= (uint32_t)acpi.cpu_count)
        return -1;
    uint32_t reg = 0;
    struct ioapic *io = ioapic_for_irq(irq, &reg);
    if (!io)
        return -1;
    uint32_t high = (uint32_t)acpi.cpu_apic_ids[cpu] << 24;
    uint64_t flags;
    spin_lock_irqsave(&io->lock, &flags);
    ioapic_write_locked(io, reg + 1, high);
    spin_unlock_irqrestore(&io->lock, flags);
    return 0;
}
