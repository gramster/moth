# Play-family port of Moth

Status: Moth is hardware-tested on Play K66 and now boots on Play+. The Play+
display and main encoder work, but pad input is unresponsive and several
buttons and knobs have incorrect or missing physical mappings. Play RT has
complete QEMU integration but four physical custom-image attempts returned
to emergency recovery; stock boot was restored after each. The targets have
different application origins and potentially different board wiring.

## Current verification boundary

Firmware staging and installation use the board-neutral `hal_fw_update.h`
SDK API. Moth owns SD file discovery, staging memory and progress UI; the SDK
owns image validation and board-specific installation. The K66 updater accepts
validated PPF images. RT and Play+ report the updater unavailable until their
bootloader acceptance and recovery procedures have been verified. The M7
application images do not link the K66 flash writer.

Moth's composer and port-probe M7 build targets now read CPU flags, board
defines, application origins and flash-window lengths from the SDK source
manifest. Moth keeps its own linker pool partitions and application policy.
The SDK's offline M7 packager reads the same origin and window values; SDK
host tests compare those values with its C board API.

| Target | Build | PlayEmu QEMU | Physical device |
| --- | --- | --- | --- |
| Play K66 | Packaged image | Project and sample resume, both keypad buses, all 15 knob slots, USB and DIN MIDI input/output, EVE swaps and audible PCM in QEMU | Moth baseline tested |
| Play RT | Linked development ELF, raw binary and offline update candidate | Project and sample resume, both keypad buses, Shift, all 15 knob slots and encoder input, USB and DIN MIDI input/output, EVE swaps, audible PCM; standalone SDK peripheral probes | First Moth update attempt entered a repeated flash / valid-firmware prompt loop; no app boot observed |
| Play+ | Packaged hardware candidate | Project and sample resume, both keypad buses, Shift, all 15 knob slots and encoder input, USB and DIN MIDI input/output, EVE swaps, audible PCM; standalone SDK peripheral probes | Moth boots and displays its UI; main encoder works, but pads do not respond and button/knob mappings need physical survey |

`make -C apps/composer k66-integration`, `m7-integration-rt` and `m7-integration-plus` run Moth in PlayEmu QEMU. The host build of `tools/make_qemu_project.c` only creates a project fixture with Moth's production serializer; it does not run Moth's host simulator. The QEMU image mounts a disposable FAT32 card under ignored `build/` and never copies factory SD content into git.

All three integration gates now send USB MIDI CC7 to the running app and verify its track volume changes, then press Play and verify USB MIDI Start and Clock output. They press Stop, verify USB MIDI Stop, and confirm that the final half-second of recorded PCM is silent. They turn every panel knob and verify its individual ADC slot changes. They enter MIX from the right keypad, toggle track mute from the left grid, then select tracks from both right-side track columns. This checks the complete app path in QEMU, including enumeration and the SDK transport. It does not establish behavior with a physical USB host, port, or control wiring.

The RT and Play+ full-app gates also capture the decoded LED frame emitted by
Moth, require lit paired pads, and verify that entering MIX changes the frame.
This tests the app-to-SDK LED path in PlayEmu. Physical color order and pad
wiring still need direct checks.

`make -C apps/composer save-integration-k66 save-integration-rt
save-integration-plus` copies the generated card into a separate ignored image
for each board, changes track mute and solo through the panel, saves the
project, restarts QEMU with that same card, and verifies both edits were
restored. This caught an application boot bug: the project loader restored
mute/solo, but the UI's later initialization cleared its masks and wrote the
cleared values back into the loaded project. The shared Moth initialization
now seeds those masks from the project before applying audibility. All three
save/reboot gates pass in QEMU; physical SD writes and power-loss recovery
remain unverified on RT and Play+.

`save-interruption-k66`, `save-interruption-rt` and
`save-interruption-plus` stop QEMU after at least `SAVE_CUT_PCT` percent of a
new project has been written to its temporary file. They compare the old
`COMPOSER.SYN` with an independent read-only FAT32 reader, restart Moth,
verify it loaded the old edit state, and confirm the interrupted `.TMP` file
was removed. The three boards passed cuts at 1%, 50% and 90% of the write.
This checks the write phase in PlayEmu; it does not establish physical media
flush behavior or cover every point in the final rename sequence.

`live-save-k66`, `live-save-rt` and `live-save-plus` start playback from the
generated project, save it to a disposable card while transport stays running,
and check that the WAV recording contains nonzero audio during the save and a
quiet tail after Stop. They also require callbacks to advance, zero reported
underruns and a worst ISR below the board's QEMU period. All three pass; the
virtual cycle budget and SD latency are not physical timing measurements.

The M7 gates also read the SDK's callback and ISR cycle counters and SAI
underrun count during project playback. They require at least 256 callbacks,
zero underruns and a worst recorded ISR below the 128-frame deadline. In the
current QEMU model the calibrated period is about 1.74 million cycles; one run
recorded worst ISRs of 1,094,400 cycles on RT and 1,027,200 on Play+. These are
virtual DWT cycles, useful as an emulator regression check but not a measured
physical 44.1 kHz budget. Physical timing and cache behavior remain open.

For a physical timing check on macOS, `tools/hil_usb.py devices` lists
CoreMIDI endpoints. `tools/hil_usb.py soak --port Play --seconds 60 --stress`
sends PING/STATS, notes and CCs, reads one-second telemetry, and fails on
reported underruns or maximum audio CPU above 95%. Choose a more specific
`--port` substring if multiple Play endpoints are connected. The tool builds
its native CoreMIDI bridge into ignored `build/` on first use. Linux uses ALSA
rawmidi (`--port hw:C,D,S`). This prepares the test; neither M7 board's
physical callback deadline, USB MIDI path or flash recovery is verified.

### Physical update and recovery evidence

On 2026-12-11, the first physical RT Play attempt used
`PolyendPlay_MothRT.ppf` (SHA-256
`a65d67c42f1139403e04a979e61995c17e962305d6047cfc746c2a4868c42eb5`).
The file appeared in the stock update menu after adopting the
`PolyendPlay` filename prefix. The device flashed, rebooted directly into
emergency reflash without a reset-button press, then repeatedly displayed
“Insert SD card containing a valid firmware file” and flashed again. No Moth
boot was observed. The same PPF's K66 stream matches stock byte for byte;
PlayEmu extracts and boots its RT stream, so the cause remains in the
physical update/boot path or a hardware dependency. Do not retry this
candidate on hardware. The user subsequently confirmed that stock firmware
boots normally. Automatic emergency reflash occurred; a recessed-reset
recovery was not needed. The exact stock-restoration steps were not recorded.

A separate, small RT display diagnostic in
`../play-ce/hal-diagnostic/play-rt` was also flashed on the same device. It
uses the same dual-stream SDK packager, preserves stock K66 bytes, pads the RT
stream to the stock extent, and avoids Moth's SDRAM, SD and audio
initialization. It too rebooted into emergency recovery without showing its
display. Stock-only recovery then restored normal stock boot, as the device
owner confirmed. Both failed images omit the early WDOG1, WDOG2 and RTWDOG
handling present in Tracker CE and stock RT firmware. The K66 Moth entry
disables its watchdog immediately; the M7 SDK entry did not at the time of
those first two tests.
The RT packager also re-emits RT HEX records; FreePlay's in-place patcher
preserves the stock PPF record layout, although FreePlay's RT Play version has
not been physically tested. These are candidate boot-path explanations, not
identified causes. See `../play-ce/hal-diagnostic/analysis/play_rt_boot_failure.md`.

