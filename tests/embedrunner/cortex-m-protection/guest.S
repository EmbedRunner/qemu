/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.section .text
.global start

.equ CONTROL, 0x40000000
.equ DATA, 0x20001000
.equ CODE, 0x20002000
.equ CHILD, 0x20003000
.equ NS_CODE, 0x20004000
.equ DATA_FAULT, 0x8200
.equ FETCH_FAULT, 0x100

.word 0x20010000
.word start
.rept 3
.word fail
.endr
.word busfault
.word fail
.word securefault
.rept 8
.word fail
.endr

.thumb_func
start:
    movs r4, #0
    movs r5, #0
    ldr r0, =0xe000edd4
    ldr r0, [r0]
    cmp r0, #EXPECTED_SAU_REGIONS
    bne fail
    ldr r0, =0xe000ed24
    ldr r1, =0xa0000              /* SHCSR.BUSFAULTENA and SECUREFAULTENA */
    str r1, [r0]

    /* Warm a TLB entry near a subpage boundary, then span the boundary. */
    ldr r7, =0x20000400
    movs r6, #0
    mov r0, r7
    bl read_word
    adds r7, #2
    movw r6, #DATA_FAULT
    mov r0, r7
    bl read_word
    cmp r4, #1
    bne fail

    /* Prime the DTLB and ITLB and translate the RAM-backed function. */
    ldr r7, =DATA
    ldr r10, =CODE
    movs r6, #0
    movs r1, #42
    mov r0, r7
    bl write_word
    mov r0, r7
    bl read_word
    cmp r0, #42
    bne fail
    movw r1, #0x4770             /* bx lr */
    strh r1, [r10]
    add r0, r10, #1
    bl execute_code

    /* Revoke R/W and X synchronously from the proxy write. */
    movs r0, #1
    bl control
    movw r6, #DATA_FAULT
    mov r0, r7
    bl read_word
    movs r1, #99
    mov r0, r7
    bl write_word
    movw r6, #FETCH_FAULT
    add r0, r10, #1
    bl execute_code
    cmp r4, #4
    bne fail

    /* Allow the cached access sites again and verify the denied store. */
    movs r0, #2
    bl control
    movs r6, #0
    mov r0, r7
    bl read_word
    cmp r0, #42
    bne fail
    add r0, r10, #1
    bl execute_code

    /* A Secure CPU makes an NS bus access through a region set by the SAU.
     * The static IDAU has a small Secure interval on the same TLB page. */
    ldr r0, =0xe000edd8
    movs r1, #0
    str r1, [r0]
    ldr r1, =CHILD
    str r1, [r0, #4]
    ldr r1, =CHILD + 0xfe1
    str r1, [r0, #8]
    movs r1, #1
    str r1, [r0, #-8]
    dsb
    isb
    movs r6, #0
    ldr r0, =CHILD + 0x20
    bl read_word
    movw r6, #DATA_FAULT
    ldr r7, =CHILD
    mov r0, r7
    bl read_word

    /* A downgraded data TLB hit cannot authorize a Secure branch to NS. */
    ldr r10, =NS_CODE
    movw r1, #0x4770
    strh r1, [r10]
    ldr r0, =0xe000edd8
    movs r1, #1
    str r1, [r0]
    str r10, [r0, #4]
    ldr r1, =NS_CODE + 0xfe1
    str r1, [r0, #8]
    dsb
    isb
    mov r0, r10
    bl read_word
    add r0, r10, #1
    bl execute_code
    cmp r5, #1
    bne fail

    /* An exempt external PPB access takes the CPU's security state even
     * when a SAU region marks the same address Non-secure. */
    ldr r0, =0xe000edd8
    movs r1, #2
    str r1, [r0]
    ldr r1, =0xe0082000
    str r1, [r0, #4]
    ldr r1, =0xe0082fe1
    str r1, [r0, #8]
    dsb
    isb
    ldr r0, =0xe0082404
    bl read_word
    cmp r0, #0xcc
    bne fail

    /* An explicit denial on an MMIO alias must fault even without the old
     * fault_on_error switch. */
    ldr r7, =CONTROL + 0x1000
    mov r0, r7
    bl read_word
    cmp r4, #6
    bne fail

    /* A combined store and an alias load must each reach SRAM as two
     * words. The peer returns different data to check the load order. */
    ldr r7, =0x60000000
    ldr r0, =0xdeadbeef
    ldr r1, =0x12345678
    strd r0, r1, [r7]
    ldr r2, =0x60001000
    ldrd r0, r1, [r2]
    cmp r0, #17
    bne fail
    cmp r1, #34
    bne fail

    /* A denial on the first word suppresses the second. */
    adds r7, #8
    adr.w r8, pair_done
    adr.w r9, pair_store
pair_store:
    strd r0, r1, [r7]
pair_done:
    cmp r4, #7
    bne fail

    /* A register pair still gives the model a single snapshot. */
    ldr r7, =CONTROL
    ldrd r0, r1, [r7]
    cmp r0, #51
    bne fail
    cmp r1, #68
    bne fail
    movs r0, #3
    bl control
    movs r1, #0
    b exit

.thumb_func
control:
    ldr r1, =CONTROL
    str r0, [r1]
    bx lr

.thumb_func
read_word:
    adr.w r8, read_done
    adr.w r9, read_access
read_access:
    ldr r0, [r0]
read_done:
    bx lr

.thumb_func
write_word:
    adr.w r8, write_done
    adr.w r9, write_access
write_access:
    str r1, [r0]
write_done:
    bx lr

.thumb_func
execute_code:
    adr.w r8, execute_done
    bic r9, r0, #1
    bx r0
execute_done:
    bx lr

.thumb_func
busfault:
    ldr r1, =0xe000ed28
    ldr r2, [r1]
    cmp r2, r6
    bne fail
    str r2, [r1]
    cmp r2, #FETCH_FAULT
    beq 1f
    ldr r1, [r1, #16]          /* BFAR */
    cmp r1, r7
    bne fail
1:
    mrs r0, msp
    ldr r2, [r0, #24]
    cmp r2, r9
    bne fail
    str r8, [r0, #24]
    adds r4, #1
    bx lr

.thumb_func
securefault:
    ldr r1, =0xe000ede4
    ldr r2, [r1]
    tst r2, #16               /* SFSR.INVTRAN */
    beq fail
    str r2, [r1]
    mrs r0, msp
    ldr r2, [r0, #24]
    cmp r2, r9
    bne fail
    str r8, [r0, #24]
    adds r5, #1
    bx lr

.thumb_func
fail:
    adds r1, r4, #1
exit:
    sub sp, #8
    ldr r0, =0x20026           /* ADP_Stopped_ApplicationExit */
    str r0, [sp]
    str r1, [sp, #4]
    movs r0, #0x20             /* semihosting SYS_EXIT_EXTENDED */
    mov r1, sp
    bkpt 0xab
    b .
