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
    bl guest_main
    mov r0, #0x18
    ldr r1, =0x20026
    svc 0x123456
2:  b 2b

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
