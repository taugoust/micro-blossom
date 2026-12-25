.syntax unified
.cpu cortex-r5
.arm

.section .vectors, "ax", %progbits
.align 5
.global _start
.type _start, %function
_start:
    b reset_handler
    b undefined_handler
    b svc_handler
    b prefetch_abort_handler
#if defined(CYT_PROVIDER_R5_RESUME_EPOCH_SLVERR)
    /* The provider's entry resumes an SLVERR provider read failed closed across a
     * transport-epoch step (a host bind) and passes every other abort on to
     * cyt_provider_r5_data_abort_fallback. */
    b cyt_provider_r5_data_abort
#else
    b data_abort_handler
#endif
    b reserved_handler
    b irq_handler
    b fiq_handler
.size _start, . - _start

.section .text.startup, "ax", %progbits
.align 4
.global reset_handler
.type reset_handler, %function
reset_handler:
    cpsid if
    setend le

    /* The native loader initializes TCM ECC before entry. Establish exception
     * stacks before any implementation-specific system-register access. */
    cps #0x17
    ldr sp, =__abt_stack_top
    cps #0x1b
    ldr sp, =__und_stack_top
    cps #0x12
    ldr sp, =__irq_stack_top
    cps #0x11
    ldr sp, =__fiq_stack_top
    cps #0x13
    ldr sp, =__svc_stack_top

    /* Delayed handoff must release a cold, cache-disabled R5. */
    dsb sy
    mrc p15, 0, r0, c1, c0, 0
    bic r0, r0, #0x0001
    bic r0, r0, #0x0004
    bic r0, r0, #0x0800
    bic r0, r0, #0x1000
    bic r0, r0, #0x2000
    bic r0, r0, #0x02000000
    bic r0, r0, #0x40000000
    mcr p15, 0, r0, c1, c0, 0
    /* Cortex-R5 selects low vectors with SCTLR.V, not a VBAR register. */
    mov r0, #0
    mcr p15, 0, r0, c7, c5, 0
    mcr p15, 0, r0, c7, c5, 6
    dsb sy
    isb sy

    /* The accelerator's direct window is Shareable Device memory, so its writes may complete
     * early (bufferable) while accesses to it keep program order. Region 11 maps the 64 KiB
     * window: DRSR enable with size 2^16, DRACR execute-never, privileged read-write
     * (AP 001), S=1 and B=1 (TEX 000, C 0: Shareable Device). SCTLR.M enables the MPU with
     * SCTLR.BR, so privileged accesses outside the region keep the default memory map. */
    /* Every other region is disabled first: the MPU was off until now, so regions a
     * previously loaded image left programmed would otherwise take effect (and could map
     * the provider window 0x80010000 or the TCMs differently). MPUIR.DREGION gives the
     * number of data regions. */
    mrc p15, 0, r1, c0, c0, 4
    ubfx r1, r1, #8, #8
    mov r2, #0
    mov r0, #0
1:
    cmp r2, r1
    bhs 2f
    mcr p15, 0, r2, c6, c2, 0
    mcr p15, 0, r0, c6, c1, 2
    add r2, r2, #1
    b 1b
2:
    mov r0, #11
    mcr p15, 0, r0, c6, c2, 0
    ldr r0, =0x80020000
    mcr p15, 0, r0, c6, c1, 0
    mov r0, #0x1f
    mcr p15, 0, r0, c6, c1, 2
    ldr r0, =0x1105
    mcr p15, 0, r0, c6, c1, 4
    dsb sy
    mrc p15, 0, r0, c1, c0, 0
    orr r0, r0, #0x00000001
    orr r0, r0, #0x00020000
    mcr p15, 0, r0, c1, c0, 0
    dsb sy
    isb sy

    /* No stack frames are live yet. Clear BTCM before entering C; native
     * loader initialization already made exception-stack accesses ECC-safe. */
    ldr r0, =0x00020000
    ldr r1, =0x00030000
    mov r2, #0
0:
    str r2, [r0], #4
    cmp r0, r1
    blo 0b
    dsb sy

    ldr r0, =__bss_start
    ldr r1, =__bss_end
    mov r2, #0
1:
    cmp r0, r1
    strlo r2, [r0], #4
    blo 1b

    bl r5_main
    b r5_internal_trap
.size reset_handler, . - reset_handler

.type undefined_handler, %function
undefined_handler:
    mov r0, #1
    /* Preserve the fault PC before C overwrites LR. This image is ARM-state;
     * leave detail unknown if an unexpected Thumb-state exception occurs. */
    mrs r2, spsr
    tst r2, #0x20
    mov r1, #0
    subeq r1, lr, #4
    mov r2, #0
    b r5_exception_trap

.type svc_handler, %function
svc_handler:
    mov r0, #2
    mov r1, #0
    mov r2, #0
    b r5_exception_trap

.type prefetch_abort_handler, %function
prefetch_abort_handler:
    mov r0, #3
    mrc p15, 0, r1, c6, c0, 2
    mrc p15, 0, r2, c5, c0, 1
    b r5_exception_trap

.global cyt_provider_r5_data_abort_fallback
.type cyt_provider_r5_data_abort_fallback, %function
.type data_abort_handler, %function
cyt_provider_r5_data_abort_fallback:
data_abort_handler:
    mov r0, #4
    mrc p15, 0, r1, c6, c0, 0
    mrc p15, 0, r2, c5, c0, 0
    b r5_exception_trap

.type reserved_handler, %function
reserved_handler:
    mov r0, #5
    mov r1, #0
    mov r2, #0
    b r5_exception_trap

.type irq_handler, %function
irq_handler:
    mov r0, #6
    mov r1, #0
    mov r2, #0
    b r5_exception_trap

.type fiq_handler, %function
fiq_handler:
    mov r0, #7
    mov r1, #0
    mov r2, #0
    b r5_exception_trap

.section .note.GNU-stack, "", %progbits
