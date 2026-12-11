ENTRY(Reset_Handler)

MEMORY
{
    FLASH (rx)  : ORIGIN = 0x08000000, LENGTH = 1024K
    RAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 256K
    SDRAM (rwx) : ORIGIN = 0x60000000, LENGTH = 32M
}

_estack = ORIGIN(RAM) + LENGTH(RAM);

SECTIONS
{
    .isr_vector :
    {
        . = ALIGN(4);
        KEEP(*(.isr_vector))
        . = ALIGN(4);
    } > FLASH

    .text :
    {
        . = ALIGN(4);
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > FLASH

    _sidata = LOADADDR(.data);
    .data :
    {
        . = ALIGN(4);
        _sdata = .;
        *(.data*)
        . = ALIGN(4);
        _edata = .;
    } > RAM AT > FLASH

    _siramfunc = LOADADDR(.ramfunc);
    .ramfunc :
    {
        . = ALIGN(4);
        _sramfunc = .;
        *(.ramfunc*)
        . = ALIGN(4);
        _eramfunc = .;
    } > RAM AT > FLASH

    .bss (NOLOAD) :
    {
        . = ALIGN(4);
        _sbss = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
        PROVIDE(end = _ebss);
    } > RAM

    .bench_sdram (NOLOAD) :
    {
        . = ALIGN(16);
        *(.bench_sdram*)
        *(.doom_video*)
        *(.sdram_bss*)
        *(.sample_bss*)
        /* The SDK K66 app layout maps these to SDRAM; the twin has
         * to place them the same way or engine/ram.h's 512 KiB lane/project
         * stores overflow the 256 KiB RAM region. */
        *(.project_bss)
        *(.project_bss.*)
        . = ALIGN(16);
    } > SDRAM
}
