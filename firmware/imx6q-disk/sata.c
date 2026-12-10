/* SPDX-License-Identifier: MIT OR Apache-2.0
 * IMX6DQRM Rev. 4 chapters 36, 53 and 54. AHCI 1.3.1 §4.
 */
#include "sata.h"

#define REG(off) (*(volatile uint32_t *)(0x02200000u + (off)))
#define GPR13 (*(volatile uint32_t *)0x020e0034u)
#define CLB ((volatile uint32_t *)AHCI_CLB_ADDR)
#define FB ((volatile uint32_t *)AHCI_FB_ADDR)
#define TABLE ((volatile uint32_t *)AHCI_TABLE_ADDR)
_Static_assert(AHCI_CLB_ADDR + 0x400u <= AHCI_FB_ADDR && AHCI_FB_ADDR + 0x100u <= AHCI_TABLE_ADDR &&
               AHCI_TABLE_ADDR + AHCI_TABLE_BYTES <= SECTOR_BUFFER_ADDR &&
               SECTOR_BUFFER_ADDR + SECTOR_SIZE <= BSS_START && BSS_START < FIRMWARE_STATE_END,
               "ROM buffers overlap");
#define CMD_ST 1u
#define CMD_FRE (1u << 4)
#define CMD_FR (1u << 14)
#define CMD_CR (1u << 15)
#define PHY_ACK (1u << 18)
#define ERROR_STATUS 0x7d800010u
#define POLLS 4000000u

static uint64_t disk_sectors;

static bool poll(unsigned offset, uint32_t mask, uint32_t expected)
{
    for (unsigned i = 0; i < POLLS; i++) {
        if ((REG(offset) & mask) == expected) {
            return true;
        }
    }
    return false;
}

static bool cr(unsigned bit, unsigned value, uint32_t *result)
{
    REG(0x178) = (1u << bit) | value;
    if (!poll(0x17c, PHY_ACK, PHY_ACK)) {
        return false;
    }
    if (result) {
        *result = REG(0x17c);
    }
    REG(0x178) = 0;
    return poll(0x17c, PHY_ACK, 0);
}

static bool phy_start(void)
{
    GPR13 |= 2;
    if (!cr(16, 0x7f3f, 0) || !cr(17, 1, 0)) {
        return false;
    }
    /* PHY reset also resets the CR interface, so it does not assert ACK. */
    REG(0x178) = 1u << 18;
    if (!poll(0x17c, PHY_ACK, 0)) {
        return false;
    }
    REG(0x178) = 0;
    if (!cr(16, 0x2003, 0)) {
        return false;
    }
    for (unsigned i = 0; i < 4096; i++) {
        uint32_t status;
        if (!cr(19, 0, &status)) {
            return false;
        }
        if (status & 2) {
            return true;
        }
    }
    return false;
}

static bool ata_read(unsigned cmd, uint64_t lba, unsigned sectors, uint8_t *buf)
{
    uint32_t bytes = sectors * SECTOR_SIZE;
    uintptr_t address = (uintptr_t)buf;
    if (!sectors || sectors > 128 || (address & 1) ||
        address < 0x10000000u || address > 0x50000000u - bytes ||
        !poll(0x120, 0x88, 0)) {
        return false;
    }
    for (unsigned i = 0; i < 36; i++) {
        TABLE[i] = 0;
    }
    for (unsigned i = 0; i < 8; i++) {
        CLB[i] = 0;
    }
    CLB[0] = (1u << 16) | 5;
    CLB[2] = (uintptr_t)TABLE;
    TABLE[0] = 0x8027 | (cmd << 16);
    TABLE[1] = (lba & 0xffffff) | (cmd == 0xec ? 0 : 0x40000000u);
    TABLE[2] = (lba >> 24) & 0xffffff;
    TABLE[3] = cmd == 0xec ? 0 : sectors;
    TABLE[32] = address;
    TABLE[35] = bytes - 1;
    REG(0x110) = UINT32_MAX;
    REG(0x08) = 1;
    __asm__ volatile ("dmb sy" ::: "memory");
    REG(0x138) = 1;
    if (!poll(0x138, 1, 0)) {
        return false;
    }
    __asm__ volatile ("dmb sy" ::: "memory");
    return !(REG(0x110) & ERROR_STATUS) && !(REG(0x120) & 1) &&
           CLB[1] == bytes;
}

const char *sata_start(uint64_t *capacity)
{
    if (!phy_start()) {
        return "phy";
    }
    if ((REG(0x128) & 15) != 3) {
        return "no-media";
    }
    REG(0x04) = 0x80000001;
    if (!poll(0x04, 1, 0)) {
        return "reset";
    }
    for (unsigned i = 0; i < 64; i++) {
        FB[i] = 0;
    }
    REG(0x100) = (uintptr_t)CLB;
    REG(0x108) = (uintptr_t)FB;
    REG(0x118) = CMD_FRE | CMD_ST;
    if (!poll(0x118, CMD_FR | CMD_CR, CMD_FR | CMD_CR) ||
        !ata_read(0xec, 0, 1, SECTOR_BUFFER)) {
        return "identify";
    }
    const uint8_t *id = SECTOR_BUFFER;
    if (!(id[167] & 4)) {
        return "addressing";
    }
    disk_sectors = 0;
    for (unsigned i = 0; i < 8; i++) {
        disk_sectors |= (uint64_t)id[200 + i] << (i * 8);
    }
    if (!disk_sectors || disk_sectors > (UINT64_C(1) << 48)) {
        return "capacity";
    }
    *capacity = disk_sectors;
    return 0;
}

bool sata_read(uint64_t lba, unsigned sectors, uint8_t *buffer)
{
    return lba < disk_sectors && sectors <= disk_sectors - lba &&
           ata_read(0x25, lba, sectors, buffer);
}

bool sata_stop(void)
{
    REG(0x118) = CMD_FRE;
    if (!poll(0x118, CMD_CR, 0)) {
        return false;
    }
    REG(0x118) = 0;
    if (!poll(0x118, CMD_FR, 0)) {
        return false;
    }
    REG(0x110) = UINT32_MAX;
    REG(0x08) = 1;
    return true;
}