SDK commit `7a0352e` now disables the inherited WDOG1, WDOG2 and RTWDOG and
stops SysTick in the shared M7 startup, before data initialization. The
original stock RT reset entry calls its watchdog initializer at
`0x6002e258` before copying data. With the updated SDK, the RT and Play+
memory probes and both full Moth integration gates pass in PlayEmu. That
startup revision alone has not established a physical boot. The stock RT
application passes the selected filename to the bootloader through `/Firmware/_fwinfo` and
resets; the supplied PPF starts at `0x60020000` and omits the bootloader's
validation code. A device-specific CRC or signature rule therefore remains
unresolved.

SDK commit `1262251` also preserves the stock RT PPF's HEX record layout
when `--stock-play-ppf` is supplied. A stock RT binary round trip reproduces
the entire stock PPF byte for byte. The third, now-failed Moth package had SHA-256
`5ed9d3b4065f2b94e8a69da5f62e00653bf8aba9efee87fe75f6ed3bf712f280`.
PlayEmu independently extracted its 703,260 linked application bytes and
54,600 erased padding bytes from the unchanged stock-sized RT window; the
full project, input, MIDI, display, LED and audio gate passed. The device
owner flashed that exact hash and it too returned to emergency recovery.
Stock boot was restored afterward. Read-only inspection of the mounted card
confirmed the PPF hash but found no updater status file or log. The original
failed Moth image had the same filename but a different hash.

The three failed RT images all placed the reset handler at `0x60020401`,
application offset `0x400`; stock Play RT uses `0x6002032d`. SDK commit
`dc4dd08` narrows the vector table to IRQs 0..175, covering the RT1062's
named sources through 173, and moves Moth's reset to `0x60020301`. The
packaged RT image and full Play+ app pass their QEMU gates with this change.
The current offline package has SHA-256
`40f03e4394f047fb4b2a885e80750d60ee689da10df38541fddbbc8e8e154ef0`.
The device owner flashed this exact hash; it also returned to emergency
recovery, and stock firmware booted normally afterward. The combined PPF
structure matches stock: byte-identical K66 stream, identical RT record
positions and lengths, valid checksums, and one updated RT start record.
This rules out a missing K66 companion or different HEX record structure as
the immediate cause. The RT bootloader's image acceptance rules remain
unknown. Tracker CE's i.MX build emits a plain Intel HEX `.ptf` directly
with `objcopy`, without an application signing or CRC step, and passes the
selected filename to its bootloader via `/Firmware/_fwinfo`; its bootloader
rules have not been shown to match Play's.

