/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "layout.h"
.syntax unified
.arm
.section .vectors, "ax"
.global _start
_start:
    b reset
    b halt
    b halt
    b halt
    b halt
    b halt
    b halt
    b halt
.section .text, "ax"
reset:
    cpsid if, #0x13
    mrc p15, 0, r0, c1, c0, 0
    bic r0, r0, #1
    bic r0, r0, #4
    bic r0, r0, #0x1000
    mcr p15, 0, r0, c1, c0, 0
    isb
    ldr sp, =FIRMWARE_STATE_END
    ldr r0, =__bss_start
    ldr r1, =__bss_end
    mov r2, #0
1:
    cmp r0, r1
    strlo r2, [r0], #4
    blo 1b
    bl firmware_main
halt:
    wfi
    b halt

.global enter_linux
.type enter_linux, %function
enter_linux:
    cpsid if, #0x13
    mov r3, r0
    mov r2, r1
    mov r0, #0
    mvn r1, #0
    dsb sy
    isb
    bx r3
