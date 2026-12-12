/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The host supplies RX/TX descriptors and MRBR while paused. A command word
 * allows several rounds of independent RX and TX kicks without a guest OS.
 */
.syntax unified
.arm
.global _start
_start:
    ldr r0, =0x02188000
    ldr r1, =0x10001000
    ldr r2, =0x06000008
    str r2, [r0, #0x84]         /* RCR: promiscuous, max length 1536 */
    mov r2, #2
    str r2, [r0, #0x24]         /* ECR: enable */
1:
    ldr r2, [r1]
    cmp r2, #0
    beq 1b
    tst r2, #4
    ldrne r3, [r1, #8]
    strne r3, [r0, #0x84]       /* RCR */
    ldrne r3, [r1, #12]
    strne r3, [r0, #0x1b0]      /* FTRL */
    movne r3, #0x12
    strne r3, [r0, #0x24]       /* ECR: enhanced descriptors */
    ldr r3, [r1, #4]
    str r3, [r0, #0x188]        /* MRBR */
    add r3, r1, #0x100
    str r3, [r0, #0x180]        /* RDSR */
    add r3, r1, #0x200
    str r3, [r0, #0x184]        /* TDSR */
    mov r3, #0x01000000
    tst r2, #1
    strne r3, [r0, #0x10]       /* RDAR */
    tst r2, #2
    strne r3, [r0, #0x14]       /* TDAR */
    mov r2, #0
    str r2, [r1]
    b 1b
