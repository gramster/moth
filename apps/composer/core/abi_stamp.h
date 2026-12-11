#ifndef COMPOSER_ABI_STAMP_H
#define COMPOSER_ABI_STAMP_H

/* Build ABI fingerprint.
 *
 * The board image and the PC simulator are linked from one object file per
 * translation unit, and the SDK's object rules (sdk/libplay/app.mk and
 * sdk/sim/sim.mk) compile without -MMD and never include a .d file.  Before
 * 2026-11-21 a header-only change therefore left every existing object
 * stale: the image could mix two layouts of the same struct, and the first
 * UI frame then wrote past a stack array and hung at boot
 * (ui_knob_slot_t grew from 36 to 48
 * bytes while gen_board_page.o kept the old size).
 *
 * Every header that defines a struct crossing a function or file boundary
 * stamps the sizes and offsets it expects into the .abi_stamp section, once
 * per translation unit.  A stale object carries a different word, so
 * tools/check_abi.py (run by tools/gates.sh and `make abi-test`) fails the
 * build instead of the board hanging after the boot splash.  Stamps are
 * grouped by symbol name, so a header is only compared with itself.
 *
 * Plain C, no libplay: the same header builds for the board and the host.
 */

#include <stddef.h>
#include <stdint.h>

/* One weighted term per size/offset.  Distinct primes keep two layouts from
 * colliding in the xor; the term is a constant expression. */
#define COMPOSER_ABI_TERM(v, weight) \
    ((uint32_t)((uint64_t)(v) * (uint64_t)(weight) & 0xFFFFFFFFu))

/* The stamp is emitted (used) and kept by KEEP(*(.abi_stamp)) in Moth's linker script.
 * A stale object and a fresh one disagree on the value, never on the name. */
#define COMPOSER_ABI_STAMP(sym, expr) \
    __attribute__((used, section(".abi_stamp"))) \
    static const uint32_t sym = (uint32_t)(expr)

#endif /* COMPOSER_ABI_STAMP_H */
