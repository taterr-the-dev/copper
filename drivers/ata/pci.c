#include <autoconf.h>
#ifdef CONFIG_ATA
#include <drivers/pci.h>
#include <kernel/string.h>
#include "ata.h"

int ata_pci_discover(struct ata_controller *ctrl)
{
    memset(ctrl, 0, sizeof(*ctrl));
    for (int bus = 0; bus < 256; bus++) {
        for (int slot = 0; slot < 32; slot++) {
            for (int func = 0; func < 8; func++) {
                uint32_t id = pci_config_read32((uint8_t)bus, (uint8_t)slot,
                                                (uint8_t)func, 0x00);
                if ((id & 0xFFFF) == 0xFFFF)
                    continue;
                uint32_t cls = pci_config_read32((uint8_t)bus, (uint8_t)slot,
                                                 (uint8_t)func, 0x08);
                uint8_t class_code = (uint8_t)(cls >> 24);
                uint8_t subclass = (uint8_t)(cls >> 16);
                uint8_t prog_if = (uint8_t)(cls >> 8);
                if (class_code != 0x01 || subclass != 0x01)
                    continue;

                uint16_t cmd = pci_config_read16((uint8_t)bus, (uint8_t)slot,
                                                 (uint8_t)func, 0x04);
                cmd |= 0x05;
                pci_config_write16((uint8_t)bus, (uint8_t)slot,
                                   (uint8_t)func, 0x04, cmd);

                uint32_t bar4 = pci_config_read32((uint8_t)bus, (uint8_t)slot,
                                                  (uint8_t)func, 0x20);
                if (!(bar4 & 1))
                    bar4 = 0;
                ctrl->bm_base = bar4 ? (uint16_t)(bar4 & 0xFFFC) : 0;

                for (int c = 0; c < ATA_MAX_CHANNELS; c++) {
                    int native = (prog_if & (1 << c)) != 0;
                    if (!native) {
                        if (c == 0) {
                            ctrl->cmd_base[c] = 0x1F0;
                            ctrl->ctrl_base[c] = 0x3F6;
                            ctrl->irq[c] = 14;
                        } else {
                            ctrl->cmd_base[c] = 0x170;
                            ctrl->ctrl_base[c] = 0x376;
                            ctrl->irq[c] = 15;
                        }
                    } else {
                        uint32_t bar_cmd = pci_config_read32(
                            (uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                            0x10 + (uint32_t)c * 8);
                        uint32_t bar_ctrl = pci_config_read32(
                            (uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                            0x14 + (uint32_t)c * 8);
                        if (!(bar_cmd & 1) || !(bar_ctrl & 1))
                            continue;
                        ctrl->cmd_base[c] = (uint16_t)(bar_cmd & 0xFFF8);
                        ctrl->ctrl_base[c] = (uint16_t)(bar_ctrl & 0xFFFC);
                        ctrl->irq[c] = (uint8_t)pci_config_read16(
                            (uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x3C);
                    }
                }
                ctrl->present = 1;
                return 0;
            }
        }
    }
    return -1;
}
#endif
