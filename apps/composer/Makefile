LIBPLAY_DIR ?= ../../sdk
ROOT := ../..
# The default packaged image remains K66-only. The explicit M7 targets below
# build and exercise development images with PlayEmu QEMU.
BOARD ?= k66
ifneq ($(BOARD),k66)
$(error apps/composer packages BOARD=k66 only; use m7-integration-rt or m7-integration-plus for QEMU development)
endif
# The app's own source folders (see README.md in this directory).  Headers
# are included by bare name, so every folder is on the include path.
COMPOSER_DIRS := core frame pages control patch
# Machine-specific settings (toolchain prefix, emulator paths) go in the
# optional, untracked config.mk at the repository root.
-include $(ROOT)/config.mk
CROSS ?= arm-none-eabi-
export CROSS
include $(LIBPLAY_DIR)/libplay/app.mk
include $(LIBPLAY_DIR)/libplay/boards/imx/app_sources.mk

APP_INC := -I$(ROOT) -I$(ROOT)/engine -I$(ROOT)/seq -I$(ROOT)/seq/gen \
           -I$(ROOT)/seq/harmony -I$(ROOT)/seq/mod -I$(ROOT)/model -I$(ROOT)/rt \
           -I$(ROOT)/host -I$(ROOT)/ui -I$(ROOT)/fx \
           $(addprefix -I$(ROOT)/apps/composer/,$(COMPOSER_DIRS))

# -O3 overrides libplay's default -Os (it comes later on the command line).
# Every DSP benchmark and the engine/sequencer cost limits assume -O3.
# ENGINE_MAX_VOICES=48: the board runs max_voices = 20 (P1_MAX_VOICES), so 48
# slots keep headroom and free 12 KB of SRAM for the reverb tank; the library
# default stays 128 for tests.
UI_BT_FONTS ?= 1
UI_FONT_COMPRESSED ?= 1
PLAY ?= 1

APP_CFLAGS := -O3 -DENGINE_MAX_VOICES=48 -DENGINE_TABLES_SRAM=1 \
              -ffp-contract=off -fno-math-errno \
              -fno-tree-loop-distribute-patterns \
              -fsingle-precision-constant -Wdouble-promotion -Werror \
              $(P2_DEFINES)
# SOAK telemetry reads g_eng_prof, which engine.c defines only with profiling.
APP_CFLAGS += $(if $(filter -DSOAK=1,$(P2_DEFINES)),-DENGINE_PROFILE,)

# Header dependency tracking for every app object (image and sim).  The SDK
# rules (sdk/libplay/app.mk, sdk/sim/sim.mk) compile without -MMD and never
# include a .d file, so before 2026-11-21 a header change left every existing
# object stale and the image could mix two struct layouts (a boot
# hang: ui_knob_slot_t 36 -> 48 B).  -MMD -MP writes the deps next to the
# object; the -include at the bottom of this file feeds them back to make.
# tools/check_abi.py is the second line of defence.
APP_CFLAGS += -MMD -MP
# Every app TU stamps itself (abi_stamp_tu.h), so check_abi.py can prove that
# the link has no object left over from an older tree.
APP_CFLAGS += -include $(ROOT)/apps/composer/core/abi_stamp_tu.h
APP_CFLAGS += $(if $(filter 1,$(UI_BT_FONTS)),-DUI_BT_BOARD_FONTS=1,)
APP_CFLAGS += $(if $(filter 1,$(UI_FONT_COMPRESSED)),-DUI_FONT_COMPRESSED=1,)
APP_CFLAGS += $(if $(filter 1,$(PLAY)),-DPLAY=1,)
APP_CFLAGS += $(if $(filter 1,$(COVERAGE)),-DUI_FONT_COVERAGE=1,)

FONT_SRC := $(if $(filter 1,$(UI_FONT_COMPRESSED)),\
              $(ROOT)/ui/fonts_compressed.c $(ROOT)/ui/puff.c,\
              $(ROOT)/ui/fonts_data.c)

# Moth allocates its pools; the SDK supplies the physical K66 ranges.
LP_LD_APP := -L$(LIBPLAY_DIR)/libplay/boards/k66 -T$(ROOT)/apps/composer/app.ld

