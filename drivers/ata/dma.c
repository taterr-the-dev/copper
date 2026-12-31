#include <autoconf.h>
#ifdef CONFIG_ATA
#include <drivers/io.h>
#include <kernel/pmm.h>
#include <kernel/string.h>
#include "ata.h"

#define ATA_DMA_BOUNCE_ORDER 4

struct ata_prd {
    uint32_t addr;
    uint32_t ctrl;
} __attribute__((packed));

int ata_dma_init(struct ata_channel *ch)
{
    if (!ch->bm_base)
        return -1;
    uint64_t bounce = pmm_alloc_order(ATA_DMA_BOUNCE_ORDER);
    if (!bounce)
        return -1;
    uint64_t prdt = pmm_alloc();
    if (!prdt) {
        pmm_free_order(bounce, ATA_DMA_BOUNCE_ORDER);
        return -1;
    }
    ch->dma_buf = (uint8_t *)phys_to_virt(bounce);
    ch->dma_phys = bounce;
    ch->prdt = (uint32_t *)phys_to_virt(prdt);
    ch->prdt_phys = prdt;
    memset(ch->prdt, 0, 4096);
    outb(ch->bm_base + 0, 0);
    outb(ch->bm_base + 2, 0x06);
    ch->dma = 1;
    return 0;
}

int ata_dma_transfer(struct ata_device *dev, uint64_t lba, uint32_t count,
                     void *buf, int write)
{
    struct ata_channel *ch = dev->chan;
    uint16_t bm = ch->bm_base;
    if (!ch->dma || !dev->dma || !bm || !count || count > ATA_MAX_SECTORS)
        return -1;

    uint32_t len = count * ATA_SECTOR_SIZE;
    uint8_t *bounce = ch->dma_buf;
    if (write)
        memcpy(bounce, buf, len);

    struct ata_prd *prd = (struct ata_prd *)ch->prdt;
    prd[0].addr = (uint32_t)ch->dma_phys;
    prd[0].ctrl = (len == 65536 ? 0u : (len & 0xFFFFu)) | 0x80000000u;
    __sync_synchronize();

    outb(bm + 0, 0);
    outb(bm + 2, 0x06);
    outl(bm + 4, (uint32_t)ch->prdt_phys);
    __sync_synchronize();

    int l48 = ata_use_lba48(dev, lba, count);
    uint8_t cmd;
    if (write)
        cmd = l48 ? 0x35 : 0xCA;
    else
        cmd = l48 ? 0x25 : 0xC8;
    if (ata_start_cmd(dev, lba, count, cmd)) {
        outb(bm + 0, 0);
        outb(bm + 2, 0x06);
        return -1;
    }

    uint8_t dir = write ? 0x00 : 0x08;
    outb(bm + 0, dir);
    __sync_synchronize();
    outb(bm + 0, (uint8_t)(dir | 0x01));

    int failed = 1;
    for (uint32_t i = 0; i < 500000; i++) {
        uint8_t s = inb(bm + 2);
        if (s & 0x02) {
            failed = 1;
            break;
        }
        if (!(s & 0x01)) {
            failed = 0;
            break;
        }
    }
    outb(bm + 0, 0);
    if (failed) {
        outb(bm + 2, 0x06);
        return -1;
    }
    if (ata_wait_bsy(ch)) {
        outb(bm + 2, 0x06);
        return -1;
    }
    uint8_t st = ata_status(ch);
    outb(bm + 2, 0x06);
    if (st & 0x21)
        return -1;
    __sync_synchronize();
    if (!write)
        memcpy(buf, bounce, len);
    return 0;
}
#endif
