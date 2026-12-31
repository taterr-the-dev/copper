#include <autoconf.h>
#ifdef CONFIG_ATA
#include <drivers/ata.h>
#include <drivers/blkdev.h>
#include <kernel/console.h>
#include <kernel/string.h>
#include "ata.h"

static struct ata_controller ata_ctrl;
static struct ata_channel ata_chans[ATA_MAX_CHANNELS];
static struct ata_device ata_devs[ATA_MAX_DRIVES];
static int ata_count;
static char ata_names[ATA_MAX_DRIVES][8];

static int ata_transfer_sectors(struct ata_device *dev, uint64_t lba,
                                uint32_t count, void *buf, int write)
{
    if (dev->dma && count > 1)
        return ata_dma_transfer(dev, lba, count, buf, write);
    return ata_pio_transfer(dev, lba, count, buf, write);
}

static int ata_read(struct blkdev *d, uint64_t off, void *buf, size_t len)
{
    struct ata_device *dev = d->priv;
    uint64_t s = off / ATA_SECTOR_SIZE;
    size_t o = off % ATA_SECTOR_SIZE;
    size_t done = 0;
    uint8_t *out = buf;
    uint64_t fl;
    int ret = 0;

    spin_lock_irqsave(&dev->chan->lock, &fl);
    while (done < len) {
        if (o) {
            uint8_t tmp[ATA_SECTOR_SIZE];
            if (ata_transfer_sectors(dev, s, 1, tmp, 0)) {
                ret = -1;
                break;
            }
            size_t c = ATA_SECTOR_SIZE - o;
            if (c > len - done)
                c = len - done;
            memcpy(out + done, tmp + o, c);
            done += c;
            s++;
            o = 0;
        } else if (len - done >= ATA_SECTOR_SIZE) {
            uint32_t n = (uint32_t)((len - done) / ATA_SECTOR_SIZE);
            if (n > ATA_MAX_SECTORS)
                n = ATA_MAX_SECTORS;
            if (ata_transfer_sectors(dev, s, n, out + done, 0)) {
                ret = -1;
                break;
            }
            done += (size_t)n * ATA_SECTOR_SIZE;
            s += n;
        } else {
            uint8_t tmp[ATA_SECTOR_SIZE];
            if (ata_transfer_sectors(dev, s, 1, tmp, 0)) {
                ret = -1;
                break;
            }
            size_t c = len - done;
            memcpy(out + done, tmp, c);
            done += c;
        }
    }
    spin_unlock_irqrestore(&dev->chan->lock, fl);
    return ret;
}

static int ata_write(struct blkdev *d, uint64_t off, const void *buf, size_t len)
{
    struct ata_device *dev = d->priv;
    uint64_t s = off / ATA_SECTOR_SIZE;
    size_t o = off % ATA_SECTOR_SIZE;
    size_t done = 0;
    const uint8_t *in = buf;
    uint64_t fl;
    int ret = 0;

    spin_lock_irqsave(&dev->chan->lock, &fl);
    while (done < len) {
        if (o) {
            uint8_t tmp[ATA_SECTOR_SIZE];
            if (ata_transfer_sectors(dev, s, 1, tmp, 0)) {
                ret = -1;
                break;
            }
            size_t c = ATA_SECTOR_SIZE - o;
            if (c > len - done)
                c = len - done;
            memcpy(tmp + o, in + done, c);
            if (ata_transfer_sectors(dev, s, 1, tmp, 1)) {
                ret = -1;
                break;
            }
            done += c;
            s++;
            o = 0;
        } else if (len - done >= ATA_SECTOR_SIZE) {
            uint32_t n = (uint32_t)((len - done) / ATA_SECTOR_SIZE);
            if (n > ATA_MAX_SECTORS)
                n = ATA_MAX_SECTORS;
            if (ata_transfer_sectors(dev, s, n, (void *)(in + done), 1)) {
                ret = -1;
                break;
            }
            done += (size_t)n * ATA_SECTOR_SIZE;
            s += n;
        } else {
            uint8_t tmp[ATA_SECTOR_SIZE];
            if (ata_transfer_sectors(dev, s, 1, tmp, 0)) {
                ret = -1;
                break;
            }
            size_t c = len - done;
            memcpy(tmp, in + done, c);
            if (ata_transfer_sectors(dev, s, 1, tmp, 1)) {
                ret = -1;
                break;
            }
            done += c;
        }
    }
    spin_unlock_irqrestore(&dev->chan->lock, fl);
    return ret;
}