ENGINE_ENGINE_SRC := $(wildcard $(ROOT)/engine/engines/*.c)

APP_SRC := $(ROOT)/apps/composer/core/main.c $(ROOT)/apps/composer/core/control_pendsv.c $(ROOT)/apps/composer/core/boot_order.c $(ROOT)/apps/composer/core/app_fx.c $(ROOT)/apps/composer/core/app_samples.c $(ROOT)/apps/composer/core/app_sd.c $(ROOT)/apps/composer/core/sd_retry.c $(ROOT)/apps/composer/core/app_leds.c $(ROOT)/apps/composer/core/app_screen.c $(ROOT)/apps/composer/core/app_knobs.c $(ROOT)/apps/composer/core/app_input.c $(ROOT)/apps/composer/core/usb_syslog.c $(ROOT)/apps/composer/core/fw_update.c $(ROOT)/apps/composer/control/mapping.c $(ROOT)/apps/composer/core/midi_io.c $(ROOT)/apps/composer/core/boot_splash.c $(ROOT)/apps/composer/core/encoder_path.c $(ROOT)/rt/fastmath.c $(ROOT)/rt/metro_sched.c \
           $(ROOT)/apps/composer/control/session_view.c $(ROOT)/apps/composer/pages/ui_session.c \
           $(ROOT)/apps/composer/pages/ui_mod.c \
           $(ROOT)/apps/composer/control/mod_view.c \
           $(ROOT)/apps/composer/control/mod_audio.c \
           $(ROOT)/apps/composer/pages/ui_sample_rack.c \
           $(ROOT)/apps/composer/frame/ui_mode.c \
           $(ROOT)/apps/composer/frame/ui_cmd.c $(ROOT)/apps/composer/frame/frame_nav.c $(ROOT)/apps/composer/frame/ui_knobs.c \
           $(ROOT)/apps/composer/pages/ui_sound.c $(ROOT)/apps/composer/pages/ui_sound_env.c \
           $(ROOT)/apps/composer/pages/ui_sound_draw.c $(ROOT)/apps/composer/pages/ui_fxpage.c \
           $(ROOT)/apps/composer/patch/fm_xy.c $(ROOT)/apps/composer/patch/fm_random.c \
           $(ROOT)/apps/composer/patch/wt_random.c $(ROOT)/apps/composer/patch/smp_random.c \
           $(ROOT)/apps/composer/frame/ui_popup.c \
           $(ROOT)/apps/composer/pages/ui_filter.c \
           $(ROOT)/apps/composer/patch/randomize.c \
           $(ROOT)/apps/composer/patch/randomize_engine.c \
           $(ROOT)/apps/composer/pages/ui_project.c $(ROOT)/apps/composer/frame/ui_textentry.c \
           $(ROOT)/apps/composer/pages/ui_settings.c $(ROOT)/apps/composer/pages/ui_settings_pages.c \
           $(ROOT)/apps/composer/control/step_lane.c \
           $(ROOT)/apps/composer/pages/step_lane_page.c \
           $(ROOT)/apps/composer/control/step_play.c \
           $(ROOT)/apps/composer/pages/gen_board.c \
           $(ROOT)/apps/composer/pages/gen_board_data.c \
           $(ROOT)/apps/composer/pages/gen_board_page.c \
           $(wildcard $(ROOT)/engine/*.c) $(ENGINE_ENGINE_SRC) \
           $(wildcard $(ROOT)/seq/*.c) $(wildcard $(ROOT)/seq/gen/*.c) \
           $(wildcard $(ROOT)/seq/harmony/*.c) $(wildcard $(ROOT)/seq/mod/*.c) \
           $(ROOT)/model/model.c $(ROOT)/model/param.c $(ROOT)/model/project.c $(ROOT)/model/gen_unified.c $(ROOT)/model/autom.c $(ROOT)/model/play.c $(ROOT)/model/session.c $(ROOT)/model/boundary.c $(ROOT)/model/session_file.c $(ROOT)/model/session_live.c $(ROOT)/model/sample_lib.c $(ROOT)/model/sample_edit.c $(ROOT)/model/rack.c $(ROOT)/model/preset_lib.c $(ROOT)/model/metronome.c \
           $(ROOT)/rt/cmd.c $(ROOT)/rt/main_sched.c $(ROOT)/rt/telemetry.c $(ROOT)/rt/block_prep.c \
           $(filter-out $(ROOT)/fx/fx_bench.c,$(wildcard $(ROOT)/fx/*.c)) \
           $(wildcard $(ROOT)/fx/inserts/*.c) \
           $(ROOT)/ui/theme.c $(ROOT)/ui/gfx.c $(ROOT)/ui/ui_fmt.c $(FONT_SRC) \
           $(ROOT)/ui/font_cover.c \
           $(ROOT)/ui/backend_hal.c \
           $(ROOT)/ui/bt/bt_common.c $(ROOT)/ui/bt/bt_core.c \
           $(ROOT)/ui/bt/bt_anim.c

VPATH := . $(ROOT) $(ROOT)/engine $(ROOT)/engine/engines $(ROOT)/seq \
         $(ROOT)/seq/gen $(ROOT)/seq/harmony $(ROOT)/seq/mod \
         $(ROOT)/model $(ROOT)/rt $(ROOT)/host $(ROOT)/fx \
         $(ROOT)/ui $(ROOT)/ui/bt $(addprefix $(ROOT)/apps/composer/,$(COMPOSER_DIRS))

APP_OBJ := $(patsubst $(ROOT)/%.c,$(LPB)/composer/%.o,$(APP_SRC))
LP_IMX_OBJ := $(call lpobj,$(LP_IMX_SRC))
LP_IMX_STARTUP_OBJ := $(LPB)/libplay/boards/imx/startup_app.o
LP_IMX_MIDI_OBJ := $(LPB)/imx/midi_port.o

$(LP_IMX_STARTUP_OBJ): $(LIBPLAY_DIR)/libplay/boards/imx/startup_app.S
	@mkdir -p $(dir $@)
	$(CC) $(CPUFLAGS) $(EXTRA_CFLAGS) -c $< -o $@

# Moth requires USB MIDI, so this variant must link its USB transport.
$(LP_IMX_MIDI_OBJ): $(LIBPLAY_DIR)/$(LP_IMX_MIDI_PORT_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DHAL_USB_MIDI=1 -c $< -o $@

# Compile-only gate for M7 source portability. The link and PlayEmu integration
# targets below exercise complete development images.
app-objects: $(APP_OBJ)
.PHONY: app-objects
m7-compile-rt:
	$(MAKE) app-objects LPB=build/lp_m7_rt \
		CPUFLAGS='$(LP_IMX_CPUFLAGS)' EXTRA_CFLAGS=$(LP_IMX_RT_CFLAGS)
m7-compile-plus:
	$(MAKE) app-objects LPB=build/lp_m7_plus \
		CPUFLAGS='$(LP_IMX_CPUFLAGS)' EXTRA_CFLAGS=$(LP_IMX_PLUS_CFLAGS)
.PHONY: m7-compile-rt m7-compile-plus

# Combine the real app and all i.MX SDK objects. This catches duplicate
# definitions before the full image link.
$(LPB)/composer.partial.o: $(APP_OBJ) $(LP_IMX_OBJ) $(LP_IMX_STARTUP_OBJ) $(LP_IMX_MIDI_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(CPUFLAGS) -nostdlib -r $^ -o $@
m7-relocatable: $(LPB)/composer.partial.o
.PHONY: m7-relocatable
m7-relocatable-rt:
	$(MAKE) m7-relocatable LPB=build/lp_m7_rt \
		CPUFLAGS='$(LP_IMX_CPUFLAGS)' EXTRA_CFLAGS=$(LP_IMX_RT_CFLAGS)
m7-relocatable-plus:
	$(MAKE) m7-relocatable LPB=build/lp_m7_plus \
		CPUFLAGS='$(LP_IMX_CPUFLAGS)' EXTRA_CFLAGS=$(LP_IMX_PLUS_CFLAGS)
.PHONY: m7-relocatable-rt m7-relocatable-plus

# Full M7 link gate. This produces an ELF at each board's application origin;
# packaging and physical validation remain separate gates.
$(LPB)/composer.elf: $(LPB)/composer.partial.o $(ROOT)/apps/composer/app_imx.ld \
                    $(LIBPLAY_DIR)/libplay/boards/imx/memory.ld
	@test -n "$(M7_ORIGIN)" && test -n "$(M7_FLASH_LENGTH)"
	$(CC) $< $(LP_LINK) -L$(LIBPLAY_DIR)/libplay/boards/imx \
		-Wl,--defsym=APP_ORIGIN=$(M7_ORIGIN),--defsym=APP_FLASH_LENGTH=$(M7_FLASH_LENGTH) \
		-T$(ROOT)/apps/composer/app_imx.ld -Wl,-Map=$(LPB)/composer.map -o $@
m7-link: $(LPB)/composer.elf
.PHONY: m7-link
m7-link-rt:
	$(MAKE) m7-link LPB=build/lp_m7_rt \
		CPUFLAGS='$(LP_IMX_CPUFLAGS)' EXTRA_CFLAGS=$(LP_IMX_RT_CFLAGS) \
		M7_ORIGIN=$(LP_IMX_RT_APP_ORIGIN) M7_FLASH_LENGTH=$(LP_IMX_RT_FLASH_LENGTH)
m7-link-plus:
	$(MAKE) m7-link LPB=build/lp_m7_plus \
		CPUFLAGS='$(LP_IMX_CPUFLAGS)' EXTRA_CFLAGS=$(LP_IMX_PLUS_CFLAGS) \
		M7_ORIGIN=$(LP_IMX_PLUS_APP_ORIGIN) M7_FLASH_LENGTH=$(LP_IMX_PLUS_FLASH_LENGTH)
.PHONY: m7-link-rt m7-link-plus

# Offline update-format candidates. The SDK packager checks the ELF origin,
# binary/vector match, FlexRAM stack, reset vector and flash window. These
# files are not approved for physical flashing until loader/recovery testing.
m7-package-rt: m7-link-rt
	$(OBJCOPY) -O binary build/lp_m7_rt/composer.elf build/lp_m7_rt/composer.bin
	$(PYTHON) $(LIBPLAY_DIR)/tools/make_m7_image.py --board rt \
		--elf build/lp_m7_rt/composer.elf --input build/lp_m7_rt/composer.bin \
		$(if $(RT_STOCK_PPF),--stock-play-ppf "$(RT_STOCK_PPF)") \
		--output build/lp_m7_rt/PolyendPlay_MothRT.ppf
m7-package-plus: m7-link-plus
	$(OBJCOPY) -O binary build/lp_m7_plus/composer.elf build/lp_m7_plus/composer.bin
	$(PYTHON) $(LIBPLAY_DIR)/tools/make_m7_image.py --board plus \
		--elf build/lp_m7_plus/composer.elf --input build/lp_m7_plus/composer.bin \
		$(if $(PLUS_STOCK_PPF),--stock-plus-ppf "$(PLUS_STOCK_PPF)") \
		--output build/lp_m7_plus/PlayPlus_Moth.ppf
.PHONY: m7-package-rt m7-package-plus

# Verify the packaged HEX using PlayEmu's independent extractor, then boot the
# extracted application through the same full-app project/audio/UI gate.
PLAYEMU_PPF_EXTRACT ?= $(ROOT)/../playemu/.build/ppf-extract
m7-package-integration-rt: m7-package-rt $(ROOT)/build/qemu-project.img
	@test -n "$(RT_STOCK_PPF)" || { echo "RT_STOCK_PPF is required for the dual-stream integration gate"; exit 1; }
	@mkdir -p build/lp_m7_rt/package-extract
	$(PLAYEMU_PPF_EXTRACT) build/lp_m7_rt/PolyendPlay_MothRT.ppf build/lp_m7_rt/package-extract
	$(PYTHON) $(ROOT)/tools/check_padded_image.py \
		build/lp_m7_rt/composer.bin build/lp_m7_rt/package-extract/play-rt.bin
	$(PYTHON) $(ROOT)/tools/check_m7_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-rt \
		--elf build/lp_m7_rt/composer.elf \
		--image build/lp_m7_rt/package-extract/play-rt.bin \
		--sd-card $(ROOT)/build/qemu-project.img
m7-package-integration-plus: m7-package-plus $(ROOT)/build/qemu-project.img
	@test -n "$(PLUS_STOCK_PPF)" || { echo "PLUS_STOCK_PPF is required for the stock-layout integration gate"; exit 1; }
	@mkdir -p build/lp_m7_plus/package-extract
	$(PLAYEMU_PPF_EXTRACT) build/lp_m7_plus/PlayPlus_Moth.ppf build/lp_m7_plus/package-extract
	$(PYTHON) $(ROOT)/tools/check_padded_image.py \
		build/lp_m7_plus/composer.bin build/lp_m7_plus/package-extract/play-plus.bin
	$(PYTHON) $(ROOT)/tools/check_m7_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-plus \
		--elf build/lp_m7_plus/composer.elf \
		--image build/lp_m7_plus/package-extract/play-plus.bin \
		--sd-card $(ROOT)/build/qemu-project.img
.PHONY: m7-package-integration-rt m7-package-integration-plus

# Raw application binaries are for PlayEmu development only. The production
# update container and physical-board safety checks have not been defined.
$(LPB)/composer.bin: $(LPB)/composer.elf
	$(OBJCOPY) -O binary $< $@
PLAYEMU_QEMU ?= $(ROOT)/../playemu/.qemu-src/build/qemu-system-arm
m7-boot-rt: m7-link-rt
	$(OBJCOPY) -O binary build/lp_m7_rt/composer.elf build/lp_m7_rt/composer.bin
	$(PYTHON) $(ROOT)/tools/check_m7_moth_boot.py --qemu $(PLAYEMU_QEMU) \
		--machine play-rt --image build/lp_m7_rt/composer.bin
m7-boot-plus: m7-link-plus
	$(OBJCOPY) -O binary build/lp_m7_plus/composer.elf build/lp_m7_plus/composer.bin
	$(PYTHON) $(ROOT)/tools/check_m7_moth_boot.py --qemu $(PLAYEMU_QEMU) \
		--machine play-plus --image build/lp_m7_plus/composer.bin
.PHONY: m7-boot-rt m7-boot-plus

# PlayEmu integration card contains a synthetic Moth project produced by the
# production serializer. It stays under ignored build/ and is snapshot-mounted.
PLAYEMU_MK_SD ?= $(ROOT)/../playemu/mk-sd.sh
$(ROOT)/build/qemu-card/COMPOSER.SYN: $(ROOT)/tools/make_qemu_project.c \
                                     $(wildcard $(ROOT)/model/*.c) \
                                     $(wildcard $(ROOT)/seq/*.c) \
                                     $(wildcard $(ROOT)/engine/*.c)
	$(MAKE) -C $(ROOT) build/make_qemu_project
	@mkdir -p $(ROOT)/build/qemu-card
	$(ROOT)/build/make_qemu_project $@
$(ROOT)/build/qemu-project.img: $(ROOT)/build/qemu-card/COMPOSER.SYN
	$(PLAYEMU_MK_SD) $(ROOT)/build/qemu-card $@
$(ROOT)/build/qemu-sample-card/COMPOSER.SYN: $(ROOT)/tools/make_qemu_project.c \
                                            $(wildcard $(ROOT)/model/*.c) \
                                            $(wildcard $(ROOT)/seq/*.c) \
                                            $(wildcard $(ROOT)/engine/*.c)
	$(MAKE) -C $(ROOT) build/make_qemu_project
	@mkdir -p $(ROOT)/build/qemu-sample-card/SAMPLES
	$(ROOT)/build/make_qemu_project --sample $@ \
		$(ROOT)/build/qemu-sample-card/SAMPLES/TONE.WAV
$(ROOT)/build/qemu-sample-project.img: $(ROOT)/build/qemu-sample-card/COMPOSER.SYN
	$(PLAYEMU_MK_SD) $(ROOT)/build/qemu-sample-card $@
k66-integration: build/composer.elf $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/composer.elf build/composer.bin
	$(PYTHON) $(ROOT)/tools/check_k66_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm \
		--elf build/composer.elf --image build/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
.PHONY: k66-integration
m7-integration-rt: m7-link-rt $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_rt/composer.elf build/lp_m7_rt/composer.bin
	$(PYTHON) $(ROOT)/tools/check_m7_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-rt \
		--elf build/lp_m7_rt/composer.elf --image build/lp_m7_rt/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
m7-integration-plus: m7-link-plus $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_plus/composer.elf build/lp_m7_plus/composer.bin
	$(PYTHON) $(ROOT)/tools/check_m7_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-plus \
		--elf build/lp_m7_plus/composer.elf --image build/lp_m7_plus/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
.PHONY: m7-integration-rt m7-integration-plus

# The save gate writes only to a disposable copy of the generated card, then
# restarts QEMU and verifies that a MIX edit was restored from that card.
save-integration-k66: build/composer.elf $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/composer.elf build/composer.bin
	$(PYTHON) $(ROOT)/tools/check_save_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-k66 \
		--elf build/composer.elf --image build/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
save-integration-rt: m7-link-rt $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_rt/composer.elf build/lp_m7_rt/composer.bin
	$(PYTHON) $(ROOT)/tools/check_save_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-rt \
		--elf build/lp_m7_rt/composer.elf --image build/lp_m7_rt/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
save-integration-plus: m7-link-plus $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_plus/composer.elf build/lp_m7_plus/composer.bin
	$(PYTHON) $(ROOT)/tools/check_save_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-plus \
		--elf build/lp_m7_plus/composer.elf --image build/lp_m7_plus/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
.PHONY: save-integration-k66 save-integration-rt save-integration-plus

SAVE_CUT_PCT ?= 1
save-interruption-k66: build/composer.elf $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/composer.elf build/composer.bin
	$(PYTHON) $(ROOT)/tools/check_save_interruption.py \
		--min-percent $(SAVE_CUT_PCT) \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-k66 \
		--elf build/composer.elf --image build/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
save-interruption-rt: m7-link-rt $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_rt/composer.elf build/lp_m7_rt/composer.bin
	$(PYTHON) $(ROOT)/tools/check_save_interruption.py \
		--min-percent $(SAVE_CUT_PCT) \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-rt \
		--elf build/lp_m7_rt/composer.elf --image build/lp_m7_rt/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
save-interruption-plus: m7-link-plus $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_plus/composer.elf build/lp_m7_plus/composer.bin
	$(PYTHON) $(ROOT)/tools/check_save_interruption.py \
		--min-percent $(SAVE_CUT_PCT) \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-plus \
		--elf build/lp_m7_plus/composer.elf --image build/lp_m7_plus/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
.PHONY: save-interruption-k66 save-interruption-rt save-interruption-plus

live-save-k66: build/composer.elf $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/composer.elf build/composer.bin
	$(PYTHON) $(ROOT)/tools/check_live_save_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-k66 \
		--elf build/composer.elf --image build/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
live-save-rt: m7-link-rt $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_rt/composer.elf build/lp_m7_rt/composer.bin
	$(PYTHON) $(ROOT)/tools/check_live_save_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-rt \
		--elf build/lp_m7_rt/composer.elf --image build/lp_m7_rt/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
live-save-plus: m7-link-plus $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_plus/composer.elf build/lp_m7_plus/composer.bin
	$(PYTHON) $(ROOT)/tools/check_live_save_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-plus \
		--elf build/lp_m7_plus/composer.elf --image build/lp_m7_plus/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
.PHONY: live-save-k66 live-save-rt live-save-plus

# Compare the rendered final Source page after the same encoder detent on all
# three targets. Captures and QEMU scratch data stay on the repository volume.
display-parity-integration:
	@mkdir -p $(ROOT)/build/ui-parity $(ROOT)/build/qemu-tmp
	TMPDIR=$(abspath $(ROOT)/build/qemu-tmp) \
		PLAY_EVE_SNAPSHOT=$(abspath $(ROOT)/build/ui-parity/k66) \
		PLAY_EVE_SNAPSHOT_LATEST=1 $(MAKE) k66-integration
	TMPDIR=$(abspath $(ROOT)/build/qemu-tmp) \
		PLAY_EVE_SNAPSHOT=$(abspath $(ROOT)/build/ui-parity/rt) \
		PLAY_EVE_SNAPSHOT_LATEST=1 $(MAKE) m7-integration-rt
	TMPDIR=$(abspath $(ROOT)/build/qemu-tmp) \
		PLAY_EVE_SNAPSHOT=$(abspath $(ROOT)/build/ui-parity/plus) \
		PLAY_EVE_SNAPSHOT_LATEST=1 $(MAKE) m7-integration-plus
	$(PYTHON) $(ROOT)/../playemu/eve_frame.py $(ROOT)/build/ui-parity/k66.latest.peve $(ROOT)/build/ui-parity/k66.ppm
	$(PYTHON) $(ROOT)/../playemu/eve_frame.py $(ROOT)/build/ui-parity/rt.latest.peve $(ROOT)/build/ui-parity/rt.ppm
	$(PYTHON) $(ROOT)/../playemu/eve_frame.py $(ROOT)/build/ui-parity/plus.latest.peve $(ROOT)/build/ui-parity/plus.ppm
	cmp $(ROOT)/build/ui-parity/k66.ppm $(ROOT)/build/ui-parity/rt.ppm
	cmp $(ROOT)/build/ui-parity/k66.ppm $(ROOT)/build/ui-parity/plus.ppm
	@echo "Moth display pixels match on K66, RT and Play+"
.PHONY: display-parity-integration

sample-integration-k66: build/composer.elf $(ROOT)/build/qemu-sample-project.img
	$(OBJCOPY) -O binary build/composer.elf build/composer.bin
	$(PYTHON) $(ROOT)/tools/check_sample_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-k66 \
		--elf build/composer.elf --image build/composer.bin \
		--sd-card $(ROOT)/build/qemu-sample-project.img
sample-integration-rt: m7-link-rt $(ROOT)/build/qemu-sample-project.img
	$(OBJCOPY) -O binary build/lp_m7_rt/composer.elf build/lp_m7_rt/composer.bin
	$(PYTHON) $(ROOT)/tools/check_sample_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-rt \
		--elf build/lp_m7_rt/composer.elf --image build/lp_m7_rt/composer.bin \
		--sd-card $(ROOT)/build/qemu-sample-project.img
sample-integration-plus: m7-link-plus $(ROOT)/build/qemu-sample-project.img
	$(OBJCOPY) -O binary build/lp_m7_plus/composer.elf build/lp_m7_plus/composer.bin
	$(PYTHON) $(ROOT)/tools/check_sample_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-plus \
		--elf build/lp_m7_plus/composer.elf --image build/lp_m7_plus/composer.bin \
		--sd-card $(ROOT)/build/qemu-sample-project.img
.PHONY: sample-integration-k66 sample-integration-rt sample-integration-plus

din-integration-k66: build/composer.elf $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/composer.elf build/composer.bin
	$(PYTHON) $(ROOT)/tools/check_din_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-k66 \
		--elf build/composer.elf --image build/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
din-integration-rt: m7-link-rt $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_rt/composer.elf build/lp_m7_rt/composer.bin
	$(PYTHON) $(ROOT)/tools/check_din_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-rt \
		--elf build/lp_m7_rt/composer.elf --image build/lp_m7_rt/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
din-integration-plus: m7-link-plus $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_plus/composer.elf build/lp_m7_plus/composer.bin
	$(PYTHON) $(ROOT)/tools/check_din_integration.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm --machine play-plus \
		--elf build/lp_m7_plus/composer.elf --image build/lp_m7_plus/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
.PHONY: din-integration-k66 din-integration-rt din-integration-plus

plus-direct-button-integration: m7-link-plus $(ROOT)/build/qemu-project.img
	$(OBJCOPY) -O binary build/lp_m7_plus/composer.elf build/lp_m7_plus/composer.bin
	$(PYTHON) $(ROOT)/tools/check_plus_direct_button.py \
		--qemu $(PLAYEMU_QEMU) --nm $(CROSS)nm \
		--elf build/lp_m7_plus/composer.elf --image build/lp_m7_plus/composer.bin \
		--sd-card $(ROOT)/build/qemu-project.img
.PHONY: plus-direct-button-integration

# Flash budget (app window 0xB1000): UI-only code is not on the audio or
# sequencer path, so it builds for size.  Engine, FX, seq, model and main.c
# (audio callback) keep -O3; the DSP cycle limits assume it.  The app_*.c
# modules split out of main.c hold UI, input, LED and SD glue, never the
# audio callback, so they build at -Os too.
# Cold UI support code that lives in -O3 modules: presets, MIDI I/O, the
# encoder filter, page navigation, the envelope drawing geometry, the
# randomizers and the persistence/plumbing model.  None of it runs on the
# audio callback, the DSP kernels or the per-block sequencer path.  NOTE:
# model/autom.c, model/metronome.c, rt/cmd.c, seq/ and the engines stay -O3
# (audio block).
# Composer objects picked by file name, whichever folder they live in.
COMPOSER_OBJ := $(filter $(LPB)/composer/apps/composer/%,$(APP_OBJ))
composer_obj = $(foreach o,$(COMPOSER_OBJ),$(if $(filter $(1),$(notdir $(o))),$(o)))
COLD_APP := $(call composer_obj,presets.o midi_io.o encoder_path.o frame_nav.o \
                                fm_random.o wt_random.o smp_random.o randomize.o \
                                fw_update.o usb_syslog.o boot_order.o \
                                randomize_engine.o session_view.o mod_view.o)
COLD_MODEL := $(LPB)/composer/model/project.o \
            $(LPB)/composer/model/gen_unified.o \
            $(LPB)/composer/model/model.o \
            $(LPB)/composer/model/param.o \
            $(LPB)/composer/model/preset_lib.o \
            $(LPB)/composer/model/rack.o \
            $(LPB)/composer/model/session_file.o \
            $(LPB)/composer/model/session_live.o
COLD_OTHER := $(LPB)/composer/engine/param_pages.o \
            $(LPB)/composer/fx/fx_params.o \
            $(LPB)/composer/fx/fx_global.o \
            $(LPB)/composer/rt/main_sched.o \
            $(LPB)/composer/rt/telemetry.o
# The 17 generators and the scale tables never run on the audio block: the
# generators when a pattern is (re)filled from the GEN page or
# model/gen_unified.c (-Os already), the scales there and on the STEP PIANO
# view's UI path (a binary search per row, control context).  2026-12-03: ~8 KB of flash for the STEP piano roll.
COLD_SEQ := $(filter $(LPB)/composer/seq/gen/%,$(APP_OBJ)) \
            $(LPB)/composer/seq/harmony/scales.o \
            $(LPB)/composer/seq/gen_unified.o \
            $(LPB)/composer/seq/persist.o
COLD_OBJ := $(COLD_APP) $(COLD_MODEL) $(COLD_OTHER) $(COLD_SEQ)

SIZE_OPT_OBJ := $(filter $(LPB)/composer/ui/%,$(APP_OBJ)) \
                $(call composer_obj,ui_% app_% mapping.o step_lane%.o \
                                    gen_board%.o boot_splash.o) \
                $(LPB)/composer/model/session.o $(LPB)/composer/model/boundary.o \
                $(LPB)/composer/model/sample_lib.o $(LPB)/composer/model/sample_edit.o \
                $(LPB)/composer/model/play.o \
                $(LPB)/composer/seq/stepseq.o \
                $(call composer_obj,step_play.o fm_xy.o) \
                $(COLD_OBJ)
$(SIZE_OPT_OBJ): OPT_OVERRIDE := -Os

# Both step_play and stepseq use -Os via SIZE_OPT_OBJ above.

$(LPB)/composer/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CFLAGS) $(OPT_OVERRIDE) $(APP_INC) -c $< -o $@

LP_FONT_OBJ := $(LPB)/libplay/src/hal_display_font.o $(LPB)/libplay/src/hal_ui_font.o

build/composer.elf: $(APP_OBJ) $(LP_MIDI_OBJ) $(LP_FONT_OBJ)
	@mkdir -p build
	$(CC) $^ $(LP_LINK) $(LP_LD_APP) -Wl,-Map=build/composer.map -o $@
	$(SIZE) $@
	$(PYTHON) $(ROOT)/tools/check_ramfunc.py $@ $(CROSS)objdump

build/composer.bin: build/composer.elf
	$(OBJCOPY) -O binary --gap-fill 0xFF $< $@

IMAGE_NAME ?= moth

image: build/composer.bin
	$(call LP_IMAGE,build/composer.bin,$(IMAGE_NAME))

# Diagnostic variants of the same image (not for release):
#   make P2_DEFINES="-DP2_DIAG=1" image   demo autostart, overload stop, FX bypass hold
# Run `make clean` first when switching variants.

# Capture the page currently on the panel over USB (libplay screenshot tool).
# Navigate with the screen keys, then run: make screenshot LABEL=bt_01_rest
LABEL ?= bt_page
screenshot:
	$(PYTHON) $(LIBPLAY_DIR)/tools/play_screenshot.py \
	    --out build/screenshots --label $(LABEL)

# ------------------------------------------------------- PC emulator ------
# The sim runner executes the real app and libplay code on the PC.  The
# bt8xxemu backend is optional and lives outside this repository.
SIM_EVE ?= raster
FONT_DIAG ?= 1
LP := $(LIBPLAY_DIR)
SIM_APP_CFLAGS := $(APP_CFLAGS) $(APP_INC) -DSIM_BUILD=1 \
                   -DUI_FONT_DIAG=$(FONT_DIAG) \
                   -Wno-unused-function -Wno-unused-variable
include $(LIBPLAY_DIR)/sim/sim.mk
# The simulator-only test harness (core/sim_harness.c) is never in the
# board image.
SIM_APP_SRC := $(APP_SRC) core/sim_harness.c
$(eval $(call SIM_APP,composer,$(SIM_APP_SRC)))

sim: $(SIM_B)/composer

.PHONY: image clean screenshot sim
clean:
	rm -rf build $(LPB)/composer

# Header dependencies written by -MMD: rebuild every TU that saw a changed
# header (see the note above APP_CFLAGS).  Includes the image objects under
# $(LPB)/composer and every sim tree (SIM_B may be overridden, e.g. the ASan
# boot build).  Missing files are ignored; make regenerates them on the next
# compile.
COMPOSER_DEPS := $(shell find $(LPB)/composer $(SIM_B)/obj -name '*.d' 2>/dev/null)
-include $(COMPOSER_DEPS)

# Number of app translation units in the link: tools/check_abi.py --expect
# compares it with the composer_abi_tu stamps, so an object left over from an
# older tree (no stamp) fails the gate instead of the board.
print-app-src:
	@echo $(words $(APP_SRC))

# The ARM toolchain prefix in use (config.mk or PATH), for scripts.
print-cross:
	@echo $(CROSS)
.PHONY: print-app-src print-cross