For the first physical Play+ trial, SDK commit `549aa12` adds a validated
single-stream Play+ package using the user's stock 1.3.0 HEX record layout.
That stock PPF matches the one on the mounted Play+ SD card, SHA-256
`535a903dffea93b9e624c7d0f613823812f7f7b1df74c91e93e3e93e8de94876`.
The generated `apps/composer/build/lp_m7_plus/PlayPlus_Moth.ppf` has SHA-256
`fd0867d7ddd1dcb0713ccf2d80ebe7c828de3540336d2d2c5d9dae8ef593a457`.
The SDK's stock-image round trip is byte-identical, and PlayEmu's independent
extractor recovered the linked 703,116 Moth bytes plus 741,336 erased bytes.
The complete packaged Play+ project, controls, LED, MIDI, display and audio
gate passed. In the first physical Play+ test, the update progress reached
100% and stayed there. After a power cycle, the screen was black. The device
owner restored stock successfully through emergency reflash. Do not retry
this Moth image unchanged. Reaching 100% does not establish that Moth's reset
handler ran. The stock Play+ reset entry programs FlexRAM allocation
`0xAAAAAAFD`, while the SDK uses `0xAAAAFF55` for both M7 boards. The SDK's
SEMC initialization also runs before display setup and loops on clock/SEMC
failure. QEMU's synthetic bootloader clock handoff cannot settle either
physical question. A display-only diagnostic that avoids SEMC is staged in
`../play-ce/build/playplus-hardware-check/PlayPlus_Disp_01.ppf` for the next
hardware test. That diagnostic booted to a blue screen immediately after
flashing, but did not restart after USB-C power was disconnected and
reconnected, even with the normal power-button hold. This narrows the
failure to a cold-boot difference. Stock Play+ configures GPIO1_IO22 and
GPIO1_IO27 as outputs initially low; Tracker CE labels those same pads
POWER_SET and POWER_RESET in a related board pin inventory. The diagnostic
never configured them. A follow-up image that applies the stock-observed
levels before the display probe is staged at
`../play-ce/build/playplus-hardware-check/PlayPlus_Pwr_01.ppf`. Its physical
test still failed to start after a full power disconnect. Its reset handler,
however, did not configure FlexRAM before using a stack at `0x20058000`, so
that result does not isolate the power outputs. A revised diagnostic at
`../play-ce/build/playplus-hardware-check/PlayPlus_Boot_01.ppf` sets the
stock Play+ FlexRAM allocation at the very start of reset, then configures
the candidate power outputs. Physical cold-boot validation is pending; the
SDK power-latch contract remains unconfirmed.
The FlexRAM-configuring diagnostic booted to blue immediately after update,
but after a full USB-C power disconnect the display was black while its
backlight came on. This rules out a simple loss of power. The display driver
requires an already running PLL2 or USB1 source and returns early if none is
available; a firmware-update boot may inherit one that cold boot lacks. A
stage-reporting image at
`../play-ce/build/playplus-hardware-check/PlayPlus_Stage_01.ppf` uses two
FT81x power-down pulses before clock/SPI access and repeats its display error
status as a pulse count. Its physical result is pending.
It showed blue after update, but its cold boot showed a steady backlight
without observed pulses. Because the update boot was not watched for pulses,
the marker remains unvalidated. A follow-up diagnostic at
`../play-ce/build/playplus-hardware-check/PlayPlus_Stg2_01.ppf` adds the
stock-style watchdog disable and a longer power-down interval to validate
the marker on the update boot before interpreting cold behavior. The owner
does not have an SWD probe; no reset PC or fault register has been captured.
The watchdog-aware, long-marker follow-up failed even on the warm update
path, with a solid backlight and no blue. It changed both the watchdog
sequence and the display power-down duration. The next diagnostic at
`../play-ce/build/playplus-hardware-check/PlayPlus_Wdog_01.ppf` keeps the
previous warm-working display sequence and adds only the same watchdog
sequence used by Moth's M7 startup. Its warm update result will isolate
whether that startup routine is implicated.
The watchdog-only diagnostic returned to blue after the warm update and
black with a lit backlight after cold start. No FT81x power-down pulses were
visible on either boot, so that signal cannot identify the cold reset stage
on this unit. This clears the watchdog routine as the cause of the stage2
warm regression; the long power-down interval is the remaining changed
behavior. In
PlayEmu's bare reset state, the watchdog-only diagnostic reaches `main()`
but reports display status `6` because no accepted PLL/PFD source is active.
The emulator's reset clock state is not proof of the physical bootloader's
handoff. Physical cold-start PC, fault status and mailbox remain unread.
In bare PlayEmu QEMU without the synthetic clock handoff, the current Moth
Play+ image stops before `hal_init()` with mailbox code `0x105`: the SDK
refuses to retune PLL2 while FlexSPI selects the shared SEMC pre-clock. That
is a deliberately conservative safety check, and QEMU's all-zero reset
clocks are not evidence that the physical bootloader gives Moth the same
state. The Play+ has no separate visible status LED, but its pads could
display a boot error once the LPSPI4 clock is available. A minimal
display-plus-pad-LED transport image is staged at
`../play-ce/build/playplus-hardware-check/PlayPlus_LedM_01.ppf` for physical
warm-path validation before adding SDK pad error codes.
The physical pad diagnostic did light the top-left pad green and showed a
blue display after the update. After full power removal, its backlight lit
but neither the display nor pad did. SDK commit `620d3e0` adds an optional
`LIBPLAY_BOOT_PAD_MARKER` diagnostic at the SEMC initialization boundary.
The separate Play+ Moth diagnostic image enables it; ordinary SDK builds do
not. A green top-left pad means SEMC initialization returned success. A
colored top-left pad with up to 15 additional green pads encodes a failure
class and low nibble. The marker requires PLL2 PFD2, so no light on cold
start would remain ambiguous. The diagnostic image is
`apps/composer/build/lp_m7_plus_pad/PlayPlus_MothPad.ppf`, SHA-256
`82731462d14e7bd33ef99c4bdc6c88e58af31fd160014587d76ba6970c1059f0`.
It passed the full Play+ Moth QEMU integration and stock-layout package
extraction checks. On the physical Play+ it stalled on the updater's 100%
screen with the top-left pad green. After full power removal and restart,
the screen was black and the top-left pad again lit green. Therefore the
reset handler and SEMC initialization complete on both paths; the failure is
later in startup. SDK commit `9af95ad` extends the opt-in marker with a
stage count: one pad after SEMC, two after SDRAM BSS clear, three after time
calibration, four after exception setup, five after USB, six after input,
seven after SysTick and eight before Moth's `main()`. The staged image is
`apps/composer/build/lp_m7_plus_pad/PlayPlus_Stages_01.ppf`, SHA-256
`7a978549ed86aee80eba64095ec97f7104d941a7e6b4325c4d838daddf4948aa`.
It passed the full Play+ QEMU integration and package extraction checks.
For the first deterministic emergency update, the SD card's `/Firmware`
contained only this image under the stock-style filename `PlayPlus_v1.3.0.ppf`;
original firmware files were moved to `/Firmware-inactive`. The true stock
1.3.0 file remains separately at
`/Users/gram/Downloads/PlayPlus_CE_First_Hardware_Test/01_stock_recovery/Firmware/PlayPlus_v1.3.0.ppf`.
The first stage image stopped at two green pads on both warm and cold boots.
This confirms SDRAM BSS clear but does not yet prove where execution stopped.
SDK commit `257a3d0` places new markers around the timer:
three pads immediately before `hal_init`, four after its initial debug-state
writes, five after GPT1/DWT initialization and six after successful cycle
calibration. A failed calibration requests all 16 green pads. Seven through
ten mark exception, USB, input and SysTick setup; eleven marks the call to
Moth's `main()`. The second image is
`apps/composer/build/lp_m7_plus_pad/PlayPlus_Stages_02.ppf`, SHA-256
`2a0662551821dec266cb9d9bacb8a05e243ec99a179a3dc7c799a9aada07ead0`.
It passed the full Play+ QEMU integration and package extraction checks and
was staged as the card's sole `/Firmware/PlayPlus_v1.3.0.ppf`. The first stage
image is archived as `/Firmware-inactive/PlayPlus_Stages_01.ppf`. The second
image again left two green pads on hardware. This repeated result suggests
later marker frames are not replacing the second frame, so it does not yet
identify the timer as the failure point. SDK commit `22cad97` adds an opt-in
diagnostic rearm of the LPSPI4/DMA LED sender after each stage frame. The
third image is `apps/composer/build/lp_m7_plus_pad/PlayPlus_Stages_03.ppf`,
SHA-256 `a944cbb25cbf6b69f500ac375ac456a3466656d840cea9d60c575f486b8a3050`.
It passed Play+ QEMU integration and package extraction and was staged as the
card's sole `/Firmware/PlayPlus_v1.3.0.ppf` for its physical test.
The third image again left two green pads on hardware. The LED sender's
rearm did not resolve the repeated-frame ambiguity. SDK commit `769e270`
allows a diagnostic build to emit exactly one chosen stage. The next image
emits only stage three, immediately before `hal_init()`, as three green pads:
`apps/composer/build/lp_m7_plus_pad3/PlayPlus_Once03.ppf`, SHA-256
`0efbd67f18f439b1d1a08895f1841c45a8160c016c984683411281a41f237ca1`.
It passed Play+ QEMU integration and package extraction and is staged as the
card's sole `/Firmware/PlayPlus_v1.3.0.ppf`. On hardware it lit three green
pads, confirming execution reaches the call to `hal_init()`. The next
one-shot image emits only six green pads after successful GPT1/DWT cycle
calibration: `apps/composer/build/lp_m7_plus_pad6/PlayPlus_Once06.ppf`,
SHA-256 `c0b267c56b7155324f0e5690561e500e9b6473be62d3a23f9dbcce40692c7884`.
It passed Play+ QEMU integration and package extraction and is staged as the
card's sole `/Firmware/PlayPlus_v1.3.0.ppf`. On hardware it lit no pads,
which does not distinguish a reported calibration failure (the image filtered
out that marker) from an earlier stall. SDK commit `44a2f13` allows two
mutually exclusive one-shot outcomes. The next image emits six green pads
when calibration succeeds, or 16 green pads if it returns failure:
`apps/composer/build/lp_m7_plus_timer_result/PlayPlus_TimerResult.ppf`,
SHA-256 `6b2b39006bf3871009c144fc816cb3f06b093d776558ec34437568342fec9211`.
It passed Play+ QEMU integration and package extraction and is staged as the
card's sole `/Firmware/PlayPlus_v1.3.0.ppf`. On hardware it lit no pads,
so neither calibration result marker was sent. The next one-shot image
marks the return from `hal_time_imx_init()` alone, before calibration, as
five green pads: `apps/composer/build/lp_m7_plus_pad5/PlayPlus_Once05.ppf`,
SHA-256 `cba29af241886acda48d450d52680c45d74128a8e6f479d9c84bb6968a8219a7`.
It passed Play+ QEMU integration and package extraction and is staged as the
card's sole `/Firmware/PlayPlus_v1.3.0.ppf`. On hardware it lit five pads,
confirming `hal_time_imx_init()` returns. Neither the success nor failure
marker after `hal_time_imx_calibrate_cycles_per_us()` lit in the preceding
image. SDK commit `7405fe2` adds an opt-in counter-motion probe before that
calibration routine. It samples GPT1 and DWT across a short bounded loop,
then sends exactly one frame and halts: 12 green pads mean both counters
advanced; 13 means GPT1 stayed still; 14 means DWT stayed still; 15 means
both stayed still. The image is
`apps/composer/build/lp_m7_plus_counter_probe/PlayPlus_CounterProbe.ppf`,
SHA-256 `da29fe4e77a0f3e4c79e068ff067e8da272f142d9fc1ff8e487a7c24773dc024`.
The package extracted to the linked binary and was staged as the card's sole
`/Firmware/PlayPlus_v1.3.0.ppf`. The probe deliberately halts before Moth,
so it does not run the full-app QEMU integration gate.
The physical counter probe showed 13 green pads: DWT advanced but GPT1
did not. The original GPT setup selected the 24 MHz oscillator but omitted
the software reset and enable-mode initialization in NXP's GPT sequence.
SDK commit `8464cdc` adds those steps and an opt-in guard that checks GPT1
motion before calibration. The next full Moth image is
`apps/composer/build/lp_m7_plus_gpt_fix/PlayPlus_GptFix.ppf`, SHA-256
`d63462144c7cc59b30e8325edd27c0c772faa5d5fe0bad9e198d642074e010c6`.
It passed Play+ QEMU integration and package extraction, and is staged as
the card's sole `/Firmware/PlayPlus_v1.3.0.ppf`. If GPT1 still does not
move, it will halt with 13 green pads; if calibration returns failure, it
will halt with 16. Eleven pads mark the call to Moth's `main()`.
The GPT reset image again left 13 pads on hardware: the oscillator-backed
GPT1 count did not advance. Tracker CE's i.MX port uses SysTick and DWT for
general timekeeping and QTMR for scheduled MIDI clock callbacks; it does not
use GPT1 for `micros()`. Its board clock setup also explicitly starts and
selects the 24 MHz oscillator. SDK commit `7e2bb7e` adds a one-shot probe
of GPT1's clock gate, control register and alternate peripheral-clock input.
It sends 12 green pads if GPT1 advances on `ipg_clk`, 13 if it still does not,
14 if the GPT gates read back closed, and 15 if the oscillator-mode control
bits do not read back. The probe image is
`apps/composer/build/lp_m7_plus_source_probe/PlayPlus_SourceProbe.ppf`,
SHA-256 `f5569afd6f9543bdec743304880b6e466596df49585f43ec17f3302ccdfda5bf`.
It deliberately halts before Moth, passed stock-layout package extraction,
and was staged as the card's sole `/Firmware/PlayPlus_v1.3.0.ppf`.
The physical source probe lit 12 pads, confirming GPT1 counts from
`ipg_clk` while its 24 MHz oscillator input remains stopped. SDK commit
`0782630` now tries the oscillator first and falls back to a prescaled IPG
clock, deriving its rate from the live CCM clock tree. PlayEmu previously
hardcoded 24 MHz for every GPT source; its model was updated to use the
CCM-derived IPG rate. The full Moth integration passed in QEMU with both
the normal oscillator path and a forced IPG path. The next physical image is
`apps/composer/build/lp_m7_plus_ipg_fallback/PlayPlus_IpgFallback.ppf`,
SHA-256 `0eefdcddac460a384210a0c9d06a7eed30a2e93e49d7f13be3aeb558a0930d6d`.
It passed stock-layout package extraction and is staged as the card's sole
`/Firmware/PlayPlus_v1.3.0.ppf`. Its diagnostic guard shows 13 pads if GPT1
still does not move, 16 if calibration fails, and 11 on entry to Moth's
`main()`.
The first IPG fallback image lit 16 pads on hardware: the early guard saw
GPT1 move, but cycle calibration returned zero. SDK commit `6366d0e` now
distinguishes its failure reasons. The next image is
`apps/composer/build/lp_m7_plus_ipg_fallback/PlayPlus_IpgError.ppf`, SHA-256
`76d8f3381974a34becf8541b5750e99766eb984bed567dbccad28c7bd8eefd4b`.

