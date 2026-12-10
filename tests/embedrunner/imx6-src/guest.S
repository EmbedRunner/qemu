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
    str r1, [r2, #40]
    ldr r1, [r2]
    orr r1, r1, #0x400000
    str r1, [r2]
loop:
    ldr r1, [r0, #12]
    add r1, r1, #1
    str r1, [r0, #12]
    b loop
secondary:
    ldr r0, =0x10001000
    ldr r1, =0x22222222
    str r1, [r0, #4]
loop2:
    ldr r1, [r0, #16]
    add r1, r1, #1
    str r1, [r0, #16]
    b loop2
