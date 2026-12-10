/* Public CPU-MMIO trace probe. SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.arm
.global _start
_start:
    cpsid if
    ldr r0, =0x10004000
    mov r1, #0
    mov r2, #4096
1:  str r1, [r0], #4
    subs r2, r2, #1
    bne 1b
    ldr r0, =0x10004000
    ldr r1, =0x10000c02
    str r1, [r0, #0x400]
    ldr r1, =0x02000c02
    str r1, [r0, #0x80]
    str r1, [r0, #0xc00]  /* VA 0x30000000 aliases PA 0x02000000 */
    ldr r1, =0x02100c02
    str r1, [r0, #0x84]
    ldr r1, =0x0b000c02
    str r1, [r0, #0x2c0]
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
    bic r1, r1, #2
    mcr p15, 0, r1, c1, c0, 0
    isb sy
    ldr r0, =0x0209c000
    mvn r1, #0
    str r1, [r0, #4]
    ldr r1, =0x12345678
    str r1, [r0]
    ldr r2, [r0]
    cmp r1, r2
    bne fail
    ldr r0, =0x3009c000
    ldr r2, [r0]
    cmp r1, r2
    bne fail
    ldr r1, =0x87654321
    str r1, [r0]
    ldr r2, [r0]
    cmp r1, r2
    bne fail
    ldr r0, =0x021a0004
    ldr r1, =0x8765002a
    strb r1, [r0]
    ldrb r2, [r0]
    cmp r2, #0x2a
    bne fail
    ldr r1, =0x87650035
    strh r1, [r0]
    ldrh r2, [r0]
    cmp r2, #0x35
    bne fail
    ldr r0, =0x020d8000
    ldr r1, =0x10010000 + (secondary - _start)
    str r1, [r0, #40]
    ldr r1, [r0]
    orr r1, r1, #0x400000
    str r1, [r0]
    ldr r0, =0x10001000
3:  ldr r1, [r0, #4]
    cmp r1, #1
    bne 3b
    ldr r1, =0x600dcafe
    str r1, [r0]
    dsb sy
    /* Unmapped target: observer must retain the failing physical access. */
    ldr r0, =0x0b000000
    ldr r1, [r0]
2:  wfi
    b 2b
fail:
    ldr r0, =0x10001000
    ldr r1, =0xdeadbeef
    str r1, [r0]
    b 2b
secondary:
    ldr r0, =0x0209c000
    ldr r1, [r0]
    ldr r0, =0x10001000
    mov r1, #1
    str r1, [r0, #4]
    dsb sy
    b 2b
.ltorg
