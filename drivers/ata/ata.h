#ifndef _DRIVERS_ATA_ATA_H
#define _DRIVERS_ATA_ATA_H

#include <drivers/blkdev.h>
#include <kernel/spinlock.h>
#include <kernel/types.h>

#define ATA_MAX_CHANNELS 2
#define ATA_MAX_DRIVES 4
#define ATA_SECTOR_SIZE 512
#define ATA_MAX_SECTORS 128

struct ata_controller {
    int present;
    uint16_t cmd_base[ATA_MAX_CHANNELS];
    uint16_t ctrl_base[ATA_MAX_CHANNELS];
    uint8_t irq[ATA_MAX_CHANNELS];
    uint16_t bm_base;
};

struct ata_channel {
    int index;
    uint16_t cmd_base;
    uint16_t ctrl_base;
    uint16_t bm_base;
    uint8_t irq;
    spinlock_t lock __attribute__((aligned(64)));
    uint8_t *dma_buf;
    uint64_t dma_phys;
    uint32_t *prdt;
    uint64_t prdt_phys;
    int dma;
};

struct ata_device {
    struct blkdev blk;
    struct ata_channel *chan;
    uint8_t slot;
    uint8_t lba48;
    uint64_t sectors;
    int dma;
};

int ata_pci_discover(struct ata_controller *ctrl);
int ata_identify(struct ata_channel *ch, uint8_t slot, uint16_t *id);
uint8_t ata_status(struct ata_channel *ch);
uint8_t ata_alt_status(struct ata_channel *ch);
void ata_delay400(struct ata_channel *ch);
int ata_wait_bsy(struct ata_channel *ch);
int ata_wait_drq(struct ata_channel *ch);
void ata_insw(uint16_t port, void *addr, uint32_t cnt);
void ata_outsw(uint16_t port, const void *addr, uint32_t cnt);
int ata_use_lba48(struct ata_device *dev, uint64_t lba, uint32_t count);
int ata_start_cmd(struct ata_device *dev, uint64_t lba, uint32_t count,
                  uint8_t cmd);
int ata_set_transfer_mode(struct ata_device *dev, uint8_t mode);
int ata_pio_transfer(struct ata_device *dev, uint64_t lba, uint32_t count,
                     void *buf, int write);
int ata_dma_init(struct ata_channel *ch);
int ata_dma_transfer(struct ata_device *dev, uint64_t lba, uint32_t count,
                     void *buf, int write);

#endif
