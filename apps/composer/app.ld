/* Moth's K66 application sections and pool allocation.
 *
 * Based on libplay/libplay/app.ld.  The one addition is the SRAM_L
 * window: the engine render path (ENGINE_RAMFUNC / ENGINE_RAMDATA) is linked
 * at 0x1FFF0800 and copied from flash by main() before engine_init().
 * libplay keeps the USB BDT at 0x1FFF0000, the vector-table copy at
 * 0x1FFF0600 and the boot/fault records at 0x1FFF7FF0, so the section must
 * start at 0x1FFF0800 and end below 0x1FFF7FF0.  The app's data, bss and
 * stack use SRAM_U (0x20000000, 192 KiB); cold state uses SDRAM.
 * Physical board ranges are supplied by moth-sdk.
 */
INCLUDE memory.ld
MEMORY
{
    FLASH  (rx)  : ORIGIN = LIBPLAY_K66_FLASH_ORIGIN, LENGTH = LIBPLAY_K66_FLASH_LENGTH
    SRAM_L (rwx) : ORIGIN = LIBPLAY_K66_RAMFUNC_ORIGIN, LENGTH = LIBPLAY_K66_RAMFUNC_LENGTH
    SRAM_L_HI (rwx) : ORIGIN = LIBPLAY_K66_RAMFUNC_HI_ORIGIN, LENGTH = LIBPLAY_K66_RAMFUNC_HI_LENGTH
    SRAM   (rwx) : ORIGIN = LIBPLAY_K66_SRAM_ORIGIN, LENGTH = LIBPLAY_K66_SRAM_LENGTH
    /* Session engine (SONG A + SONG B, model/session.h): the 6 MiB window
     * at the base of SDRAM. */
    SESSION   (rwx) : ORIGIN = LIBPLAY_K66_SDRAM_ORIGIN, LENGTH = 6M
    /* App SDRAM state (.sdram_bss), 3 MiB after SESSION. */
    SDRAM_APP (rwx) : ORIGIN = LIBPLAY_K66_SDRAM_ORIGIN + 6M, LENGTH = 3M
    /* Project/sequencer/insert pools (.project_bss), 11 MiB after SDRAM_APP. */
    PRJ       (rwx) : ORIGIN = LIBPLAY_K66_SDRAM_ORIGIN + 9M, LENGTH = 11M
    /* Sample pool (.sample_bss): the last 12 MiB of SDRAM. */
    SAMPLE    (rwx) : ORIGIN = LIBPLAY_K66_SDRAM_ORIGIN + 20M, LENGTH = 12M
}

_stack_top = ORIGIN(SRAM) + LENGTH(SRAM);

ENTRY(ResetHandler)

