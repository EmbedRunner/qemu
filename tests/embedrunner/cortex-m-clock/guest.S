/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m3
.thumb
.section .text
.global start
.word 0x20001000
.word start
.word nmi
.rept 13
.word fault
.endr

.thumb_func
start:
    ldr r4, =0x20000000
    movs r0, #1
    str r0, [r4]
    ldr r1, =0x40000000
    str r0, [r1]        /* The native peer stops the clock before returning. */
    movs r0, #2
    str r0, [r4]
    sev
    wfe
    wfe
    movs r0, #3
    str r0, [r4]
    ldr r1, =0xe000ed10
    movs r0, #4
    str r0, [r1]
    sev
    wfe
    wfe
    movs r0, #4
    str r0, [r4]
1:  wfi
    b 1b

.thumb_func
nmi:
    ldr r1, [r4, #4]
    adds r1, #1
    str r1, [r4, #4]
    bx lr

.thumb_func
fault:
    movs r0, #99
    str r0, [r4]
1:  b 1b
