.syntax unified
.arm
.section .text
.global _start
_start:
    ldr r0, =0x10001000
    ldr r1, =0x11111111
    str r1, [r0]
wait_gate:
    ldr r1, [r0, #8]
    cmp r1, #1
    bne wait_gate
    ldr r2, =0x020d8000
    ldr r1, =0x10010000 + (secondary - _start)
    str r1, [r2, #40]       @ GPR3: CPU1 entry
    str r1, [r2, #48]       @ GPR5: CPU2 entry
    str r1, [r2, #56]       @ GPR7: CPU3 entry
    ldr r1, [r2]
    orr r1, r1, #0x400000
    orr r1, r1, #0x800000
    orr r1, r1, #0x1000000
    str r1, [r2]
loop:
    ldr r1, [r0, #12]
    add r1, r1, #1
    str r1, [r0, #12]
    b loop
secondary:
    mrc p15, 0, r3, c0, c0, 5 @ MPIDR affinity 0
    and r3, r3, #3
    ldr r0, =0x10001000
    cmp r3, #1
    moveq r4, #4
    moveq r5, #16
    cmp r3, #2
    moveq r4, #20
    moveq r5, #28
    cmp r3, #3
    moveq r4, #24
    moveq r5, #32
    ldr r1, =0x22222222
    add r1, r1, r3
    str r1, [r0, r4]
loop2:
    ldr r1, [r0, r5]
    add r1, r1, #1
    str r1, [r0, r5]
    b loop2