The physical result was 15 pads: the inferred GPT tick rate makes the
measured core rate exceed 1200 MHz. This does not establish a faster CPU;
the GPT reference rate may be wrong. A one-shot ratio probe now displays the
observed DWT cycles per GPT tick as a 16-bit pad pattern, least significant
bit at the top-left pad. It does not use the inferred GPT rate for the
measurement. The corrected image was staged as the card's sole active
firmware, packaged against
the preserved stock Play+ 1.3.0 layout, SHA-256
`6ff91e883a87ca0bf1c19cb74f068d3df3586a9be0f55217f024eacde0d51718`.
Its source image is
`/Volumes/EXT4T/gram/repos/moth/apps/composer/build/lp_m7_plus_ratio_probe/PlayPlus_RatioProbe.ppf`.

The ratio probe lit pads 2, 3, 5, 11, and 15 (one-based) on both warm and
cold boot. This encodes 17,430 DWT cycles per GPT tick. It establishes a
much slower timer tick than the SDK's estimated roughly 1 MHz fallback,
but alone does not identify the CPU clock. SDK commit `bf9c3e4` adds a
combined one-frame probe: red pad bits report the GPT prescaler register,
green bits the current DWT/GPT ratio, and blue bits a ratio after selecting
the GPT's independent 32 kHz clock with no prescaler. A zero-count source
reports all 16 bits set. The new image was staged as the sole active
firmware, SHA-256
`688fd552db9a33d48e784cc184bdc037c0aa939dbdd396d7e244ab84989e400d`.
Its source is
`/Volumes/EXT4T/gram/repos/moth/apps/composer/build/lp_m7_plus_clock_probe/PlayPlus_ClockProbe.ppf`.

The combined probe showed, in one-based pad order, blue at 1, white at 2,
green at 3, off at 4, green at 5, red at 6, off at 7, purple at 8, off at
9, red at 10, green at 11, red at 12–14, green at 15, and off at 16.
The physical Play+ LED chain swaps the red and blue channels of the SDK's
provisional mapping. Decoded by the actual wire colors, the GPT prescaler
register is 131 (divide by 132), the existing-source ratio is 17,430
DWT cycles/tick, and the 32 kHz source ratio is 15,010 DWT cycles/tick.
The 32 kHz GPT source works. Assuming a 32,768 Hz reference, those ratios
suggest a roughly 492 MHz core and 3.7 MHz GPT peripheral input; absolute
rates remain unverified because the low-frequency reference has not been
measured independently.

