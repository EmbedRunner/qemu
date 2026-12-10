/* Four-core ARMv7 debugger/MMU probe. SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.arm
.global _start
.type _start,%function
_start:
    cpsid if
    mov r7, #0
    ldr r0, =0x10004000
    mov r1, #0
    mov r2, #4096
1:  str r1, [r0], #4
    subs r2, r2, #1
    bne 1b
    ldr r0, =0x10004000
    ldr r1, =0x10000c02
    str r1, [r0, #0x400]
    str r1, [r0, #0xc00] /* VA0x30000000 -> PA0x10000000 */
    ldr r1, =0x02000c02
    str r1, [r0, #0x80]
    mov r1, #0
    mcr p15, 0, r1, c2, c0, 2
    mcr p15, 0, r0, c2, c0, 0
    mov r1, #3
    mcr p15, 0, r1, c3, c0, 0
    dsb sy
    mov r1, #0
    mcr p15, 0, r1, c8, c7, 0
    mrc p15, 0, r1, c1, c0, 0
    orr r1, r1, #1
    mcr p15, 0, r1, c1, c0, 0
    isb sy
    ldr r0, =0x10002000
    ldr r1, =0x12345678
    str r1, [r0]
    ldr r0, =0x020d8000
    ldr r1, =secondary
    str r1, [r0, #40]
    str r1, [r0, #48]
    str r1, [r0, #56]
    ldr r1, [r0]
    orr r1, r1, #0x400000
    orr r1, r1, #0x800000
    orr r1, r1, #0x1000000
    str r1, [r0]
    ldr r0, =0x10001000
2:  ldr r1, [r0, #4]
    cmp r1, #0
    beq 2b
    ldr r1, [r0, #8]
    cmp r1, #0
    beq 2b
    ldr r1, [r0, #12]
    cmp r1, #0
    beq 2b
.global debug_checkpoint
.type debug_checkpoint,%function
debug_checkpoint:
    ldr r1, [r0]
    add r1, r1, #1
    str r1, [r0]
    b debug_checkpoint
.type secondary,%function
secondary:
    mrc p15, 0, r7, c0, c0, 5
    and r7, r7, #3
    ldr r0, =0x10001000
    add r0, r0, r7, lsl #2
3:  ldr r1, [r0]
    add r1, r1, #1
    str r1, [r0]
    b 3b
.ltorg
