ENTRY(Reset_Handler)

/*
 * AP ap0 stub for the CP-side MBIST/MCHECK sweep.
 *
 * Production layout: the stub uses the dedicated 4 KB CP-SRAM window reserved
 * by the CP linker (.ap_mbist_stub, physical 0x2805_C000), addressed through
 * the 0x2C00_0000 CP-SRAM CPU alias (non-cacheable). The window sits below the
 * CP stacks and above the heap, and its physical address is the same in the
 * Secure (SPE=1) and Non-Secure TF-M (SPE=0) CP builds. The vector table and
 * code live at 0x2C05_C000; data/bss/stack live in the following 1 KB window
 * at 0x2C05_C400. The CP copies the payload into the window before releasing
 * the AP; the SWAP slot is not touched, nothing executes from flash and no AP
 * HSRAM or AP heap is used.
 *
 * The 0x2C alias is the one mapped executable by both MPUs: the AP MPU maps
 * 0x2C00_0000..0x2C05_FFFF RW/X (the 0x28 alias is execute-never) and the CP
 * MPU maps the same window RW.
 *
 * The addresses must match AP_STUB_CPU0_ADDR / AP_STUB_CPU0_RAM in
 * ap_mbist.c.
 */
MEMORY
{
    ROM (rx)  : ORIGIN = 0x2C05C000, LENGTH = 0x400
    RAM (rwx) : ORIGIN = 0x2C05C400, LENGTH = 0x400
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

    /* Handshake word read by the CP (ap_mbist.c AP_STUB_STATUS_AP0). It must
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
