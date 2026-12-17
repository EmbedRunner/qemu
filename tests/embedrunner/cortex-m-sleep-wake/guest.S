/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.section .text
.global start
.word 0x20001000
.word start
.rept 12
.word fault
.endr
.word pendsv
.word systick
.word fault

.thumb_func
start:
    ldr r4, =0x20000000
    ldr r5, [r4, #4]     /* Harness chooses the scenario. */
    ldr r6, =0xe000e010  /* SysTick */
    ldr r7, =0xe000ed10  /* SCR */
    cmp r5, #3
    beq migration
    cmp r5, #5
    beq wait_for_event

    ldr r0, =8191
    str r0, [r6, #4]
    movs r0, #0
    str r0, [r6, #8]
    movs r0, #7
    str r0, [r6]
    cmp r5, #4
    beq pending_wfi
    cmp r5, #1
    beq check_wfe
    wfi
    b done

check_wfe:
    sev
    wfe                   /* A preexisting event skips the wait. */
    ldr r0, [r6, #8]
    str r0, [r4, #16]
    wfe
    b done

pending_wfi:
    cpsid i
    ldr r0, =0xe000ed04  /* ICSR */
    movs r1, #1
    lsls r1, r1, #28
    str r1, [r0]         /* Pend PendSV while PRIMASK prevents entry. */
    wfi                   /* A preexisting pending interrupt skips the wait. */
    ldr r0, [r6, #8]
    str r0, [r4, #8]
    cpsie i
    b done

migration:
    ldr r0, =0xe000e380  /* ITNS: QTest accesses SysTick and NVIC as nonsecure. */
    movs r1, #1
    str r1, [r0]
    ldr r0, =0xe000e100  /* ISER */
    movs r1, #1
    str r1, [r0]
    str r1, [r4]
    wfi                   /* QTest delivers and clears an interrupt during pause. */
    b measure_wake

wait_for_event:
    movs r0, #16         /* SEVONPEND turns a disabled IRQ into an event. */
    str r0, [r7]
    sev
    wfe
    movs r0, #1
    str r0, [r4]
    wfe

measure_wake:
    ldr r0, =0xe002e018  /* QTest configured the nonsecure SysTick. */
    ldr r0, [r0]
    str r0, [r4, #8]

done:
#ifdef EXPECTED_COUNT
    ldr r0, [r4, #12]
    cmp r0, #1
    bne fault
    ldr r0, [r4, #8]
    ldr r1, =EXPECTED_COUNT
    subs r0, r1
    adds r0, #7
    cmp r0, #14           /* Same +/-7 ticks as assert_delay. */
    bhi fault
    movs r0, #0x18        /* SYS_EXIT */
    ldr r1, =0x20026      /* ADP_Stopped_ApplicationExit */
    bkpt #0xab
    b fault
#else
    movs r0, #2
    str r0, [r4]
1:  wfi
    b 1b
#endif

.thumb_func
systick:
    ldr r0, [r6, #8]
    str r0, [r4, #8]
    ldr r1, [r4, #12]
    adds r1, #1
    str r1, [r4, #12]
    cmp r5, #2
    bne stop_ticks
    cmp r1, #1
    bne stop_ticks
    movs r0, #2          /* SLEEPONEXIT waits for the second SysTick. */
    str r0, [r7]
    bx lr
stop_ticks:
    movs r0, #0
    str r0, [r6]
    str r0, [r7]
    bx lr

.thumb_func
pendsv:
    movs r0, #0
    str r0, [r6]
    bx lr

.thumb_func
fault:
    movs r0, #99
    str r0, [r4]
1:  b 1b
