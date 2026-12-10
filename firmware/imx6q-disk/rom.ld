/* SPDX-License-Identifier: MIT OR Apache-2.0 */
ENTRY(_start)
SECTIONS {
    . = 0;
    .text : { KEEP(*(.vectors)) *(.text .text.*) *(.rodata .rodata.*) }
    ASSERT(SIZEOF(.text) <= 0x18000, "firmware exceeds i.MX6Q ROM")
    . = 0x18004000;
    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(4);
        __bss_end = .;
    }
    ASSERT(__bss_end <= 0x1800a000, "firmware BSS overlaps stack")
    /DISCARD/ : { *(.ARM.exidx* .ARM.extab* .comment) }
}
