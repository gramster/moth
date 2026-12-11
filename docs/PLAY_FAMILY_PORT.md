# Play-family port of Moth

Status: K66 is the only hardware-tested Moth target. Play RT and Play+ are port targets; no RT image from this repository is ready to install. This plan keeps those targets distinct because they have different application origins and potentially different board wiring.

## Current contracts

| Target | CPU | Stock application origin | External RAM evidence |
| --- | --- | ---: | --- |
| Play K66 | MK66 / Cortex-M4F | `0x00000000` | 32 MiB at `0x70000000` used by Moth |
| Play RT | i.MX RT1062 / Cortex-M7 | `0x60020000` | two 16 MiB SEMC banks at `0x80000000`, `0x81000000` in stock image |
| Play+ | i.MX RT1062 / Cortex-M7 | `0x60030000` | same two-bank address layout in stock image |

The RT/Play+ values above come from the local Play HAL and stock-image analyses in `../play-ce/hal-diagnostic/analysis/`; they are evidence for a port, not proof that a Moth image boots on either physical board. The SDK has M7 probes and input backends, but its production runtime and `apps/composer/app.ld` are K66-specific. In particular, Moth places its vector table and flash configuration at zero, its USB BDT and hot code in K66 SRAM_L, and 32 MiB of application pools in K66 SDRAM. Moving compiler flags alone cannot create an RT image.

## Required implementation

1. **Board selection and image contract.** Keep `k66`, `rt`, and `plus` as explicit build targets. Give each a startup file, vector table, linker layout, application origin, and image packager. Reject a board/image mismatch before packaging or flashing. Keep the existing K66 flash tool restricted to K66; RT updates need their own verified updater contract and recovery path.
2. **Memory and real-time layout.** Map Moth's session, project, and sample pools across the RT SEMC banks; account for their boundaries, cache policy, DMA accessibility, OCRAM/ITCM/DTCM and the hot `.ramfunc` sections. Verify all link addresses, startup copies and zeroing on each target. Measure audio callback budget at 44.1 kHz with the M7 build.
3. **SDK peripheral backends.** Preserve the `play_hal.h` API used by Moth. Port clocks, timing, interrupts, SD reads and writes, EVE display and uploads, pad buses, button mux, encoder, 15 knobs, LED output, SGTL5000/SAI audio DMA, DIN MIDI, USB MIDI and diagnostics. Pure event mapping, FAT32, MIDI parsing and audio math should remain shared. Source candidates and emulator checkpoints exist in `../play-ce/play-hal` and `../playemu`; copy only code whose license and device behavior are understood.
4. **Moth application integration.** Remove direct K66 register and address assumptions from `apps/composer` behind SDK functions or board-specific app modules. This includes CPU meters, SRAM hot-code copying, boot/fault records, USB syslog, the SD firmware updater, and the link script. A Moth image on RT must never call K66 FTFE or USB registers.
5. **Verification.** Preserve the K66 host and hardware behavior. Build a complete Moth image for each board, check vector/reset address and RAM/flash ranges, and boot each in PlayEmu with an SD project and visible UI. Exercise pads, encoders, audio and MIDI through the emulator. Compare physical behavior only after a recovery method is established for each board; emulator success alone is not hardware validation.

## First executable gates

- The current Moth K66 build is the baseline. A complete Arm GNU toolchain is required: Homebrew's `arm-none-eabi-gcc` 16.2 installation here lacks newlib headers. The local 15.3 toolchain now links after size-optimizing the infrequent command handler; `check_ramfunc.py` passes and `make -C apps/composer image` packages the K66 image. This is a build check, not a replacement for hardware timing measurements.
- The Moth SDK submodule was initialized locally from `../moth-sdk` for integration builds. Its public `.gitmodules` URL remains the upstream SDK repository; after SDK changes, update the submodule gitlink to the published SDK commit.
- The SDK now builds separate Cortex-M7 reset probes at `0x60020000` and `0x60030000`. `make -C sdk board-probes-emulator-test` boots each in PlayEmu and verifies its board ID, image origin, and RAM marker. This proves the basic image/startup route, not peripheral operation or a Moth app.
- `make -C apps/port_probe check CROSS=/path/to/arm-none-eabi-` links Moth's real scale quantizer into both M7 images. PlayEmu confirms C-sharp 61 quantizes to D 62 on Play RT and Play+. This verifies one portable sequencer path, not the composer, audio, display, storage, or MIDI.
- The SDK now has an RT/Play+ LPI2C1/2 driver and a TCA8418 keypad backend behind the existing `hal_keypad_*` API. `make -C sdk keypad-probes-emulator-test` checks both buses on each board, including left and right pad press/release. This is an emulator result; the pin mux, clock, electrical timing, and interrupt behavior still need hardware validation. The complete Moth app is not linked to this backend yet.
- The same probe now exercises the RT/Play+ ENC1 main encoder backend through `hal_encoder_*`, checking two clockwise detents and one counterclockwise detent on each emulator. Its XBAR pin route and direction still need hardware validation.
- The SDK has a GPT1 24 MHz reference timebase for RT/Play+ and measures DWT core cycles against it. `make -C sdk time-probes-emulator-test` checks elapsed microseconds, milliseconds, and a roughly 600 MHz core rate on both PlayEmu machines. The emulator models GPT1 and DWT; this has not established the physical boards' clock setup or wired the new timebase into the full composer runtime.
- `make -C apps/port_probe memory-check` boots a production-style M7 startup and Moth's candidate app memory layout at both origins. The probe verifies initialized data, execution from two copied ITCM sections, clearing a dirtied SDRAM section, and read/write across the bank boundary. It also checks eight locations for mirrored banks and confirms a failed `board_memory_init()` stops before touching external RAM or calling the HAL and app. The initializer is an emulator stub; a real SEMC initializer, cache policy, and hardware continuity check are still required before using this layout on a device.
- `make -C apps/composer m7-compile-rt` and `m7-compile-plus` compile all 151 composer application objects for each M7 board in isolated directories. This does not link a full app or validate its peripheral calls. The on-device K66 FTFE updater is excluded from both M7 builds; their updater API reports unavailable until a verified FlexSPI update and recovery path exists.
- A six-second PlayEmu boot of the K66 Moth image reached `hal_spi2_xfer` but produced no EVE frame snapshot. This is an emulator/application integration gap to diagnose; it is not evidence of a K66 hardware regression.
- The PlayEmu stock-firmware runs prove the three emulator machines reach their UIs and accept inputs. They do not yet exercise Moth on RT/Play+.
