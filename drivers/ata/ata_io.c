#include <autoconf.h>
#ifdef CONFIG_ATA
#include <drivers/io.h>
#include "ata.h"

static uint8_t ata_devhead(struct ata_device *dev)
{
    return (uint8_t)(0xE0 | (dev->slot << 4));
}

uint8_t ata_status(struct ata_channel *ch)
{
    return inb(ch->cmd_base + 7);
}

uint8_t ata_alt_status(struct ata_channel *ch)
{
    return inb(ch->ctrl_base);
}

void ata_delay400(struct ata_channel *ch)
{
    (void)ata_alt_status(ch);
    (void)ata_alt_status(ch);
    (void)ata_alt_status(ch);
    (void)ata_alt_status(ch);
}

int ata_wait_bsy(struct ata_channel *ch)
{
    for (int i = 0; i < 2000000; i++) {
        if (!(ata_status(ch) & 0x80))
            return 0;
    }
    return -1;
}

int ata_wait_drq(struct ata_channel *ch)
{
    for (int i = 0; i < 2000000; i++) {
        uint8_t s = ata_status(ch);
        if (s & 0x01)
            return -1;
        if (!(s & 0x80) && (s & 0x08))
            return 0;
    }
    return -1;
}

void ata_insw(uint16_t port, void *addr, uint32_t cnt)
{
    __asm__ volatile("cld; rep insw"
                     : "+D"(addr), "+c"(cnt)
                     : "d"(port)
                     : "memory");
}

void ata_outsw(uint16_t port, const void *addr, uint32_t cnt)
{
    __asm__ volatile("cld; rep outsw"
                     : "+S"(addr), "+c"(cnt)
                     : "d"(port)
                     : "memory");
}

int ata_identify(struct ata_channel *ch, uint8_t slot, uint16_t *id)
{
    uint16_t base = ch->cmd_base;
    if (ata_wait_bsy(ch))
        return -1;
    outb(base + 6, (uint8_t)(0xE0 | (slot << 4)));
    ata_delay400(ch);
    if (ata_wait_bsy(ch))
        return -1;
    outb(base + 1, 0);
    outb(base + 2, 0);
    outb(base + 3, 0);
    outb(base + 4, 0);
    outb(base + 5, 0);
    outb(base + 7, 0xEC);
    ata_delay400(ch);
    uint8_t s = ata_status(ch);
    if (!s || s == 0xFF)
        return -1;
    if (ata_wait_drq(ch))
        return -1;
    if (ata_status(ch) & 0x01)
        return -1;
    ata_insw(base, id, 256);
    if (id[0] & 0x8000)
        return -1;
    return 0;
}

int ata_use_lba48(struct ata_device *dev, uint64_t lba, uint32_t count)
{
    if (!dev->lba48)
        return 0;
    if (lba + count > 0x10000000ULL)
        return 1;
    return lba > 0x0FFFFFFFULL;
}

int ata_start_cmd(struct ata_device *dev, uint64_t lba, uint32_t count,
                  uint8_t cmd)
{
    struct ata_channel *ch = dev->chan;
    uint16_t base = ch->cmd_base;
    int l48 = ata_use_lba48(dev, lba, count);

    if (ata_wait_bsy(ch))
        return -1;
    uint8_t head = l48 ? (uint8_t)(0xE0 | (dev->slot << 4))
                       : (uint8_t)(ata_devhead(dev) | ((lba >> 24) & 0x0F));
    outb(base + 6, head);
    ata_delay400(ch);
    if (ata_wait_bsy(ch))
        return -1;

    if (l48) {
        outb(base + 2, (uint8_t)((count >> 8) & 0xFF));
        outb(base + 3, (uint8_t)((lba >> 24) & 0xFF));
        outb(base + 4, (uint8_t)((lba >> 32) & 0xFF));
        outb(base + 5, (uint8_t)((lba >> 40) & 0xFF));
    }
    outb(base + 2, (uint8_t)(count & 0xFF));
    outb(base + 3, (uint8_t)(lba & 0xFF));
    outb(base + 4, (uint8_t)((lba >> 8) & 0xFF));
    outb(base + 5, (uint8_t)((lba >> 16) & 0xFF));
    outb(base + 7, cmd);
    return 0;
}

int ata_set_transfer_mode(struct ata_device *dev, uint8_t mode)
{
    struct ata_channel *ch = dev->chan;
    uint16_t base = ch->cmd_base;

    if (ata_wait_bsy(ch))
        return -1;
    outb(base + 6, ata_devhead(dev));
    ata_delay400(ch);
    if (ata_wait_bsy(ch))
        return -1;
    outb(base + 1, 0x03);
    outb(base + 2, (uint8_t)(0x20 | mode));
    outb(base + 7, 0xEF);
    ata_delay400(ch);
    if (ata_wait_bsy(ch))
        return -1;
    if (ata_status(ch) & 0x21)
        return -1;
    return 0;
}
#endif
