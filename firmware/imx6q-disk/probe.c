/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "sata.h"

#define UART(off) (*(volatile uint32_t *)(0x02020000u + (off)))

static void puts_uart(const char *text)
{
    for (; *text; text++) {
        UART(0x40) = (uint8_t)*text;
    }
}

void firmware_main(void)
{
    uint64_t capacity;
    UART(0x80) = 1;
    UART(0x84) = 0x4027;
    puts_uart("DGL SATA ROM\n");
    const char *error = sata_start(&capacity);
    if (!error && !sata_read(1, 1, SECTOR_BUFFER)) {
        error = "read";
    }
    if (error) {
        puts_uart("DGL SATA ERROR ");
        puts_uart(error);
        puts_uart("\n");
        return;
    }
    char hex[9];
    const char *digits = "0123456789abcdef";
    for (unsigned i = 0; i < 4; i++) {
        unsigned byte = SECTOR_BUFFER[3 - i];
        hex[2 * i] = digits[byte >> 4];
        hex[2 * i + 1] = digits[byte & 15];
    }
    hex[8] = 0;
    puts_uart("DGL SATA SECTOR ");
    puts_uart(hex);
    puts_uart("\nDGL SATA TEST OK\n");
}
