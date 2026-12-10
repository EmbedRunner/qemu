/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "disk.h"

#define UART(off) (*(volatile uint32_t *)(0x02020000u + (off)))

static void puts_uart(const char *text)
{
    for (; *text; ++text)
        UART(0x40) = (uint8_t)*text;
}

void firmware_main(void)
{
    uint64_t capacity;
    struct boot_selection boot;
    struct boot_artifacts artifacts;
    UART(0x80) = 1;
    UART(0x84) = 0x4027;
    puts_uart("DGL DISK ROM\n");
    const char *error = sata_start(&capacity);
    if (!error)
        error = select_slot(capacity, &boot);
    if (!error)
        error = load_artifacts(&boot, &artifacts);
#ifdef DGL_ARM_HANDOFF
    if (!error)
        error = prepare_handoff(boot.args, &artifacts);
#endif
    if (!error && !sata_stop())
        error = "sata-stop";
    if (error) {
        puts_uart("DGL DISK ERROR ");
        puts_uart(error);
        puts_uart("\n");
        return;
    }
    puts_uart(boot.slot == 2 ? "DGL DISK LOADED 2\n" : "DGL DISK LOADED 3\n");
#ifdef DGL_ARM_HANDOFF
    handoff(&artifacts);
#endif
}