SDK commit `11f8cbc` tries the working 32 kHz source before the IPG fallback
when the 24 MHz GPT input is stopped. It calibrates DWT against the 32 kHz
counter and uses DWT for microsecond resolution, and it corrects the Play+
LED red/blue mapping. PlayEmu now models that GPT source. Both M7 SDK time
probes pass in QEMU with the 32 kHz path forced, and the full Moth Play+
integration passes with that forced path and with the hardware candidate's
normal path. The full candidate was the first physically working Moth image,
SHA-256 `e02351bbe35d75dc5b975e9900fe994c9a08cfe15654ea9b374f8597d4114418`.
Its source is
`/Volumes/EXT4T/gram/repos/moth/apps/composer/build/lp_m7_plus_32k_fallback/PlayPlus_32kFallback.ppf`.
Green pad stages 6–11 cover timer calibration through entry to Moth's
`main()`; 12–16 report timer failures.
On physical Play+, this image boots Moth and renders the UI. The main
encoder responds, and some buttons and knobs respond with incorrect or
incomplete mapping. Pads have shown no response. The first survey build,
gated by `COMPOSER_INPUT_SURVEY`, attempted to report SDK keypad status and
raw pad, button and knob IDs as transient Big Type labels. Its source image is
`/Volumes/EXT4T/gram/repos/moth/apps/composer/build/lp_m7_plus_input_survey/PlayPlus_InputSurvey.ppf`,
SHA-256 `f10840411dffb4c672eae8656ab8f8f73ff15c0d8b6f9f82767fb5cf4373bb3f`.
On the physical Play+, its pad LEDs rendered Moth's frame but the display
stayed black, briefly showing a faint horizontal line when controls moved.
That result does not establish whether keypad polling or button mapping
worked. The same image drew the Big Type UI in QEMU, exposing a physical
display path discrepancy.

The replacement survey skips the Big Type splash and font upload and draws
eight rows with the EVE ROM font. It shows keypad readiness, both CFG bytes,
error/poll counts, the last I2C error and event count, and the last raw pad,
button, knob or main encoder ID. Normal input actions are suppressed. The
replacement is
`/Volumes/EXT4T/gram/repos/moth/apps/composer/build/lp_m7_plus_input_survey_rom/PlayPlus_InputSurveyROM.ppf`,
SHA-256 `b6b1a27c4f09911ff483da48911c6ee5f09722d7e7820a97c43929871a0b3e8f`.
The extracted application matches the compiled binary; QEMU's EVE display
list contains the expected survey text, although PlayEmu's screenshot
renderer does not draw the EVE ROM font. On physical Play+, the text survey
showed `R0 00/B9 E2`, `I2C 00000007 EV 0`: LPI2C1 failed during keypad
configuration, while LPI2C2 read back `0xB9`. The SDK previously treated
that partial failure as all pads unready. Pressing several pads was followed
by a crash; its cause is not yet known. The subsequent cold boot had a black
display, consistent with the existing cold-start display failure.

The survey also exposed duplicate raw control IDs: top-row knobs produced
`0/8`, `1/9`, `2/10`, `3/11`, `4/12`, and the next row `5/13`, `6/14`;
several buttons similarly alternated between IDs whose mux codes differ by
eight. Play and several other buttons, the last five knobs, and all pads
did not register. Stock Play+ v1.3.0 decompilation confirms the SDK's four
mux select GPIO pins and bit order, and confirms its nonsequential button
code table. A full QEMU run identified the actual conflict: the SDK's ENC1
initializer cleared GPIO2_IO17's output direction after the control scanner
set it. XBAR input 17 is a different signal. The SDK now keeps GPIO2_IO17
as an output, uses the stock GPIO set/clear registers for mux selection,
and counts mismatches between selected and observed pin levels. PlayEmu now
models output readback in GPIO2 PSR. A full QEMU run reports zero mismatches
and passes project, control, LED, USB MIDI, display, and audio checks.

The next survey also polls the configured keypad chip even when its peer
fails. It encodes the failing LPI2C status register in `last_error` so the
left-bus cause can be distinguished from a FIFO timeout or NACK. Its source
image is
`/Volumes/EXT4T/gram/repos/moth/apps/composer/build/lp_m7_plus_input_survey_muxdiag/PlayPlus_InputSurveyMuxDiag.ppf`,
SHA-256 `a833397a2c67f42da33a556a865f1bcf12695432be59d0ab318c5fa3659e8a12`.
The extracted image matches the compiled binary. It was flashed as the sole
active firmware on the Play+ card. Its display was blank immediately after
the update, before input could be tested. A comparison of the compiled ROM
survey and mux diagnostic shows both bypassed the large font upload, so that
path does not explain the different physical results. The pad frame in a
photo of the blank state shows the app reached its running loop, but does not
establish whether the display or input path failed. SDK commit `4c5b9f2`
also limits polling of a partially
configured keypad to one attempt every 20 ms, and a host test verifies the
configured chip still delivers events.

The next candidate retains the ROM-font survey and waits three seconds
before keypad polling, separating startup display behavior from later input
activity. It was staged as the card's sole active firmware and byte checked
before eject. Its source is
`/Volumes/EXT4T/gram/repos/moth/apps/composer/build/lp_m7_plus_input_survey_delay/PlayPlus_InputSurveyDelay.ppf`,
SHA-256 `6786b5ee289d35adf386e65ff99e738b60db55e7820b44837ae39c09f5fb65c6`.
Its extracted payload matches the compiled image. In QEMU with the new
`PLAY_I2C1_NO_KEYPAD=1` fault injection, the ROM-font display list continues
to update after the delay while LPI2C1 NACKs and LPI2C2 remains available;
the survey shows `R0 00/B9`, `I2C 00040102`, and `M 0/0/0/0`.

