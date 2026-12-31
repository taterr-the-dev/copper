#include <autoconf.h>
#ifdef CONFIG_ATA
#include <drivers/io.h>
#include "ata.h"

int ata_pio_transfer(struct ata_device *dev, uint64_t lba, uint32_t count,
                     void *buf, int write)
{
    struct ata_channel *ch = dev->chan;
    uint16_t base = ch->cmd_base;
    int l48 = ata_use_lba48(dev, lba, count);
    uint8_t cmd;

    if (!count || count > ATA_MAX_SECTORS)
        return -1;
    if (write)
        cmd = l48 ? 0x34 : 0x30;
    else
        cmd = l48 ? 0x24 : 0x20;
    if (ata_start_cmd(dev, lba, count, cmd))
        return -1;

    uint8_t *p = (uint8_t *)buf;
    for (uint32_t i = 0; i < count; i++) {
        if (ata_wait_drq(ch))
            return -1;
        if (write)
            ata_outsw(base, p + (size_t)i * ATA_SECTOR_SIZE, 256);
        else
            ata_insw(base, p + (size_t)i * ATA_SECTOR_SIZE, 256);
    }
    if (ata_wait_bsy(ch))
        return -1;
    if (ata_status(ch) & 0x21)
        return -1;
    return 0;
}
#endif
