/* Candidate Moth pool allocation for Play RT and Play+.
 * Pass APP_ORIGIN and APP_FLASH_LENGTH from the selected board. This script
 * links both composer variants and is exercised by apps/port_probe.
 * Physical RAM ranges are supplied by moth-sdk.
 */
INCLUDE memory.ld
ENTRY(Reset_Handler)
MEMORY {
    FLASH (rx) : ORIGIN = APP_ORIGIN, LENGTH = APP_FLASH_LENGTH
    ITCM (rwx) : ORIGIN = LIBPLAY_IMX_ITCM_ORIGIN, LENGTH = LIBPLAY_IMX_ITCM_LENGTH
    DTCM (rwx) : ORIGIN = LIBPLAY_IMX_DTCM_ORIGIN, LENGTH = LIBPLAY_IMX_DTCM_LENGTH
    OCRAM (rwx) : ORIGIN = LIBPLAY_IMX_OCRAM_ORIGIN, LENGTH = LIBPLAY_IMX_OCRAM_LENGTH
    SESSION (rwx) : ORIGIN = LIBPLAY_IMX_SEMC_ORIGIN, LENGTH = 6M
    SDRAM_APP (rwx) : ORIGIN = LIBPLAY_IMX_SEMC_ORIGIN + 6M, LENGTH = 3M
    PRJ (rwx) : ORIGIN = LIBPLAY_IMX_SEMC_ORIGIN + 9M, LENGTH = 11M
    SAMPLE (rwx) : ORIGIN = LIBPLAY_IMX_SEMC_ORIGIN + 20M, LENGTH = 12M
}
_stack_top = ORIGIN(DTCM) + LENGTH(DTCM);
SECTIONS {
    .isr_vector ORIGIN(FLASH) : ALIGN(1024) {
        KEEP(*(.isr_vector))
    } > FLASH
    .text : ALIGN(4) {
        /* Keep reset code beside the vectors, as in the stock M7 images. */
        KEEP(*(.text.Reset_Handler))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > FLASH
    .abi_stamp : ALIGN(4) {
        __abi_stamp_start = .;
        KEEP(*(.abi_stamp))
        . = ALIGN(4);
        __abi_stamp_end = .;
    } > FLASH
    .ramfunc : ALIGN(4) {
        __ramfunc_start = .;
        KEEP(*(.ramfunc))
        KEEP(*(.ramfunc.*))
        . = ALIGN(4);
        __ramfunc_end = .;
    } > ITCM AT > FLASH
    __ramfunc_load = LOADADDR(.ramfunc);
    .ramfunc_hi : ALIGN(4) {
        __ramfunc_hi_start = .;
        KEEP(*(.ramfunc_hi*))
        . = ALIGN(4);
        __ramfunc_hi_end = .;
    } > ITCM AT > FLASH
    __ramfunc_hi_load = LOADADDR(.ramfunc_hi);
    .mailbox ORIGIN(DTCM) (NOLOAD) : ALIGN(4) {
        . = . + 0x40;
    } > DTCM
    _sidata = LOADADDR(.data);
    .data : ALIGN(4) {
        _sdata = .;
        *(.data*)
        . = ALIGN(4);
        _edata = .;
    } > DTCM AT > FLASH
    .bss (NOLOAD) : ALIGN(4) {
        _sbss = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
    } > DTCM
    .dma_buffer (NOLOAD) : ALIGN(32) {
        *(.dma.buffer*)
        . = ALIGN(32);
    } > OCRAM
    .sdram_bss (NOLOAD) : ALIGN(8) {
        _ssdram_bss = .;
        *(.sdram_bss*)
        . = ALIGN(8);
        _esdram_bss = .;
    } > SDRAM_APP
    .session_bss (NOLOAD) : ALIGN(16) {
        _ssession_bss = .;
        *(.session_bss*)
        . = ALIGN(16);
        _esession_bss = .;
    } > SESSION
    .project_bss (NOLOAD) : ALIGN(16) {
        _sproject_bss = .;
        *(.project_bss*)
        . = ALIGN(16);
        _eproject_bss = .;
    } > PRJ
    .sample_bss (NOLOAD) : ALIGN(16) {
        _ssample_bss = .;
        *(.sample_bss*)
        . = ALIGN(16);
        _esample_bss = .;
    } > SAMPLE
    ASSERT(_stack_top - _ebss >= 8192, "DTCM stack headroom below 8 KiB")
    ASSERT(Reset_Handler < ORIGIN(FLASH) + 0x1000, "reset outside first 4 KiB")
    ASSERT(__ramfunc_hi_end <= ORIGIN(ITCM) + LENGTH(ITCM), "ITCM overflow")
    ASSERT(_esession_bss <= 0x80600000, "session overlaps app pool")
    ASSERT(_esdram_bss <= 0x80900000, "app overlaps project pool")
    ASSERT(_eproject_bss <= 0x81400000, "project overlaps sample pool")
    ASSERT(_esample_bss <= 0x82000000, "sample exceeds SEMC banks")
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes*) }
}
