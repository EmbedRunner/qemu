/* SPDX-License-Identifier: MIT OR Apache-2.0
 * ROM RAM layout from the 128 MiB boundary of DDR (0x18000000) up. Plain
 * defines only, so reset.S can include it too. rom.ld places the BSS at
 * BSS_START and asserts it ends by 0x1800a000; the stack grows down from
 * FIRMWARE_STATE_END.
 */
#ifndef IMX6Q_DISK_LAYOUT_H
#define IMX6Q_DISK_LAYOUT_H
#ifdef __ASSEMBLER__
#define LAYOUT_U(x) x
#else
#define LAYOUT_U(x) x##u
#endif
#define AHCI_CLB_ADDR LAYOUT_U(0x18000000)      /* command list, 1 KiB */
#define AHCI_FB_ADDR LAYOUT_U(0x18001000)       /* received FIS area, 256 bytes */
#define AHCI_TABLE_ADDR LAYOUT_U(0x18001100)    /* command table and PRDT */
#define AHCI_TABLE_BYTES LAYOUT_U(0x100)
#define SECTOR_BUFFER_ADDR LAYOUT_U(0x18002000) /* one-sector bounce buffer */
#define BSS_START LAYOUT_U(0x18004000)
#define FIRMWARE_STATE_END LAYOUT_U(0x18010000) /* initial stack pointer */
/* Journal view and pending tags, 1 MiB apart (artifacts.c). */
#define JOURNAL_SCRATCH LAYOUT_U(0x18200000)
#endif
