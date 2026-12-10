/*
 * Synthetic guest for the neutral native crossing test.
 * I2C1 register offsets and flags: IMX6DQRM Rev. 4, chapter 35.
 */
.syntax unified
.arm
.global _start

_start:
    ldr r4, =0x021a0000       /* I2C1 */
    ldr r5, =0x10001000       /* shared DDR mailbox */
    mov r6, #0
    str r6, [r5, #4]          /* result published last */
    str r6, [r5, #8]          /* native copy */
    str r6, [r5, #12]         /* timer completion */
    ldr r1, =0x12345678
    str r1, [r5]

    mov r0, #0x80             /* IEN */
    strh r0, [r4, #8]
    mov r0, #0xb0             /* IEN | MSTA | MTX */
    strh r0, [r4, #8]
    mov r0, #0x90             /* target 0x48, write */
    strh r0, [r4, #16]
    ldrh r0, [r4, #12]
    tst r0, #1                /* RXAK: 1 is NACK */
    bne bad_bus
    mov r0, #0x41
    strh r0, [r4, #16]
    ldrh r0, [r4, #12]
    tst r0, #1
    bne bad_bus
    ldr r0, [r5, #8]          /* ordered before the MMIO write returns */
    ldr r1, =0x12345639
    cmp r0, r1
    moveq r6, #1
    movne r6, #2

    mov r0, #0                /* clearing IEN soft-resets the controller and sends STOP */
    strh r0, [r4, #8]
    ldrh r0, [r4, #12]
    cmp r0, #0x81
    bne bad_bus

    mov r0, #0x80
    strh r0, [r4, #8]
    mov r0, #0xb0
    strh r0, [r4, #8]
    mov r0, #0x91             /* target 0x48, read */
    strh r0, [r4, #16]
    ldrh r0, [r4, #12]
    tst r0, #1
    bne bad_bus
    mov r0, #0xa8             /* receive, NACK this one byte */
    strh r0, [r4, #8]
    ldrh r0, [r4, #16]        /* dummy read starts reception */
    mov r0, #0x88             /* STOP after reception */
    strh r0, [r4, #8]
    ldrh r0, [r4, #16]
    cmp r0, #0x5a
    bne bad_bus

    mov r0, #0xb0
    strh r0, [r4, #8]
    mov r0, #0x92             /* absent target 0x49 must NACK */
    strh r0, [r4, #16]
    ldrh r0, [r4, #12]
    tst r0, #1
    beq bad_bus
    mov r0, #0x80
    strh r0, [r4, #8]

    mov r0, #0xb0
    strh r0, [r4, #8]
    mov r0, #0x90
    strh r0, [r4, #16]
    mov r0, #0x42             /* native target must NACK out-of-range RAM access */
    strh r0, [r4, #16]
    ldrh r0, [r4, #12]
    tst r0, #1
    beq bad_bus
    mov r0, #0x80
    strh r0, [r4, #8]

    /* Poll in guest time with a finite budget. The host also enforces a deadline. */
    ldr r1, =0x10000
1:
    ldr r0, [r5, #12]
    cmp r0, #1
    beq done
    subs r1, r1, #1
    bne 1b
    mov r6, #4
    b done
bad_bus:
    mov r6, #3
done:
    str r6, [r5, #4]
2:
    wfi
    b 2b