Polyend's [Play emergency-update instructions](https://backstage.polyend.com/t/how-do-i-perform-the-emergency-flashing-procedure-with-polyend-play/284)
say to put a `.ppf` in the SD card's `/Firmware` folder, hold the recessed
rear reset button while powering on, and let the device install a firmware
file chosen at random from that folder. The [Play+ Essentials manual,
page 42](https://polyend-website.fra1.digitaloceanspaces.com/wp-content/uploads/2023/11/01111638/Polyend-Play-Essentials-1v2v0c.pdf#page=42)
describes a similar recessed-reset recovery and explicitly says its file
choice is random. For a deterministic stock recovery trial, use a separate
card whose `/Firmware` folder contains only one known-good official `.ppf`
for that exact product. Keep the original project/sample card separate.

The normal stock menus select a named update file: [Play's published update
guide](https://polyend.com/downloads/play-downloads/) and the [Play+ download
instructions](https://polyend.com/downloads/play-plus-downloads/) both place
the `.ppf` in `/Firmware` and select it from Firmware Update. Moth's M7
application does not yet offer an on-device updater; after installing it, the
recessed-reset path would be the documented way back to stock. The manuals
establish a procedure, not acceptance of a Moth-generated image. Stock-only
recovery succeeded on the physical RT Play after the first two failed
custom-image attempts, and normal stock boot returned after the third;
Play+ emergency recovery succeeded after the failed Moth attempt. Keep the SDK's M7
`hal_fw_update_available()` false until acceptance and recovery are observed.

`make -C apps/composer display-parity-integration` additionally turns the
main encoder on all three boards, captures the final EVE Source page, renders
each capture with PlayEmu, and compares the pixels. The three pages match
byte for byte in QEMU. This checks visible application output for the tested
UI state; other screens and physical panel behavior remain separate checks.

The M7 SDK now implements the general EVE dump read for RAM_G, RAM_DL and
registers. RT/Play+ probes check a RAM_DL word and an out-of-range read.
Moth's old display-list capture was unreachable (`g_ui_page` is never changed
from its initial REST value), so that raw EVE access and its unused SDRAM
buffer were removed from the app. The active LIQUID insert UI uses the shared
FX board; its visual behavior still needs broader page coverage.

The separate `din-integration-k66`, `din-integration-rt` and `din-integration-plus` gates boot the full Moth app with an emulated UART and a serialized project. They send CC7 over DIN and verify a track level change, then check MIDI Start, Clock, and Stop bytes after panel Play/Stop. This establishes the app-to-SDK UART path in QEMU; physical jack wiring, polarity, and timing remain untested on RT Play and Play+.

The new full-app pad gate exposed a K66 PlayEmu I²C fault: the emulated C1 repeated START bit stayed set across reads, corrupting the TCA8418 CFG readback. PlayEmu now treats repeated START as a self-clearing command. K66 Moth keypad events and all three stock panel input smoke tests pass after the correction. The K66 SDK also now increments its documented keypad event counter, matching the existing M7 backend.

The separate sample gates generate a PCM16 WAV and a serialized sample-track project, then verify that all three boards restore the file from `SAMPLES/` and produce audible PCM. This exposed a K66 PlayEmu SD write fault: the SD controller raised its write-ready flag only for the first 16-word burst of a 512-byte block. The resume record write then stalled and left the card unable to open the sample. PlayEmu now reasserts write-ready while its data port has space, matching its existing read-ready handling. The sample gate covers that write followed by a nested file read. Factory sample libraries, sample editing, and long-running stability remain untested.

The M7 control mux pin route has stock pin-mux support, but channel order, knob direction, and the extra Play+ button's physical role still need confirmation. Stock Play RT and Play+ ADC traces show channels 13 and 5 on ADC1; the SDK now uses that route, and both full-app QEMU gates observe changing raw samples and main encoder detents. The SDK reports the separate Play+ GPIO1_IO20 input as an unnamed button event; a full-app QEMU gate checks press and release through that path. Manual control behavior and audible output remain under test. The M7 firmware update container and safe recovery procedure also remain unknown.

The RT1062 has 512 KiB of configurable FlexRAM shared by ITCM, DTCM and OCRAM, plus a separate 512 KiB OCRAM block. The SDK reset entry now selects 128 KiB ITCM, 256 KiB DTCM and 128 KiB FlexRAM OCRAM before using either TCM. Moth's M7 linker uses those bounds; its current ITCM image ends at `0x0000f378`, DTCM static data ends at `0x20026c1c`, and the stack starts at `0x20040000`. Both M7 QEMU integrations read back the expected GPR16/GPR17 settings. This fixes an earlier linker layout that permitted 512 KiB in each TCM, which cannot coexist on physical RT1062 hardware. The emulator still does not enforce FlexRAM address bounds, and physical memory behavior remains untested.

`make -C apps/composer m7-package-rt m7-package-plus` generates offline Intel HEX candidates using the SDK packager. It rejects an ELF built for the other board even when the reset address falls within both flash windows. The generated files are structurally checked but are not installable images: original Play RT may require a K66 stream in the same update, and neither board's loader acceptance and recovery path has been tested with Moth.

For original Play RT, pass `RT_STOCK_PPF=/path/to/your/PolyendPlay_v1.6.0.ppf`
to `m7-package-rt` to preserve the user's stock K66 stream byte for byte and
append Moth's RT stream. The SDK checks both source streams, their checksums,
ranges, vectors and K66 flash configuration before writing the offline file.
Without this variable it still emits a single RT stream for inspection. No
Polyend firmware content is committed or bundled. A structurally valid
two-stream file does not prove bootloader acceptance or safe recovery, so it
remains an offline candidate.

`m7-package-integration-rt` (with `RT_STOCK_PPF` set) and
`m7-package-integration-plus` run PlayEmu's independent PPF extractor, compare
its application bytes with the linked Moth binary, and boot the extracted
bytes through the full project, controls, MIDI, display and audio QEMU gate.
Build PlayEmu's QEMU and `.build/ppf-extract` first.
The extraction and recordings stay under ignored `build/`. This verifies the
package round trip and emulated application behavior, while leaving physical
update acceptance and recovery open.

A fresh package check with the owner-supplied Play 1.6.0 and Play+ 1.3.0
updates found the same M7 Intel HEX record kinds in stock and Moth streams:
data (`00`), extended linear address (`04`), start address (`05`) and EOF
(`01`). Both stock and generated M7 application streams contain contiguous
data from their board-specific origins. The generated RT stream ends at
`0x600cb8bc` (702,652 bytes), versus stock RT's `0x600d9064`; the generated
Play+ stream ends at `0x600db92c` (702,764 bytes), versus stock Play+'s
`0x60190a64`. The RT candidate carries the stock K66 stream unchanged. Both
freshly extracted Moth images passed the full PlayEmu project, controls, USB
MIDI, display and audio gates. These structural comparisons do not model the
stock updater or bootloader, so they do not prove acceptance on a device.

The M7 linker now places `Reset_Handler` immediately after its 1 KiB vector
table and asserts that it stays in the first 4 KiB of the image. The current
RT and Play+ reset vectors are `0x60020401` and `0x60030401`; the earlier
link placed reset roughly 400 KiB into each image because startup was last in
the object list. Both freshly packaged images pass independent extraction and
full PlayEmu boot, and the separate startup/SEMC probe still passes. Stock
firmware also places reset near its vectors, but this layout change does not
establish the Polyend loader's acceptance rule.

## Current contracts

| Target | CPU | Stock application origin | External RAM evidence |
| --- | --- | ---: | --- |
| Play K66 | MK66 / Cortex-M4F | `0x00000000` | 32 MiB at `0x70000000` used by Moth |
| Play RT | i.MX RT1062 / Cortex-M7 | `0x60020000` | two 16 MiB SEMC banks at `0x80000000`, `0x81000000` in stock image |
| Play+ | i.MX RT1062 / Cortex-M7 | `0x60030000` | same two-bank address layout in stock image |

The RT/Play+ values above come from the local Play HAL and stock-image analyses in `../play-ce/hal-diagnostic/analysis/`; they are evidence for a port, not proof that a Moth image boots on either physical board. The SDK supplies physical K66 and M7 memory ranges; Moth's linker scripts partition those ranges for its own pools. The M7 application runtime now links and boots in PlayEmu, while physical validation and image packaging remain open. The K66 layout places its vector table and flash configuration at zero, its USB BDT and hot code in K66 SRAM_L, and 32 MiB of application pools in K66 SDRAM. Moving compiler flags alone cannot create an RT image.

## Required implementation

1. **Board selection and image contract.** Keep `k66`, `rt`, and `plus` as explicit build targets. Give each a startup file, vector table, linker layout, application origin, and image packager. Reject a board/image mismatch before packaging or flashing. Keep the existing K66 flash tool restricted to K66; RT updates need their own verified updater contract and recovery path.
2. **Memory and real-time layout.** Map Moth's session, project, and sample pools across the RT SEMC banks; account for their boundaries, cache policy, DMA accessibility, OCRAM/ITCM/DTCM and the hot `.ramfunc` sections. Verify all link addresses, startup copies and zeroing on each target. Measure audio callback budget at 44.1 kHz with the M7 build.
3. **SDK peripheral backends.** Preserve the `play_hal.h` API used by Moth. Port clocks, timing, interrupts, SD reads and writes, EVE display and uploads, pad buses, button mux, encoder, 15 knobs, LED output, SGTL5000/SAI audio DMA, DIN MIDI, USB MIDI and diagnostics. Pure event mapping, FAT32, MIDI parsing and audio math should remain shared. Source candidates and emulator checkpoints exist in `../play-ce/play-hal` and `../playemu`; copy only code whose license and device behavior are understood.
4. **Moth application integration.** Keep board selection, register access, physical memory ranges, and device startup in moth-sdk so the Moth application builds from shared source on all boards. Keep Moth's session, project, sample, and hot-code allocations in its own linker scripts. Move direct K66 register and address assumptions out of `apps/composer` and expose reusable SDK operations for CPU meters, boot/fault records, USB transport, and firmware updates. A Moth image on RT must never call K66 FTFE or USB registers.
5. **Verification.** Preserve the K66 host and hardware behavior. Build a complete Moth image for each board, check vector/reset address and RAM/flash ranges, and boot each in PlayEmu with an SD project and visible UI. Exercise pads, encoders, audio and MIDI through the emulator. Compare physical behavior only after a recovery method is established for each board; emulator success alone is not hardware validation.

## Development milestones

The entries below record the bring-up sequence. Later gates supersede earlier statements that a backend or full M7 link was still pending; the current verification boundary above is authoritative.

- The current Moth K66 build is the baseline. A complete Arm GNU toolchain is required: Homebrew's `arm-none-eabi-gcc` 16.2 installation here lacks newlib headers. The local 15.3 toolchain now links after size-optimizing the infrequent command handler; `check_ramfunc.py` passes and `make -C apps/composer image` packages the K66 image. This is a build check, not a replacement for hardware timing measurements.
- The Moth SDK submodule was initialized locally from `../moth-sdk` for integration builds. Its public `.gitmodules` URL remains the upstream SDK repository; after SDK changes, update the submodule gitlink to the published SDK commit.
- The SDK now builds separate Cortex-M7 reset probes at `0x60020000` and `0x60030000`. `make -C sdk board-probes-emulator-test` boots each in PlayEmu and verifies its board ID, image origin, and RAM marker. This proves the basic image/startup route, not peripheral operation or a Moth app.
- `make -C apps/port_probe check CROSS=/path/to/arm-none-eabi-` links Moth's real scale quantizer into both M7 images. PlayEmu confirms C-sharp 61 quantizes to D 62 on Play RT and Play+. This verifies one portable sequencer path, not the composer, audio, display, storage, or MIDI.
- The SDK now has an RT/Play+ LPI2C1/2 driver and a TCA8418 keypad backend behind the existing `hal_keypad_*` API. `make -C sdk keypad-probes-emulator-test` checks both buses on each board, including left and right pad press/release. This is an emulator result; the pin mux, clock, electrical timing, and interrupt behavior still need hardware validation. The complete Moth app is not linked to this backend yet.
- Static traces and raw startup DMA captures now agree that all three stock images encode 161 indexed LED entries, each with three 16-byte channel runs, in a 7728-byte transfer. PlayEmu decodes that common format and its stock LED smoke test passes on all three boards. The hardware-tested K66 Moth driver still addresses 322 24-bit wire slots; the SDK logical LED frame maps one entry per keypad position on both M7 boards. The SDK's pure wire encoder round-trips all three local stock captures byte for byte. The new RT/Play+ LPSPI4 sender places its DMA buffer in OCRAM, and `make -C sdk led-probes-emulator-test` verifies two successive transfers and exact frame bytes on each emulator model. The sender is not linked into a full Moth app. Physical waveform, channel order, and pad-to-index wiring still require hardware verification.
- The same probe now exercises the RT/Play+ ENC1 main encoder backend through `hal_encoder_*`, checking two clockwise detents and one counterclockwise detent on each emulator. Its XBAR pin route and direction still need hardware validation.
- The SDK has a GPT1 24 MHz reference timebase for RT/Play+ and measures DWT core cycles against it. `make -C sdk time-probes-emulator-test` checks elapsed microseconds, milliseconds, and a roughly 600 MHz core rate on both PlayEmu machines. The emulator models GPT1 and DWT; this has not established the physical boards' clock setup or wired the new timebase into the full composer runtime.
- `make -C sdk systick-probes-emulator-test` checks that the M7 vector table dispatches repeated SysTick interrupts at a reload derived from the measured core rate. The input tick now has an RT/Play+ backend, but the full composer still needs its other M7 HAL drivers before this path can be exercised as an app. The probe checks interrupt routing, not exact physical tick jitter.
- The M7 composer source now calibrates its core cycle rate at startup and uses it for its audio period budget, MIDI clock conversion, control slice, and cycle-based diagnostics. Both `m7-compile-rt` and `m7-compile-plus` pass, and the K66 image still builds and packages. This is a source portability gate only; the full M7 app is not linked or bootable yet. The time probe also checks that `DWT_CYCCNT` can be reset, as composer does at startup.
- `make -C sdk clock-probes-emulator-test` checks the SDK's PLL2/PFD2/SEMC clock setup on both M7 emulator machines, including refusal to change PLL2 when FlexSPI uses the shared source. The probe supplies a safe FlexSPI clock state that PlayEmu does not inherit from Polyend's loader.
- `make -C sdk eve-probes-emulator-test` checks the SDK's new M7 display backend on RT and Play+ after LPSPI4 LED initialization. Each probe calls `hal_display_init` and `hal_display_check`, reads EVE ID `0x7c` and the configured PCLK through `hal_eve_read_reg`, verifies RAM_G readback and CRC, and submits a display-list swap captured by PlayEmu. This proves the bus route, panel register setup, and shared clock root in the emulator. The physical panel timing and backlight remain unverified.
- The SDK command-list, RAM_G font-upload and video writers now choose their EVE byte transport inside moth-sdk. The same sources compile for K66 and both M7 boards. The shared command writer now scales its waits by the M7's measured core rate. PlayEmu models the FT81x CMDB stream; `eve-probes-emulator-test` sends a text page through `hal_display_lines` and verifies a rectangle page through `hal_ui` on RT and Play+. This checks SDK UI plumbing, while the full Moth composer remains unlinked.
- The composer's PendSV requests and IRQ priority selection now use moth-sdk APIs. The SDK copies M7 vectors into DTCM on the first handler installation; `make -C sdk exception-probes-emulator-test` verifies handler dispatch, priority readback, and rejection of the reset vector on RT and Play+. This removes direct NVIC addresses from Moth's main and control scheduler, while the remaining app hardware assumptions are still being moved.
- The composer's DWT cycle reads and floating-point exception setup now use `hal_cpu.h` from moth-sdk. The K66 updater's PPF parser, image-contract validator and FTFE erase/program/reset routine now live in moth-sdk; Moth retains SD file discovery and staging policy. The parser rejects Intel HEX address wraparound and distinguishes a valid libplay CRC from an unstamped image without claiming the latter is official. The optional SOAK diagnostics use SDK calls for retention records, reset cause, and fault resets; the unused K66 watchdog code was removed. K66 still builds and packages; RT and Play+ composer objects compile. The M7 runtime and HAL remain incomplete.
- The SDK now has a Play RT/Play+ LPUART4 DIN MIDI backend behind Moth's existing `hal_midi_uart_*` API. `make -C sdk midi-probes-emulator-test` sends a note, receives bytes through IRQ 23, and parses a CC on both boards. PlayEmu's LPUART4 interrupt route was corrected from IRQ 24 to IRQ 23. Physical jack routing, polarity, and timing remain untested, and USB MIDI is separate work.
- The SDK now has a Play RT/Play+ USDHC1 backend for the block calls Moth's FAT32 adapter uses. `make -C sdk sd-probes-emulator-test` checks card initialization, sector-zero read, fast clock selection, a three-sector CMD18 read, synchronous and resumable CMD24 writes, three- and two-block CMD25 sessions with and without ACMD23/automatic CMD12, abort and reinitialization, readback, and CMD13 sync on both emulator boards. Moth's full M7 integrations load a project and save it on disposable cards. Physical card timing remains open.
- `make -C apps/port_probe memory-check` boots a production-style M7 startup and Moth's candidate application memory layout at both origins, using physical RAM ranges from the SDK. Its `board_memory_init()` now calls the SDK's stock-derived SEMC initializer. A strict emulator check requires precharge, two refreshes, and mode set on each bank before the probe verifies initialized data, execution from two copied ITCM sections, SDRAM clearing, and read/write across the bank boundary. It also checks eight locations for mirrored banks and confirms a failed `board_memory_init()` stops before touching external RAM or calling the HAL and app. Physical clock state, SDRAM timing, cache policy, and hardware continuity still need validation before using this layout on a device.
- `make -C apps/composer m7-compile-rt` and `m7-compile-plus` compile all 151 composer application objects for each M7 board in isolated directories. This does not link a full app or validate its peripheral calls. The on-device K66 FTFE updater is excluded from both M7 builds; their updater API reports unavailable until a verified FlexSPI update and recovery path exists.
- `make -C apps/composer m7-relocatable-rt` and `m7-relocatable-plus` combine those 151 objects with the SDK's shared services and i.MX backends. Both relocatable links pass with Moth's USB MIDI variant enabled. The platform SDK supplies the reusable i.MX source manifest and runtime initialization sequence; Moth selects its linker layout and USB MIDI policy. `m7-link-rt` and `m7-link-plus` now produce complete application ELFs at their respective origins. There is still no installable M7 image or physical validation.
- The SDK now owns a board-neutral planar-float to interleaved signed-16 PCM converter with a per-frame gain ramp. K66's tested audio ISR uses it, and `make -C sdk audio-out-test` checks stereo order, clipping, and ramp timing. This establishes the refill format for a future M7 SAI DMA backend; it does not add M7 audio output yet.
- The SDK exposes a board-neutral SGTL5000 control API over its 16-bit I2C transport. It verifies the chip ID, programs a stock-derived I2S-to-DAP output route while outputs remain muted, and requires an explicit call to enable headphones. Applications provide the codec control pin and delay callbacks; the API has no Moth-specific state. `make -C sdk sgtl5000-test codec-probes-emulator-test` checks error handling and register order on the host and reads the configured codec registers on both M7 emulator boards. The K66 SDK library and Moth image build with the complete ARM toolchain configured in `config.mk`; both M7 relocatable links pass.
- The SDK now has an application-neutral SAI1 DMA ring and an M7 implementation of the public `hal_audio_start()` callback API. `make -C sdk sai-probes-emulator-test audio-probes-emulator-test CROSS=/path/to/arm-none-eabi-` checks half/major interrupts, codec mute/unmute, the output gain ramp and four 128-frame callbacks on both PlayEmu boards. These probes do not prove physical SAI clocks, output wiring, audible quality, cache behavior or long-running DMA stability.
- The M7 SDK now supplies a USB1 MIDI device backend with a polled controller, control descriptors, EP1 bulk input/output, DMA cache maintenance, and the same parsed MIDI message API as K66. `make -C sdk usb-probes-emulator-test CROSS=/path/to/arm-none-eabi-` enumerates and exchanges note packets with PlayEmu on both M7 boards. Real-host enumeration, PHY timing, and physical port routing remain untested.
- The M7 SDK now supplies the candidate GPIO2 four-line button/knob mux, GPIO1 button input, and ADC1 knob scan. Play+ stock pin mux and Play RT/Play+ ADC traces support those peripheral choices; the 12-channel mapping currently follows the K66 map and PlayEmu model. Control positions, analog direction, and both physical boards require direct validation. This backend completes both M7 Moth ELF links.
- A headless PlayEmu boot of each linked Moth M7 binary reached EVE display swaps and audio DMA activity. The raw application needs the loader clock handoff (`PLAY_BOOTLOADER_CLOCKS=1`) because QEMU starts it without Polyend's bootloader. `m7-integration-rt` and `m7-integration-plus` place a synthetic project generated by Moth's production serializer on a disposable FAT32 card, then verify `RESUMED COMPOSER.SYN`, Shift press/release, changing first-knob ADC samples, a main-encoder detent, display swaps, and recorded nonzero stereo PCM after the Play button starts transport. The project contains a four-note wavetable phrase for manual listening. Separate sample targets cover a generated WAV. Factory content, long-running stability, and physical behavior remain open.
- Moth now reads the core clock rate through `hal_cpu_cycles_per_us()` instead of choosing a board-specific calibration path. The K66 backend supplies its established 180 MHz contract; RT and Play+ return the rate measured during SDK initialization. Moth computes its audio deadline from this common value, so its CPU guard and telemetry use the same application code on all three boards. The K66 image and both M7 relocatable links pass after this change. PlayEmu QEMU is the execution gate for the M7 port.
- PlayEmu's M7 audio DMA model recognizes the stock firmware's channel-0 TCD shape (`NBYTES=32`, `BITER=32`, two 512-byte halves linked through scatter/gather). The SDK's new SAI backend uses that ring shape for 128-frame blocks and exposes a parameterized refill API for other applications. Its QEMU probe checks four successive refills. The existing standalone Play HAL prototype uses a different continuous-ring TCD shape; that prototype is not the Moth backend.
- The K66 integration now mounts the same disposable project card, reaches `RESUMED COMPOSER.SYN`, accepts Play, and records nonzero stereo PCM. PlayEmu supplies the K66 DWT cycle counter and repeats the SD read-ready and write-ready flags for each 16-word watermark, matching the SDK's hardware-tested PIO loops.
- PlayEmu boots the stock RT/Play+ images and the new Moth M7 development binaries. The stock runs remain a separate hardware-model reference.
- The logical LED API reaches the M7 LPSPI4 sender in its emulator probe. The separate Play+ GPIO1_IO20 input now reaches the SDK event queue as button ID 20; `plus-direct-button-integration` checks edges in the full Moth image using PlayEmu's F12 test input. Moth does not assign an action until the control's physical label and role are confirmed. Verify the mux mapping on hardware before treating the M7 controls as ready.
