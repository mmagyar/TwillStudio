.section .text.start
.global _start
_start:
    ldr sp, =_stack_top
    ldr r0, =_vectors
    mcr p15, 0, r0, c12, c0, 0
    mrc p15, 0, r0, c1, c0, 2
    orr r0, r0, #0x00F00000
    mcr p15, 0, r0, c1, c0, 2
    mov r0, #0x40000000
    fmxr fpexc, r0
    ldr r2, =__bss_start
    ldr r3, =__bss_end
    mov r1, #0
1:  cmp r2, r3
    strlo r1, [r2], #4
    blo 1b
    ldr r0, =_translation
    ldr r1, =0x00001C0E
2:  str r1, [r0], #4
    adds r1, r1, #0x00100000
    bcc 2b
    ldr r0, =_translation
    mcr p15, 0, r0, c2, c0, 0
    mov r0, #0
    mcr p15, 0, r0, c2, c0, 2
    mcr p15, 0, r0, c8, c7, 0
    mov r0, #1
    mcr p15, 0, r0, c3, c0, 0
    dsb
    isb
    mrc p15, 0, r0, c1, c0, 0
    ldr r1, =0x1005
    orr r0, r0, r1
    bic r0, r0, #2
    mcr p15, 0, r0, c1, c0, 0
    isb
    ldr r0, =_thread_local
    mcr p15, 0, r0, c13, c0, 3
    bl guest_main
    mov r0, #0x18
    ldr r1, =0x20026
    svc 0x123456
3:  b 3b

.balign 32
_vectors:
    .rept 8
    b _crashed
    .endr
_crashed:
    mov r0, #0x18
    ldr r1, =0x20023
    svc 0x123456
    b _crashed

.section .bss
.balign 0x4000
_translation:
    .space 0x4000
_thread_local:
    .space 1024
