/*
 * Exercise UART4's physical paths independently. The harness delivers X
 * while RX selects the wrong daisy and R after the guest enables it.
 * IMX6DQRM chapters 36 and 64.
 */
.syntax unified
.arm
.global _start
_start:
    ldr r4, =0x021f0000        /* UART4 */
    ldr r5, =0x10001000        /* shared DDR mailbox */
    ldr r7, =0x020e0000        /* IOMUXC */
    mov r0, #1
    str r0, [r4, #0x80]        /* UARTEN */
    mov r0, #7
    str r0, [r4, #0x84]        /* TXEN | RXEN | SRST */
    mov r0, #'X'
    str r0, [r4, #0x40]        /* disconnected at reset */
    mov r0, #3
    str r0, [r7, #0x288]       /* CSI0_DAT12 ALT3 */
    str r0, [r7, #0x28c]       /* CSI0_DAT13 ALT3, wrong input */
    mov r0, #0
    str r0, [r7, #0x658]       /* disable TX driver */
    mov r0, #'Y'
    str r0, [r4, #0x40]
    mov r0, #0x30
    str r0, [r7, #0x658]       /* restore TX driver */
    mov r0, #'A'
    str r0, [r4, #0x40]        /* valid, independently of RX */
    mov r0, #1
    str r0, [r5, #0]
1:
    ldr r0, [r5, #4]
    cmp r0, #1
    bne 1b
    mov r0, #5
    str r0, [r7, #0x288]       /* remux TX */
    mov r0, #'Z'
    str r0, [r4, #0x40]
    mov r0, #3
    str r0, [r7, #0x938]       /* RX daisy -> CSI0_DAT13 */
    mov r0, #2
    str r0, [r5, #0]
2:
    ldr r0, [r4, #0x98]        /* USR2.RDR */
    tst r0, #1
    beq 2b
    ldr r0, [r4]
    and r0, #0xff
    str r0, [r5, #8]
3:
    wfi
    b 3b
