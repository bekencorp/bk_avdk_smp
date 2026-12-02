ENTRY(Reset_Handler)

/*
 * AP ap1 stub for the CP-side MBIST/MCHECK sweep.
 *
 * Production layout: like ap0, this stub uses the dedicated 4 KB CP-SRAM
 * window reserved by the CP linker (.ap_mbist_stub, physical 0x2805_C000),
 * below the CP stacks and above the heap. The vector table and code live at
 * 0x2C05_CC00 (the last 1 KB of the window); data/bss/stack live at
 * 0x2C05_C800. The CP copies the payload into the window before releasing the
 * AP; the SWAP slot is not touched, nothing executes from flash and no AP
 * HSRAM or AP heap is used.
 *
 * The addresses must match AP_STUB_CPU1_ADDR / AP_STUB_CPU1_RAM in
 * ap_mbist.c.
 */
MEMORY
{
    ROM (rx)  : ORIGIN = 0x2C05CC00, LENGTH = 0x400
    RAM (rwx) : ORIGIN = 0x2C05C800, LENGTH = 0x400
}

__INITIAL_SP = ORIGIN(RAM) + LENGTH(RAM);

SECTIONS
{
    .isr_vector ORIGIN(ROM) :
    {
        KEEP(*(.isr_vector))
    } > ROM

    .text :
    {
        *(.text.Reset_Handler)
        *(.text*)
        *(.rodata*)
    } > ROM

    .ARM.exidx :
    {
        *(.ARM.exidx*)
    } > ROM

    /* Handshake word read by the CP (ap_mbist.c AP_STUB_STATUS_AP1). It must
     * stay the first word of the RAM window and outside .data/.bss. */
    .stub_status ORIGIN(RAM) (NOLOAD) :
    {
        __stub_status__ = .;
        . += 4;
    } > RAM

    .data :
    {
        __data_start__ = .;
        *(.data*)
        __data_end__ = .;
    } > RAM AT > ROM
    __data_load_start__ = LOADADDR(.data);

    .bss (NOLOAD) :
    {
        __bss_start__ = .;
        *(.bss*)
        *(COMMON)
        __bss_end__ = .;
    } > RAM

    /DISCARD/ :
    {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}
