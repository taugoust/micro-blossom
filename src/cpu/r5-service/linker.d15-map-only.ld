/* Offline-only map fixture. Never use to create a deployable firmware image. */
OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(_start)

MEMORY
{
    ATCM (rx) : ORIGIN = 0x00000000, LENGTH = 0x00010000
    BTCM (rw) : ORIGIN = 0x00020000, LENGTH = 0x00010000
}

PHDRS
{
    text PT_LOAD FLAGS(5);
    graph_ro PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
}

SECTIONS
{
    __atcm_start = ORIGIN(ATCM);
    __atcm_limit = ORIGIN(ATCM) + LENGTH(ATCM);
    __btcm_start = ORIGIN(BTCM);
    __btcm_limit = ORIGIN(BTCM) + LENGTH(BTCM);

    .vectors ORIGIN(ATCM) :
    {
        __vectors_start = .;
        KEEP(*(.vectors))
        __vectors_end = .;
    } > ATCM :text

    .text :
    {
        *(.text.startup)
        *(.text .text.*)
    } > ATCM :text

    .rodata :
    {
        *(.rodata .rodata.*)
    } > ATCM :text
    .ARM.extab : { *(.ARM.extab* .gnu.linkonce.armextab.*) } > ATCM :text
    .ARM.exidx : { *(.ARM.exidx* .gnu.linkonce.armexidx.*) } > ATCM :text
    __atcm_end = .;

    .fixture_status ORIGIN(BTCM) (NOLOAD) : ALIGN(64)
    {
        __fixture_status_start = .;
        KEEP(*(.fixture_status))
        __fixture_status_end = .;
    } > BTCM :data

    .graph_rodata ORIGIN(BTCM) + 0x40 : ALIGN(8)
    {
        __graph_rodata_start = .;
        KEEP(*(.microblossom_graph_rodata))
        __graph_rodata_end = .;
    } > BTCM :graph_ro

    .data (NOLOAD) :
    {
        __data_start = .;
        *(.data .data.*)
        __data_end = .;
    } > BTCM :data

    .bss (NOLOAD) : ALIGN(4)
    {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        __bss_end = ALIGN(4);
    } > BTCM :data

    __stack_floor = 0x0002c800;
    __svc_stack_top = 0x0002f800;
    __abt_stack_top = 0x0002fa00;
    __und_stack_top = 0x0002fc00;
    __irq_stack_top = 0x0002fe00;
    __fiq_stack_top = 0x00030000;

    /DISCARD/ : { *(.comment) *(.note*) }
}

ASSERT(__vectors_start == 0x00000000, "vectors must begin at ATCM base")
ASSERT((__vectors_end - __vectors_start) == 0x20, "vector table must be 32 bytes")
ASSERT(__fixture_status_start == __btcm_start, "status must begin at BTCM base")
ASSERT((__fixture_status_end - __fixture_status_start) == 0x40, "status must be 64 bytes")
/* Capacity assertions intentionally omitted: this artifact is a map-only experiment. */
