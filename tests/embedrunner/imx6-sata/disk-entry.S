/* Synthetic ARM handoff marker; no guest kernel or board files required.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
.syntax unified
.arm
.text
.global _start
_start:
    b entry
    .space 32
    .word 0x016f2818
    .word 0
    .word end - _start
entry:
    cmp r0, #0
    bne done
    cmn r1, #1
    bne done
    ldr r3, =0x18100000
    cmp r2, r3
    bne done
    ldr r0, =0x02020040
    adr r1, marker
1:
    ldrb r2, [r1], #1
    cmp r2, #0
    strne r2, [r0]
    bne 1b
done:
    wfi
    b done
marker:
    .asciz "DGL INTEGRATED DISK ENTRY\n"
    .ltorg
end:
