/* Precise ARM transaction fault probe. SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.arm
.global _start
.type _start,%function
_start:
    b boot
    b .
    b .
    b .
    b abort_handler
    b .
    b .
    b .
boot:
    cpsid if
    ldr r0, =_start
    mcr p15, 0, r0, c12, c0, 0
    ldr r0, =0x10004000
    mov r1, #0
    mov r2, #4096
1:  str r1, [r0], #4
    subs r2, r2, #1
    bne 1b
    ldr r0, =0x10004000
    ldr r1, =0x10000c02
    str r1, [r0, #0x400]
    ldr r1, =0x08000c02
    str r1, [r0, #0xc00]
    mov r1, #0
    mcr p15, 0, r1, c2, c0, 2
    mcr p15, 0, r0, c2, c0, 0
    mov r1, #3
    mcr p15, 0, r1, c3, c0, 0
    dsb sy
    mov r1, #0
    mcr p15, 0, r1, c8, c7, 0
    mrc p15, 0, r1, c1, c0, 0
    bic r1, r1, #0x2000
    orr r1, r1, #1
    mcr p15, 0, r1, c1, c0, 0
    isb sy
    ldr r0, =0x30000000
.global faulting_load
.type faulting_load,%function
faulting_load:
    ldr r1, [r0]
    b .
abort_handler:
    ldr r0, =0x10001000
    mrc p15, 0, r1, c6, c0, 0
    str r1, [r0, #4]
    mrc p15, 0, r1, c5, c0, 0
    str r1, [r0, #8]
    str lr, [r0, #12]
    mov r1, #0x42
    str r1, [r0]
    b .
.ltorg