SECTIONS
{
    .vector_table 0x00000000 : { KEEP(*(.vector_table)) } > FLASH
    .entry 0x000001D0 : { KEEP(*(.entry)) } > FLASH
    .flash_config 0x00000400 : { KEEP(*(.flash_config)) } > FLASH
    /* A patched app ID word: tools/make_app_image.py fills it with a CRC32. */
    .app_id 0x00000410 : { KEEP(*(.app_id)) } > FLASH
    .text : {
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > FLASH

    /* Build ABI fingerprints (abi_stamp.h): one word per translation unit.
     * Kept so tools/check_abi.py can prove after the link that no object was
     * built against a different struct layout. */
    .abi_stamp : ALIGN(4) {
        __abi_stamp_start = .;
        KEEP(*(.abi_stamp))
        . = ALIGN(4);
        __abi_stamp_end = .;
    } > FLASH
    ASSERT(__abi_stamp_end > __abi_stamp_start, "no ABI stamps in the image")

    /* Engine render path + 1024-point sine table.  main() copies this from
     * flash into SRAM_L and verifies it before the first engine call. */
    .ramfunc : ALIGN(4) {
        __ramfunc_start = .;
        KEEP(*(.ramfunc))
        KEEP(*(.ramfunc.*))
        . = ALIGN(4);
        __ramfunc_end = .;
    } > SRAM_L AT > FLASH
    __ramfunc_load = LOADADDR(.ramfunc);
    ASSERT(ADDR(.ramfunc) >= 0x1FFF0800, "ramfunc overlaps the USB BDT")
    ASSERT(__ramfunc_end <= 0x1FFF7F80, "ramfunc reaches the diagnostic words")
    ASSERT(__ramfunc_end <= 0x1FFF7FF0, "ramfunc overflows SRAM_L / boot record")

    /* Second executable window, above the boot/fault record.  sub_prepare and
     * its coefficient helpers run here so they never fetch from flash. */
    .ramfunc_hi : ALIGN(4) {
        __ramfunc_hi_start = .;
        KEEP(*(.ramfunc_hi*))
        . = ALIGN(4);
        __ramfunc_hi_end = .;
    } > SRAM_L_HI AT > FLASH
    __ramfunc_hi_load = LOADADDR(.ramfunc_hi);
    ASSERT(ADDR(.ramfunc_hi) >= 0x1FFF8040, "ramfunc_hi overlaps the boot record")
    ASSERT(__ramfunc_hi_end <= 0x1FFFFFF0, "ramfunc_hi overflows SRAM_L_HI")

    _sidata = LOADADDR(.data);
    .data : ALIGN(4) {
        _sdata = .;
        *(.data*)
        . = ALIGN(4);
        LONG(0);                 /* keep .data non-empty for objcopy */
        _edata = .;
    } > SRAM AT > FLASH

    /* App SDRAM state (.sdram_bss).  NOLOAD; libplay startup zeroes it after
     * SDRAM is up. */
    .sdram_bss (NOLOAD) : ALIGN(8) {
        _ssdram_bss = .;
        *(.sdram_bss)
        *(.sdram_bss.*)
        . = ALIGN(8);
        _esdram_bss = .;
    } > SDRAM_APP

    .sample_bss (NOLOAD) : ALIGN(16) {
        _ssample_bss = .;
        *(.sample_bss)
        *(.sample_bss.*)
        . = ALIGN(16);
        _esample_bss = .;
    } > SAMPLE

    .project_bss (NOLOAD) : ALIGN(16) {
        _sproject_bss = .;
        *(.project_bss)
        *(.project_bss.*)
        . = ALIGN(16);
        _eproject_bss = .;
    } > PRJ

    /* Session engine: NOLOAD, and boot only clears its descriptors (about
     * 82 KB); the 2.8 MiB page pool per song is defaulted page by page when
     * a clip first allocates one, so no page is ever read uninitialised. */
    .session_bss (NOLOAD) : ALIGN(16) {
        _ssession_bss = .;
        *(.session_bss)
        *(.session_bss.*)
        . = ALIGN(16);
        _esession_bss = .;
    } > SESSION

    .bss (NOLOAD) : ALIGN(4) {
        _sbss = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
        end = .;
        _end = .;
    } > SRAM

    ASSERT(ADDR(.entry) == 0x000001D0, "entry must be at 0x1D0")
    ASSERT(ADDR(.flash_config) == 0x00000400, "FCFG must be at 0x400")
    ASSERT(SIZEOF(.flash_config) == 16, "FCFG must be 16 bytes")
    ASSERT(ADDR(.app_id) == 0x00000410, "app_id must be at 0x410")
    ASSERT(ADDR(.text) >= 0x00000414, "text overlaps the app_id at 0x410")
    ASSERT(_esdram_bss <= 0x70900000, ".sdram_bss overlaps PRJ")
    /* The main stack grows down from _stack_top into the space above .bss.
     * A 5.9 KB stack was too small; the peak (UI build + nested audio/PendSV) overran it
     * and overwrote hal_ui_font.c's font bindings (garbage UI on the board,
     * fine in the PC emulator).  Keep >= 8 KB or the build fails. */
    ASSERT(_stack_top - _ebss >= 8192, "SRAM stack headroom below 8 KB: move cold .bss to .sdram_bss")
    ASSERT(_eproject_bss <= 0x71400000, ".project_bss overlaps SAMPLE")
    ASSERT(_esample_bss <= 0x72000000, ".sample_bss overlaps the end of SDRAM")
    ASSERT(_esession_bss <= 0x70600000, ".session_bss overlaps SDRAM_APP")

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes*) *(.sdram_video) }
}