static void ata_parse_model(const uint16_t *id, char *out)
{
    int len = 0;
    for (int i = 0; i < 20; i++) {
        uint16_t w = id[27 + i];
        out[len++] = (char)(w >> 8);
        out[len++] = (char)(w & 0xFF);
    }
    out[len] = 0;
    while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == 0))
        out[--len] = 0;
}

int ata_init(void)
{
    memset(&ata_ctrl, 0, sizeof(ata_ctrl));
    memset(ata_chans, 0, sizeof(ata_chans));
    memset(ata_devs, 0, sizeof(ata_devs));
    ata_count = 0;

    if (ata_pci_discover(&ata_ctrl)) {
        ata_ctrl.cmd_base[0] = 0x1F0;
        ata_ctrl.ctrl_base[0] = 0x3F6;
        ata_ctrl.irq[0] = 14;
        ata_ctrl.cmd_base[1] = 0x170;
        ata_ctrl.ctrl_base[1] = 0x376;
        ata_ctrl.irq[1] = 15;
    }

    for (int c = 0; c < ATA_MAX_CHANNELS; c++) {
        struct ata_channel *ch = &ata_chans[c];
        ch->index = c;
        ch->cmd_base = ata_ctrl.cmd_base[c];
        ch->ctrl_base = ata_ctrl.ctrl_base[c];
        ch->bm_base = ata_ctrl.bm_base ? (uint16_t)(ata_ctrl.bm_base + c * 8) : 0;
        ch->irq = ata_ctrl.irq[c];
        spinlock_init(&ch->lock);
        if (!ch->cmd_base)
            continue;
        if (ata_ctrl.bm_base)
            ata_dma_init(ch);

        for (int slot = 0; slot < 2; slot++) {
            uint16_t id[256];
            if (ata_identify(ch, (uint8_t)slot, id))
                continue;
            if (ata_count >= ATA_MAX_DRIVES)
                break;

            struct ata_device *dev = &ata_devs[ata_count];
            dev->chan = ch;
            dev->slot = (uint8_t)slot;
            uint64_t lba28 = (uint64_t)id[60] | ((uint64_t)id[61] << 16);
            uint64_t lba48 = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
                             ((uint64_t)id[102] << 32) |
                             ((uint64_t)id[103] << 48);
            if ((id[83] & (1 << 10)) && (id[86] & (1 << 10)) && lba48) {
                dev->lba48 = 1;
                dev->sectors = lba48;
            } else {
                dev->sectors = lba28;
            }
            if (!dev->sectors)
                continue;

            uint16_t mwdma = id[63];
            if (ch->dma && (id[49] & (1 << 8))) {
                int mode = -1;
                if (mwdma & (1 << 2))
                    mode = 2;
                else if (mwdma & (1 << 1))
                    mode = 1;
                else if (mwdma & 1)
                    mode = 0;
                if (mode >= 0 && ata_set_transfer_mode(dev, (uint8_t)mode) == 0)
                    dev->dma = 1;
            }

            ata_names[ata_count][0] = 'a';
            ata_names[ata_count][1] = 't';
            ata_names[ata_count][2] = 'a';
            ata_names[ata_count][3] = (char)('0' + ata_count);
            ata_names[ata_count][4] = 0;
            dev->blk.name = ata_names[ata_count];
            dev->blk.size = dev->sectors * ATA_SECTOR_SIZE;
            dev->blk.block_size = ATA_SECTOR_SIZE;
            dev->blk.read = ata_read;
            dev->blk.write = ata_write;
            dev->blk.priv = dev;
            char model[41];
            ata_parse_model(id, model);
            blkdev_register(&dev->blk);
            con_puts("[ATA] Found drive ");
            con_puts(dev->blk.name);
            if (model[0]) {
                con_puts(" (");
                con_puts(model);
                con_puts(")");
            }
            con_puts(dev->dma ? " DMA\n" : " PIO\n");
            blkdev_scan_partitions(&dev->blk);
            ata_count++;
        }
    }

    if (ata_count == 0) {
        con_puts("[ATA] No drives found.\n");
        return -1;
    }
    return 0;
}
#endif
