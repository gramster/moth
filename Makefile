# Moth: a 16-track polyphonic synth composer firmware for the Polyend Play.
#
# This Makefile builds the host tests and tools (`make help`).  The board
# image is built by apps/composer/Makefile.
#
# engine/ and seq/ are plain C11 and never see libplay.  The host build uses
# the same strict floating-point flags as the board DSP build.

# Machine-specific settings (toolchain prefix, emulator paths) go in an
# optional, untracked config.mk; see config.mk.example.
-include config.mk

# Bridgetek EVE emulator install (optional); set EVE_EMU_ROOT in config.mk.
EVE_EMU_ROOT ?= /opt/eve-emu-root
export EVE_EMU_ROOT
UI_EMU_ROOT ?= $(EVE_EMU_ROOT)

HOSTCC     ?= cc
HOST_CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror \
               -ffp-contract=off -Wdouble-promotion \
               -fsingle-precision-constant \
               -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
               -I. -Iengine -Ihost -Iseq -Iseq/gen -Iseq/harmony \
               -Imodel -Irt -Ifx

PLAY ?= 0
# The composer app's source folders; its headers are included by bare name.
COMPOSER_DIRS := core frame pages control patch
COMPOSER_INC  := $(addprefix -Iapps/composer/,$(COMPOSER_DIRS))
ENGINE_SRC := $(wildcard engine/*.c) $(wildcard engine/engines/*.c)
SEQ_SRC    := $(wildcard seq/*.c) $(wildcard seq/gen/*.c) \
              $(wildcard seq/harmony/*.c) $(wildcard seq/mod/*.c)
SEQ_LIB    := $(filter-out seq/out.c,$(SEQ_SRC))
MODEL_SRC  := $(wildcard model/*.c) $(wildcard rt/*.c)
# Host UI screenshot & page tests link the same soft rasteriser.
# The unified STEP page's generator board.  ui_knobs.c dispatches to it, so
# every test that links the shared dial board links it too.
GEN_BOARD_SRC := apps/composer/pages/gen_board.c apps/composer/pages/gen_board_data.c \
                 apps/composer/pages/gen_board_page.c
UI_SOUND_SRC  := apps/composer/pages/ui_sound.c apps/composer/pages/ui_sound_env.c \
                 apps/composer/pages/ui_sound_draw.c
UI_SHOT_SRC := ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c \
               ui/backend_soft.c apps/composer/frame/ui_mode.c \
               ui/bt/bt_common.c
HOST_LIB   := host/script.c host/render_core.c host/wav.c
# Insert effects, one file each (see fx/fx_insert_internal.h).
FX_INS_SRC := $(wildcard fx/inserts/*.c)
FX_SRC     := $(filter-out fx/fx_bench.c,$(wildcard fx/*.c)) $(FX_INS_SRC)
PERF_FX_SRC := fx/fx_core.c fx/fx_sends.c fx/fx_reverb.c fx/fx_delay.c \
               fx/fx_delay_arm.c fx/fx_tail.c fx/fx_comp.c \
               fx/fx_insert.c fx/fx_insert_dispatch.c fx/fx_insert_mod.c \
               $(FX_INS_SRC) fx/fx_liquid.c fx/fx_shatter.c
FX_HDRS    := $(wildcard fx/*.h)
HDRS       := $(wildcard engine/*.h) $(wildcard engine/engines/*.h) \
              $(wildcard host/*.h) $(wildcard seq/*.h) $(wildcard seq/*/*.h) \
              $(wildcard model/*.h) $(wildcard rt/*.h)

B          := build

all: test

# ------------------------------------------------------------------ help ---
help:
	@echo "Moth host targets (the board image is built in apps/composer)"
	@echo ""
	@echo "Host checks (no board needed):"
	@echo "  test          build and run every host test, golden check and layering"
	@echo "  fx-test       run the FX, LIQUID and SHATTER suites"
	@echo "  fuzz          persistence fuzz under ASan/UBSan"
	@echo "  fuzz-all      persistence and DSP fuzzers"
	@echo "  check-san     QA invariants under ASan/UBSan"
	@echo "  rect-sweep    widget-rect sweep across every host-linkable screen"
	@echo "  text-fit      text overflow/overlap sweep"
	@echo "  asm-test      ARM DSP cases under Renode plus the host comparator"
	@echo "  fuzz-ui       random panel input vs the ASan simulator (FUZZ_SEEDS=1-40)"
	@echo "  tsan         thread-sanitizer runtime and ownership tests"
	@echo "  golden        accept new golden hashes (only after an intended change)"
	@echo ""
	@echo "Host tools and sound:"
	@echo "  render        render tests/scripts/*.txt to tests/golden/wav/"
	@echo "  bench-host    cycles per voice per block for every engine"
	@echo ""
	@echo "Simulator:"
	@echo "  sim           build the PC simulator (EVE emulator if EVE_EMU_ROOT, else raster)"
	@echo "  walk          walk every screen in the simulator (WALK_SCREENS=...)"
	@echo "  walk-matrix   the same walk across the screen matrix"
	@echo "  buttons-test  the six right-hand buttons on every screen"
	@echo "  project-test  PROJECT page: SAVE AS, NEW, LOAD, DELETE in the sim"
	@echo "  resume-test   the next boot reopens the last session (not a forced one)"
	@echo ""
	@echo "Board (ARM toolchain):"
	@echo "  make -C apps/composer PLAY=1 IMAGE_NAME=<tag> image"
	@echo "  tools/gates.sh <tag>   build the image and run the release gates"
	@echo "                         (flash, SRAM, ABI, deps, symbols).  Never flashes."
	@echo ""
	@echo "Housekeeping:"
	@echo "  clean         remove build/"

# ---------------------------------------------------------------- engine ----
$(B)/test_env_curve: tests/test_env_curve.c engine/env_curve.c engine/dsp_lut.c engine/sine_table.c engine/env_curve.h $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iengine $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_engine: tests/test_engine.c $(ENGINE_SRC) $(HOST_LIB) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_sound_ref: tests/test_sound_ref.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_filter: tests/test_filter.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

test-filter: $(B)/test_filter
	./$(B)/test_filter

$(B)/test_ui_fmt: tests/test_ui_fmt.c ui/ui_fmt.c ui/ui_fmt.h
	@mkdir -p $(B)
	$(HOSTCC) $(filter-out -fsingle-precision-constant -Wdouble-promotion,$(HOST_CFLAGS)) -I. $(filter %.c,$^) -lm -o $@

$(B)/test_ui_sound: tests/test_ui_sound.c $(UI_SOUND_SRC) apps/composer/pages/ui_sample_rack.c apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c apps/composer/patch/wt_random.c apps/composer/patch/smp_random.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) apps/composer/frame/ui_textentry.c apps/composer/control/mapping.c $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(UI_SHOT_SRC) $(HDRS) apps/composer/pages/ui_sound.h apps/composer/pages/ui_fxpage.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_ui_popup: tests/test_ui_popup.c apps/composer/core/app_knobs.c \
                     apps/composer/pages/ui_session.c apps/composer/control/session_view.c \
                     apps/composer/frame/ui_popup.c $(UI_SOUND_SRC) \
                     apps/composer/pages/ui_sample_rack.c \
                     apps/composer/pages/ui_filter.c \
                     apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c \
                     apps/composer/patch/wt_random.c                     apps/composer/patch/smp_random.c \
                     apps/composer/frame/ui_textentry.c apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c \
                     apps/composer/pages/ui_fxpage.c \
                     apps/composer/pages/ui_settings.c apps/composer/pages/ui_settings_pages.c apps/composer/core/midi_io.c \
                     fx/fx_params.c fx/fx_global.c fx/fx_reverb.c \
                     fx/fx_delay.c fx/fx_delay_arm.c \
                     fx/fx_comp.c \
                     fx/fx_sends.c fx/fx_core.c fx/fx_insert.c \
                     fx/fx_insert_dispatch.c fx/fx_insert_mod.c $(FX_INS_SRC) \
                     fx/fx_liquid.c \
                     fx/fx_shatter.c apps/composer/frame/ui_mode.c \
                     apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c \
                     $(GEN_BOARD_SRC) apps/composer/frame/ui_cmd.c \
                     apps/composer/control/mapping.c ui/theme.c ui/gfx.c \
                     ui/fonts_data.c \
                     ui/backend_soft.c ui/bt/bt_common.c ui/ui_fmt.c \
                     $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS) \
                     apps/composer/frame/ui_popup.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) -Isdk/libplay/include -ffunction-sections -fdata-sections $(filter %.c,$^) -Wl,--gc-sections -lm -o $@

# The sample SOUND pages (RACK reserved, PLAY & CHOP, SHAPE & ENV): the
# four-page plan, both 15-knob boards, the compact-rack SAMPLE cell,
# per-target envelope stores and the randomizer step.
$(B)/test_sample_pages: tests/test_sample_pages.c apps/composer/frame/frame_nav.c \
	$(UI_SOUND_SRC) apps/composer/pages/ui_sample_rack.c apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c \
	apps/composer/patch/wt_random.c apps/composer/patch/smp_random.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) apps/composer/frame/ui_textentry.c \
	apps/composer/control/mapping.c apps/composer/pages/ui_fxpage.c \
	apps/composer/pages/ui_settings.c apps/composer/pages/ui_settings_pages.c \
	apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c apps/composer/frame/ui_cmd.c \
	apps/composer/pages/ui_project.c apps/composer/pages/ui_session.c apps/composer/control/session_view.c \
	apps/composer/core/midi_io.c $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) \
	$(FX_SRC) $(UI_SHOT_SRC) $(HDRS) apps/composer/pages/ui_sound.h apps/composer/frame/frame_nav.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iui $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_settings_pages: tests/test_settings_pages.c apps/composer/pages/ui_settings.c apps/composer/pages/ui_settings_pages.c apps/composer/core/midi_io.c apps/composer/control/mapping.c $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(UI_SHOT_SRC) $(HDRS) apps/composer/pages/ui_settings.h apps/composer/core/midi_io.h apps/composer/frame/ui_mode.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_fw_update: tests/fw_update_test.c sdk/libplay/src/fw_image_k66.c \
                     sdk/libplay/src/hal_fw_update.c apps/composer/core/fw_update.h \
                     sdk/libplay/include/fw_image_k66.h sdk/libplay/include/hal_fw_update.h
	@mkdir -p $(B)
	$(HOSTCC) $(filter-out -fsingle-precision-constant,$(HOST_CFLAGS)) \
	    -I. -Isdk/libplay/include $(filter %.c,$^) -o $@

# The six right-hand buttons through the real frame dispatcher (button_event
# in app_input.c).  The app's board globals are supplied by the test.
$(B)/test_buttons: tests/test_buttons.c apps/composer/core/app_input.c \
                   apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c \
                   apps/composer/pages/ui_project.c \
                   apps/composer/control/mapping.c apps/composer/frame/ui_mode.c \
                   apps/composer/frame/ui_cmd.c apps/composer/control/step_lane.c \
                   $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) \
                   ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c \
                   ui/backend_soft.c \
                   ui/bt/bt_common.c $(HDRS) apps/composer/frame/ui_mode.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Wno-missing-prototypes -Iui $(COMPOSER_INC) -Isdk/libplay/include -ffunction-sections -fdata-sections $(filter %.c,$^) -Wl,--gc-sections -lm -o $@

$(B)/test_ui_mode: tests/test_ui_mode.c ui/bt/bt_core.c $(UI_SHOT_SRC) apps/composer/frame/ui_mode.h $(HDRS) engine/dsp_lut.c engine/sine_table.c seq/harmony/scales.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iui $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_font_cover: tests/test_font_cover.c $(UI_SHOT_SRC) engine/dsp_lut.c engine/sine_table.c $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iui $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_load_order: tests/test_load_order.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -o $@ $<

$(B)/test_soak_stage: tests/test_soak_stage.c rt/soak_stage.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -o $@ $<

$(B)/test_font_packed: tests/test_font_packed.c ui/fonts_compressed.c ui/puff.c ui/fonts.h ui/puff.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iui $(filter %.c,$^) -lm -o $@

$(B)/test_ui_project: tests/test_ui_project.c apps/composer/pages/ui_project.c apps/composer/frame/ui_textentry.c apps/composer/control/mapping.c $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(UI_SHOT_SRC) $(HDRS) apps/composer/pages/ui_project.h apps/composer/frame/ui_textentry.h apps/composer/frame/ui_mode.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_ui_textentry: tests/test_ui_textentry.c apps/composer/frame/ui_textentry.c $(UI_SHOT_SRC) $(HDRS) apps/composer/frame/ui_textentry.h apps/composer/frame/ui_mode.h engine/dsp_lut.c engine/sine_table.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_ui_step: tests/test_ui_step.c ui/bt/bt_core.c ui/bt/bt_common.c \
                   ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c \
                   ui/backend_soft.c apps/composer/frame/ui_mode.c \
                   engine/dsp_lut.c engine/sine_table.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_ui_step_lane: tests/test_ui_step_lane.c \
                   apps/composer/control/step_lane.c apps/composer/pages/step_lane_page.c \
                   apps/composer/frame/ui_knobs.c apps/composer/control/mapping.c \
                   $(GEN_BOARD_SRC) \
                   apps/composer/frame/ui_mode.c apps/composer/frame/ui_cmd.c \
                   ui/bt/bt_core.c ui/bt/bt_common.c \
                   ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c \
                   ui/backend_soft.c \
                   $(MODEL_SRC) $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

# Boot order: the sequence the audio path and the SDRAM pools depend on.
$(B)/test_sd_retry: tests/test_sd_retry.c apps/composer/core/sd_retry.c \
                    apps/composer/core/sd_retry.h sdk/libplay/src/fat32.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_boot_order: tests/test_boot_order.c apps/composer/core/boot_order.c \
                      apps/composer/core/boot_order.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

# Unified STEP page, GEN half: board, carousel, actions, pads and the page.
$(B)/test_gen_ui: tests/test_gen_ui.c \
                   apps/composer/pages/gen_board.c apps/composer/pages/gen_board_data.c \
                   apps/composer/pages/gen_board_page.c \
                   apps/composer/control/step_lane.c apps/composer/pages/step_lane_page.c \
                   apps/composer/frame/ui_mode.c apps/composer/frame/ui_cmd.c \
                   apps/composer/control/mapping.c \
                   ui/bt/bt_core.c ui/bt/bt_common.c \
                   ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c \
                   ui/backend_soft.c \
                   $(MODEL_SRC) $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_ui_autom: tests/test_ui_autom.c ui/bt/bt_core.c ui/bt/bt_common.c \
                   ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c \
                   ui/backend_soft.c apps/composer/frame/ui_mode.c \
                   apps/composer/control/mapping.c apps/composer/frame/ui_cmd.c \
                   $(UI_MODE_HDRS) $(MODEL_SRC) $(SEQ_LIB) $(ENGINE_SRC) $(HDRS) \
                   engine/dsp_lut.c engine/sine_table.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@


$(B)/test_ui_rec: tests/test_ui_rec.c ui/bt/bt_common.c \
                  ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c \
                  ui/backend_soft.c \
                  engine/dsp_lut.c engine/sine_table.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_ui_fxpage: tests/test_ui_fxpage.c apps/composer/pages/ui_fxpage.c $(UI_SOUND_SRC) apps/composer/pages/ui_sample_rack.c apps/composer/patch/smp_random.c apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c apps/composer/patch/wt_random.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) apps/composer/frame/ui_textentry.c apps/composer/control/mapping.c $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(FX_SRC) $(UI_SHOT_SRC) $(HDRS) apps/composer/pages/ui_sound.h apps/composer/pages/ui_fxpage.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

# The FX board command sink: DELAY PING must reach the DSP parameter.
# app_fx.c is an app-only TU; only the sink paths used here are linked, so
# the main-loop symbols it does not call stay unresolved.
$(B)/test_fx_sink: tests/test_fx_sink.c apps/composer/core/app_fx.c rt/cmd.c \
                   engine/dsp_lut.c engine/sine_table.c \
                   $(HDRS) apps/composer/pages/ui_fxpage.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm \
		-Wl,--unresolved-symbols=ignore-all -o $@

# RANDOMIZE/MUTATE: the page engine through the real
# SOUND/FILTER/MIX/FX boards, the STEP/GEN and AUTOM randomizers, the MOD pin
# depths, the opt-outs, determinism, the mutate bound and one-undo-step.
$(B)/test_randomize: tests/test_randomize.c apps/composer/patch/randomize_engine.c \
	apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c \
	apps/composer/pages/ui_filter.c apps/composer/pages/ui_fxpage.c $(UI_SOUND_SRC) \
	apps/composer/pages/ui_sample_rack.c apps/composer/patch/smp_random.c \
	apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c apps/composer/patch/wt_random.c \
	apps/composer/frame/ui_knobs.c \
	apps/composer/control/step_lane.c $(GEN_BOARD_SRC) apps/composer/frame/ui_textentry.c \
	apps/composer/control/mapping.c $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) \
	$(FX_SRC) $(UI_SHOT_SRC) $(HDRS) apps/composer/pages/ui_sound.h \
	apps/composer/pages/ui_fxpage.h apps/composer/patch/randomize_engine.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

# The widget-rect class sweep: every host-linkable screen x every page
# x every highlight x value extremes, through validate_widget_rects and
# validate_bt_gaps.  Prints "FAIL <screen>/<source>/page<hl>/<state>: err".
rect-sweep: $(B)/rect_sweep
	./$(B)/rect_sweep

# FLASH B: the font-consolidation text-fit gate.  Same screen sweep, only the
# on-panel / in-box / no-text-overlap / 59 px dial-tile rule, so it is green
# independently of the known tile-corner rect exceptions above.
text-fit: $(B)/rect_sweep
	RECT_SWEEP_TEXT_ONLY=1 ./$(B)/rect_sweep

$(B)/rect_sweep: tests/rect_sweep.c apps/composer/frame/frame_nav.c \
	$(UI_SOUND_SRC) apps/composer/pages/ui_sample_rack.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) apps/composer/pages/ui_fxpage.c \
	apps/composer/pages/ui_filter.c \
	apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c apps/composer/patch/wt_random.c apps/composer/patch/smp_random.c \
	apps/composer/pages/ui_settings.c apps/composer/pages/ui_settings_pages.c \
	apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c apps/composer/frame/ui_cmd.c \
	apps/composer/pages/ui_project.c apps/composer/pages/ui_session.c apps/composer/control/session_view.c \
	apps/composer/frame/ui_textentry.c apps/composer/core/midi_io.c apps/composer/control/mapping.c \
	$(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(FX_SRC) $(UI_SHOT_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_boot_splash: tests/test_boot_splash.c apps/composer/core/boot_splash.c $(UI_SHOT_SRC) apps/composer/core/boot_splash.h engine/dsp_lut.c engine/sine_table.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_midi_io: tests/test_midi_io.c apps/composer/core/midi_io.c apps/composer/core/midi_io.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

# The SOUND screens are host-rendered from the page's own display list (the frame
# has no caller for them).  Older committed screens are EVE
# emulator captures of the composer build; their tests still take --shots, and
# `make -C apps/composer ... sim` + a script regenerates the emulator ones.
u8-shots: $(B)/test_ui_sound $(B)/test_ui_fxpage
	@mkdir -p $(B)/reports/u8_shots
	./$(B)/test_ui_sound --shots $(B)/reports/u8_shots
	./$(B)/test_ui_fxpage --shots $(B)/reports/u8_shots
	@python3 -c "import glob, numpy as np; from PIL import Image; \
[Image.fromarray(np.asarray(Image.open(p).convert('RGB')).repeat(2, 0).repeat(2, 1)) \
 .save(p[:-4] + '.png') \
 for p in sorted(glob.glob('$(B)/reports/u8_shots/*.ppm'))]"
	@rm -f $(B)/reports/u8_shots/*.ppm

$(B)/test_autom_dests: tests/test_autom_dests.c seq/out.c apps/composer/control/autom_apply.h apps/composer/patch/randomize_engine.c apps/composer/pages/ui_fxpage.c rt/telemetry.c apps/composer/control/mapping.c apps/composer/control/presets.c apps/composer/frame/ui_mode.c apps/composer/frame/ui_cmd.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) $(UI_SOUND_SRC) apps/composer/pages/ui_sample_rack.c apps/composer/patch/smp_random.c apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c apps/composer/patch/wt_random.c apps/composer/frame/ui_textentry.c ui/bt/bt_common.c model/sample_lib.c model/preset_lib.c model/rack.c model/play.c model/session.c model/boundary.c model/session_file.c model/session_live.c ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c engine/param_pages.c model/model.c model/project.c model/gen_unified.c model/autom.c model/param.c rt/cmd.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iui $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_composer: tests/test_composer.c apps/composer/patch/randomize_engine.c apps/composer/pages/ui_fxpage.c rt/telemetry.c apps/composer/control/mapping.c apps/composer/control/presets.c apps/composer/frame/ui_mode.c apps/composer/frame/ui_cmd.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) $(UI_SOUND_SRC) apps/composer/pages/ui_sample_rack.c apps/composer/patch/smp_random.c apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c apps/composer/patch/wt_random.c apps/composer/frame/ui_textentry.c ui/bt/bt_common.c model/sample_lib.c model/preset_lib.c model/rack.c model/play.c model/session.c model/boundary.c model/session_file.c model/session_live.c ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c engine/param_pages.c model/model.c model/project.c model/gen_unified.c model/autom.c model/param.c rt/cmd.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iui $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_cue: tests/test_cue.c model/project.c model/model.c model/autom.c model/play.c model/session.c model/boundary.c model/session_file.c model/session_live.c model/gen_unified.c model/param.c model/rack.c model/sample_lib.c rt/cmd.c rt/fastmath.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iui $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_mod: tests/test_mod.c seq/mod/mod.c seq/rng.c rt/fastmath.c $(ENGINE_SRC) $(HDRS) seq/mod/mod.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_invariants: tests/test_invariants.c $(ENGINE_SRC) seq/mod/mod.c seq/rng.c rt/fastmath.c $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_seq: tests/seq/test_seq.c engine/dsp_lut.c engine/sine_table.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_stepseq: tests/seq/test_stepseq.c seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

# Unified STEP+GEN: determinism, ranges, fill-to-length, locks, MUTATE,
# bar-boundary source switch, the Conductor bus and persistence.
$(B)/test_gen_unified: tests/seq/test_gen_unified.c seq/out.c $(SEQ_LIB) $(MODEL_SRC) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

test-gen-unified: $(B)/test_gen_unified
	./$(B)/test_gen_unified

$(B)/test_voice_lfo: tests/model/test_voice_lfo.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_metronome: tests/model/test_metronome.c model/metronome.c engine/sine_table.c engine/dsp_lut.c $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_metro_sched: tests/test_metro_sched.c rt/metro_sched.c rt/metro_sched.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_rack: tests/model/test_rack.c apps/composer/patch/smp_random.c $(MODEL_SRC) $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS) apps/composer/patch/smp_random.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_sample_lib: tests/model/test_sample_lib.c model/sample_lib.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_b7: tests/model/test_b7.c $(MODEL_SRC) $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@



$(B)/test_sample_edit: tests/model/test_sample_edit.c $(MODEL_SRC) $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_session_audio: tests/model/test_session_audio.c apps/composer/control/step_play.c \
                         $(ENGINE_SRC) $(SEQ_LIB) seq/out.c $(MODEL_SRC) $(FX_SRC) \
                         $(HDRS) apps/composer/control/step_play.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(COMPOSER_INC) -Ifx $(filter %.c,$^) -lm -o $@

$(B)/test_session: tests/model/test_session.c $(MODEL_SRC) $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_fx_tail: tests/test_fx_tail.c fx/fx_tail.c $(FX_SRC) engine/dsp_lut.c engine/sine_table.c $(FX_HDRS) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Ifx $(filter %.c,$^) -lm -o $@

$(B)/test_project: tests/model/test_project.c $(MODEL_SRC) $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_model: tests/model/test_model.c $(MODEL_SRC) $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_preset_lib: tests/test_preset_lib.c model/preset_lib.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/gen_factory_presets: tools/gen_factory_presets.c model/preset_lib.c model/param.c \
                          apps/composer/control/mod_audio.c $(FX_SRC) $(SEQ_LIB) $(ENGINE_SRC) $(HDRS) $(FX_HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

factory-presets: $(B)/gen_factory_presets
	./$(B)/gen_factory_presets --out-dir presets/banks --verify

$(B)/test_block_prep: tests/rt/test_block_prep.c rt/block_prep.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/test_rt: tests/rt/test_rt.c rt/cmd.c rt/telemetry.c model/param.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -pthread -lm -o $@

$(B)/test_rt_tsan: tests/rt/test_rt.c rt/cmd.c rt/telemetry.c model/param.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) -std=c11 -O1 -g -fsanitize=thread -ffp-contract=off \
	    -Wdouble-promotion -fsingle-precision-constant -Wall -Wextra \
	    -Werror -I. -Iengine -Iseq -Imodel -Irt \
	    $(filter %.c,$^) -pthread -lm -o $@

$(B)/test_load_hold_tsan: tests/rt/test_load_hold.c $(MODEL_SRC) $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) -std=c11 -O1 -g -fsanitize=thread -ffp-contract=off \
	    -Wdouble-promotion -fsingle-precision-constant -Wall -Wextra \
	    -Werror -I. -Iengine -Ihost -Iseq -Iseq/gen \
	    -Iseq/harmony -Imodel -Irt \
	    $(filter %.c,$^) -pthread -lm -o $@

# Fixture generator for M7 PlayEmu SD tests. It calls the real project
# serializer; no host UI simulator is involved.
$(B)/make_qemu_project: tools/make_qemu_project.c $(MODEL_SRC) $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(filter-out -fsingle-precision-constant,$(HOST_CFLAGS)) \
		-Wno-unknown-attributes -Wno-unknown-pragmas \
		$(filter %.c,$^) -lm -o $@

$(B)/test_ownership_tsan: tests/rt/test_ownership.c seq/out.c $(MODEL_SRC) $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) -std=c11 -O1 -g -fsanitize=thread -ffp-contract=off \
	    -Wdouble-promotion -fsingle-precision-constant -Wall -Wextra \
	    -Werror -I. -Iengine -Ihost -Iseq -Iseq/gen \
	    -Iseq/harmony -Imodel -Irt \
	    $(filter %.c,$^) -pthread -lm -o $@

$(B)/render: host/render.c $(ENGINE_SRC) $(HOST_LIB) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/bench: host/bench.c $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@


$(B)/test_combined_stress: tests/test_combined_stress.c $(ENGINE_SRC) $(SEQ_LIB) $(MODEL_SRC) $(FX_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Ifx $(filter %.c,$^) -lm -o $@

# STEP/GEN lane playback: a pattern whose data is only in the lane model must
# reach the engine, and a fresh generator pattern must still sound.
$(B)/test_lane_audio: tests/test_lane_audio.c apps/composer/control/step_play.c \
                       apps/composer/control/step_lane.c ui/ui_fmt.c $(ENGINE_SRC) \
                       $(SEQ_LIB) seq/out.c $(MODEL_SRC) $(FX_SRC) $(HDRS) \
                       apps/composer/control/step_play.h apps/composer/control/step_lane.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(COMPOSER_INC) -Ifx $(filter %.c,$^) -lm -o $@

$(B)/test_fx_liquid: tests/test_fx_liquid.c fx/fx_liquid.c fx/fx_liquid.h engine/dsp_lut.c engine/dsp_lut.h engine/sine_table.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Ifx $(filter %.c,$^) -lm -o $@

$(B)/test_fx_shatter: tests/test_fx_shatter.c fx/fx_shatter.c fx/fx_shatter.h engine/dsp_lut.c engine/dsp_lut.h engine/sine_table.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Ifx $(filter %.c,$^) -lm -o $@

$(B)/render_e6_2_demos: tests/tools/render_e6_2_demos.c fx/fx_liquid.c fx/fx_liquid.h $(ENGINE_SRC) host/wav.c $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Ifx $(filter %.c,$^) -lm -o $@

$(B)/render_e7_demos: tests/tools/render_e7_demos.c fx/fx_shatter.c fx/fx_shatter.h $(ENGINE_SRC) host/wav.c $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Ifx $(filter %.c,$^) -lm -o $@

# ------------------------------------------------------------------ test ----
# The LUT accuracy test compares against double-precision libm, so it is
# built without -fsingle-precision-constant / -Wdouble-promotion.
$(B)/test_page_nav: tests/test_page_nav.c apps/composer/frame/frame_nav.c apps/composer/frame/frame_nav.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_ui_ab: tests/test_ui_ab.c apps/composer/frame/frame_nav.c \
	$(UI_SOUND_SRC) apps/composer/pages/ui_sample_rack.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) apps/composer/pages/ui_fxpage.c \
	apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c apps/composer/patch/wt_random.c apps/composer/patch/smp_random.c \
	apps/composer/pages/ui_settings.c apps/composer/pages/ui_settings_pages.c \
	apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c apps/composer/frame/ui_cmd.c \
	apps/composer/pages/ui_project.c apps/composer/pages/ui_session.c apps/composer/control/session_view.c \
	apps/composer/frame/ui_textentry.c \
	apps/composer/core/midi_io.c apps/composer/control/mapping.c \
	ui/bt/bt_core.c ui/bt/bt_common.c ui/theme.c ui/gfx.c ui/ui_fmt.c \
	ui/fonts_data.c apps/composer/frame/ui_mode.c \
	$(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(FX_SRC) $(UI_SHOT_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iui $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_page_nav_real: tests/test_page_nav_real.c apps/composer/frame/frame_nav.c \
	$(UI_SOUND_SRC) apps/composer/pages/ui_sample_rack.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) apps/composer/pages/ui_fxpage.c \
	apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c apps/composer/patch/wt_random.c apps/composer/patch/smp_random.c \
	apps/composer/pages/ui_settings.c apps/composer/pages/ui_settings_pages.c \
	apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c apps/composer/frame/ui_cmd.c \
	apps/composer/pages/ui_project.c apps/composer/pages/ui_session.c apps/composer/control/session_view.c \
	apps/composer/frame/ui_textentry.c \
	apps/composer/core/midi_io.c apps/composer/control/mapping.c \
	$(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(FX_SRC) $(UI_SHOT_SRC) $(HDRS) \
	apps/composer/pages/ui_sound.h apps/composer/pages/ui_fxpage.h \
	apps/composer/pages/ui_settings.h apps/composer/frame/frame_nav.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. -Iui $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_encoder_path: tests/test_encoder_path.c apps/composer/core/encoder_path.c sdk/libplay/src/encoder_core.c sdk/libplay/include/encoder_core.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Isdk/libplay/include $(filter %.c,$^) -o $@

$(B)/modprof: tools/modprof.c apps/composer/control/mod_audio.c $(FX_SRC) \
              model/param.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS) \
              apps/composer/control/mod_audio.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

modprof: $(B)/modprof
	./$(B)/modprof

$(B)/test_mod_audio: tests/test_mod_audio.c apps/composer/control/mod_audio.c \
                     $(FX_SRC) model/param.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS) \
                     apps/composer/control/mod_audio.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_cpu_guard: tests/test_cpu_guard.c rt/cpu_guard.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -o $@

$(B)/test_main_sched: tests/test_main_sched.c rt/main_sched.c rt/main_sched.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -o $@

$(B)/test_watchdog: tests/test_watchdog.c rt/watchdog.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -o $@

$(B)/test_dsp_lut: tests/test_dsp_lut.c engine/dsp_lut.c engine/dsp_lut.h engine/sine_table.c
	@mkdir -p $(B)
	$(HOSTCC) $(filter-out -fsingle-precision-constant -Wdouble-promotion,$(HOST_CFLAGS)) $(filter %.c,$^) -lm -o $@


dead-ui:
	bash tests/check_dead_ui.sh

test: dead-ui $(B)/test_mod_e2e $(B)/test_ui_mod $(B)/test_ui_sample_rack $(B)/test_mod_audio $(B)/test_mod $(B)/test_buttons $(B)/test_randomize  $(B)/test_b7 $(B)/test_autom_dests $(B)/test_boot_splash $(B)/test_combined_stress $(B)/test_composer $(B)/test_cue $(B)/test_cpu_guard $(B)/test_dsp_lut $(B)/test_encoder_path $(B)/test_engine $(B)/test_sound_ref $(B)/test_env_curve $(B)/test_filter $(B)/test_font_cover $(B)/test_font_packed $(B)/test_fx_liquid $(B)/test_fx_shatter $(B)/test_invariants $(B)/test_knob_dispatch $(B)/test_knob_maps $(B)/test_load_order $(B)/test_soak_stage $(B)/test_main_sched $(B)/test_metro_sched $(B)/test_metronome $(B)/test_midi_io $(B)/test_model $(B)/test_preset_lib $(B)/test_page_nav $(B)/test_page_nav_real $(B)/test_project $(B)/test_rt $(B)/test_block_prep $(B)/test_session $(B)/test_fx_tail $(B)/test_sample_edit $(B)/test_sample_lib $(B)/test_seq $(B)/test_session_audio $(B)/test_stepseq $(B)/test_boot_order $(B)/test_sd_retry $(B)/test_ui_ab $(B)/test_ui_popup $(B)/test_ui_autom $(B)/test_ui_fmt $(B)/test_ui_fxpage $(B)/test_fx_sink $(B)/test_ui_mode $(B)/test_ui_project $(B)/test_ui_session $(B)/test_ui_rec $(B)/test_settings_pages $(B)/test_fw_update $(B)/test_ui_sound $(B)/test_ui_step $(B)/test_ui_textentry $(B)/test_ux_cols $(B)/test_voice_lfo $(B)/test_watchdog layering $(B)/test_sample_pages $(B)/test_ui_step_lane $(B)/test_gen_ui $(B)/test_gen_unified $(B)/test_lane_audio $(B)/test_fx_inserts $(B)/test_rack $(B)/test_reverb_play
	./$(B)/test_reverb_play
	./$(B)/test_font_cover
	./$(B)/test_font_packed
	./$(B)/test_load_order
	./$(B)/test_soak_stage
	./$(B)/test_ui_fmt
	./$(B)/test_env_curve
	./$(B)/test_encoder_path
	./$(B)/test_page_nav
	./$(B)/test_page_nav_real
	./$(B)/test_cpu_guard
	./$(B)/test_main_sched
	./$(B)/test_watchdog
	./$(B)/test_dsp_lut
	./$(B)/test_engine
	./$(B)/test_sound_ref
	./$(B)/test_invariants
	./$(B)/test_mod
	./$(B)/test_composer
	./$(B)/test_autom_dests
	./$(B)/test_cue
	./$(B)/test_seq
	./$(B)/test_stepseq
	./$(B)/test_boot_order
	./$(B)/test_sd_retry
	./$(B)/test_gen_unified
	./$(B)/test_voice_lfo
	./$(B)/test_metronome
	./$(B)/test_metro_sched
	./$(B)/test_sample_lib
	./$(B)/test_b7
	./$(B)/test_sample_edit
	./$(B)/test_project
	./$(B)/test_session
	./$(B)/test_session_audio
	./$(B)/test_fx_tail
	./$(B)/test_model
	./$(B)/test_preset_lib
	./$(B)/test_rack
	./$(B)/test_rt
	./$(B)/test_block_prep
	./$(B)/test_fx_liquid
	./$(B)/test_fx_inserts
	./$(B)/test_fx_shatter
	./$(B)/test_combined_stress
	./$(B)/test_lane_audio
	./$(B)/test_ui_popup
	./$(B)/test_ui_autom
	./$(B)/test_ui_rec
	./$(B)/test_ui_ab
	@mkdir -p $(B)/shots
	./$(B)/test_ui_session --shots $(B)/shots
	./$(B)/test_buttons
	./$(B)/test_randomize
	./$(B)/test_ui_step
	./$(B)/test_ui_step_lane
	./$(B)/test_gen_ui
	./$(B)/test_ui_sound
	./$(B)/test_sample_pages
	./$(B)/test_ui_fxpage
	./$(B)/test_fx_sink
	./$(B)/test_ui_project
	./$(B)/test_midi_io
	./$(B)/test_boot_splash
	./$(B)/test_ui_textentry
	./$(B)/test_settings_pages
	./$(B)/test_fw_update
	./$(B)/test_knob_maps
	./$(B)/test_knob_dispatch
	./$(B)/test_ui_mode
	./$(B)/test_ux_cols
	./$(B)/test_mod_audio
	./$(B)/test_ui_mod
	./$(B)/test_ui_sample_rack
	./$(B)/test_mod_e2e
	@$(MAKE) --no-print-directory abi-test
fx-liquid-test: $(B)/test_fx_liquid
	./$(B)/test_fx_liquid

e6-2-demos: $(B)/render_e6_2_demos
	@mkdir -p $(B)/reports/e6
	./$(B)/render_e6_2_demos

e7-demos: $(B)/render_e7_demos
	@mkdir -p $(B)/reports/e7
	./$(B)/render_e7_demos

golden: $(B)/test_engine
	./$(B)/test_engine
	./$(B)/test_sound_ref --update-golden

invariants: $(B)/test_invariants
	./$(B)/test_invariants

layering:
	@! grep -R -n -E '#include[[:space:]]*[<"](play_hal|mk66_regs)' engine seq model rt fx 2>/dev/null \
	    || (echo "engine/, seq/, model/, rt/ or fx/ includes a libplay header" >&2; exit 1)
	@! grep -R -n -E '#include[[:space:]]*[<"]((\.\./)*model/|(project|model|param|clips|arrange|autom|record|play|rack|sample_lib|sample_edit|set|metronome)\.h)' seq 2>/dev/null \
	    || (echo "seq/ must not include headers from model/ (breaks layering DAG)" >&2; exit 1)
	@! grep -R -n -E --include='*.c' --include='*.h' --include='*.py' --include='*.md' --include='*.json' --include='*.txt' --exclude-dir=build \
	    'rack_fill_folder|u4_sample_rack_folder|rack_folder|engine_rack|u4_rack_sync|ui_sample_set_rack_sink' \
	    apps model tests tools host 2>/dev/null \
	    || (echo "the rack engine and its sender-less folder load path were removed (L4);" \
	        "a new caller must bring its own gesture and docs" >&2; exit 1)

# -------------------------------------------------------------------- fx ----
$(B)/test_fx: tests/fx/test_fx.c $(FX_SRC) host/wav.c model/param.c $(ENGINE_SRC) $(SEQ_LIB) $(FX_HDRS) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

# FX section inserts: shapes, DC blocker, pools, budget guard.
$(B)/test_fx_inserts: tests/fx/test_fx_inserts.c $(FX_SRC) engine/dsp_lut.c engine/sine_table.c $(FX_HDRS) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(filter %.c,$^) -lm -o $@

# BUG_HUNT P12: the board build (PLAY=1) of the reverb decimates with the half-band
# filter, not a two-sample average.
$(B)/test_reverb_play: tests/fx/test_reverb_play.c fx/fx_reverb.c fx/fx_tail.c engine/dsp_lut.c engine/sine_table.c $(FX_HDRS) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -DPLAY=1 $(filter %.c,$^) -lm -o $@

fx-test: $(B)/test_reverb_play $(B)/test_fx $(B)/test_fx_inserts $(B)/test_fx_liquid $(B)/test_fx_shatter
	@mkdir -p $(B)/reports/fx
	./$(B)/test_reverb_play
	./$(B)/test_fx
	./$(B)/test_fx_inserts
	./$(B)/test_fx_liquid
	./$(B)/test_fx_shatter

$(B)/fxprof: tools/fxprof.c $(FX_SRC) engine/dsp_lut.c engine/sine_table.c $(FX_HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) $(VALGRIND_CFLAGS) $(filter %.c,$^) -lm -o $@

# fxprof needs the valgrind headers (valgrind/callgrind.h); point
# VALGRIND_CFLAGS at them if they are not on the default include path.
VALGRIND_CFLAGS ?=

fxprof: $(B)/fxprof

# ARM toolchain prefix; the default expects arm-none-eabi-* on PATH.
CROSS ?= arm-none-eabi-
export CROSS
ARM_CROSS ?= $(CROSS)
ARM_CC := $(ARM_CROSS)gcc
ARM_OBJDUMP := $(ARM_CROSS)objdump

$(B)/fx_bench.o: fx/fx_bench.c $(FX_SRC) $(FX_HDRS)
	@mkdir -p $(B)
	$(ARM_CC) -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard -O3 \
	    -std=c11 -Wall -Wextra -Werror -ffp-contract=off \
	    -Wdouble-promotion -fsingle-precision-constant \
	    -I. -Ifx -Imodel -Iengine -Iseq -c fx/fx_bench.c -o $@

loopstat: $(B)/fx_bench.o
	python3 tools/loopstat_fx.py $(B)/fx_bench.o $(ARM_OBJDUMP)

# ---------------------------------------------------------------- render ----
DEMO_SCRIPTS := $(wildcard tests/scripts/*.txt)
DEMO_WAVS    := $(patsubst tests/scripts/%.txt,tests/golden/wav/%.wav,$(DEMO_SCRIPTS))

render: $(B)/render
	@mkdir -p tests/golden/wav
	@set -e; for s in $(DEMO_SCRIPTS); do \
	    n=$$(basename $$s .txt); \
	    echo "render $$n"; \
	    ./$(B)/render $$s -o tests/golden/wav/$$n.wav; \
	done

wavs: render

# ----------------------------------------------------------------- bench ----
bench-host: $(B)/bench
	./$(B)/bench

$(B)/drum_probe: tools/drum_probe.c $(ENGINE_SRC) host/wav.c $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(filter %.c,$^) -lm -o $@

drum-probe: $(B)/drum_probe
	@mkdir -p $(B)/reports/drums
	./$(B)/drum_probe render $(B)/reports/drums
	./$(B)/drum_probe bench

tsan: $(B)/test_rt_tsan $(B)/test_ownership_tsan $(B)/test_load_hold_tsan
	./$(B)/test_rt_tsan
	./$(B)/test_ownership_tsan
	./$(B)/test_load_hold_tsan

FUZZ_CFLAGS := -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
               -ffp-contract=off -Wdouble-promotion -fsingle-precision-constant \
               -Wall -Wextra -Werror -I. -Iengine -Iseq -Iseq/gen \
               -Iseq/harmony -Imodel -Irt

$(B)/fuzz_persist: tests/seq/fuzz_persist.c $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(MODEL_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(FUZZ_CFLAGS) $(filter %.c,$^) -lm -o $@

fuzz: $(B)/fuzz_persist
	./$(B)/fuzz_persist

# ------------------------------------------------------------------ board ---
# Board targets.  These need the libplay submodule and the ARM toolchain.
# ------------------------------------------------------------------- ui ----
UI_SRC := ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c ui/backend_soft.c \
          ui/bt/bt_common.c ui/bt/bt_anim.c ui/bt/bt_core.c

# Mode tests: pad -> backend calls, plus the software screen renderer.
UI_MODE_UI_SRC := ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c \
                  ui/backend_soft.c apps/composer/frame/ui_mode.c apps/composer/frame/ui_cmd.c
UI_MODE_HDRS := $(wildcard $(addsuffix /ui_*.h,$(addprefix apps/composer/,$(COMPOSER_DIRS))))







$(B)/test_ui_session: tests/test_ui_session.c apps/composer/pages/ui_session.c apps/composer/control/session_view.c \
                     apps/composer/control/mapping.c apps/composer/frame/ui_mode.c \
                     apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) \
                     ui/bt/bt_common.c ui/theme.c ui/gfx.c ui/ui_fmt.c ui/fonts_data.c \
                     ui/backend_soft.c apps/composer/frame/ui_cmd.c \
                     engine/dsp_lut.c engine/sine_table.c $(MODEL_SRC) \
                     seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS) \
                     apps/composer/pages/ui_session.h apps/composer/control/session_view.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_mod_e2e: tests/test_mod_e2e.c apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c \
                  apps/composer/control/mod_audio.c \
                  ui/bt/bt_common.c \
                  $(UI_MODE_UI_SRC) $(UI_MODE_HDRS) model/param.c \
                  $(FX_SRC) $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_ui_mod: tests/test_ui_mod.c apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c \
                  ui/bt/bt_common.c \
                  $(UI_MODE_UI_SRC) $(UI_MODE_HDRS) $(MODEL_SRC) $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@



# TAPE RACK page: the state machine, geometry, meter and RAM_DL budget
# against a mock backend (ui_sample_rack.c is backend-agnostic).
$(B)/test_ui_sample_rack: tests/test_ui_sample_rack.c \
                    apps/composer/pages/ui_sample_rack.c \
                    $(UI_SOUND_SRC) apps/composer/pages/ui_fxpage.c \
                    apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) apps/composer/frame/ui_textentry.c \
                    apps/composer/control/mapping.c apps/composer/patch/fm_xy.c \
                    apps/composer/patch/fm_random.c apps/composer/patch/wt_random.c \
                    apps/composer/patch/smp_random.c                    $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(FX_SRC) \
                    $(UI_SHOT_SRC) $(HDRS) apps/composer/pages/ui_sample_rack.h
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@

$(B)/test_knob_dispatch: tests/test_knob_dispatch.c apps/composer/core/app_knobs.c \
                        apps/composer/pages/ui_session.c apps/composer/control/session_view.c \
                        apps/composer/pages/gen_board.c apps/composer/pages/gen_board_data.c \
                        apps/composer/pages/gen_board_page.c \
                        apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c \
                        apps/composer/pages/ui_filter.c apps/composer/pages/ui_fxpage.c \
                        apps/composer/pages/ui_settings.c apps/composer/pages/ui_settings_pages.c \
                        fx/fx_params.c fx/fx_global.c fx/fx_reverb.c \
                        fx/fx_delay.c fx/fx_delay_arm.c \
                        fx/fx_comp.c \
                        fx/fx_sends.c fx/fx_core.c fx/fx_insert.c \
                        fx/fx_insert_dispatch.c fx/fx_insert_mod.c $(FX_INS_SRC) \
                        fx/fx_liquid.c \
                        fx/fx_shatter.c apps/composer/core/midi_io.c \
                        apps/composer/frame/ui_mode.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) \
                        apps/composer/frame/ui_cmd.c apps/composer/control/mapping.c \
                        ui/theme.c ui/gfx.c ui/fonts_data.c \
                        engine/dsp_lut.c engine/sine_table.c \
                        ui/bt/bt_common.c ui/ui_fmt.c $(MODEL_SRC) \
                        seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) -Isdk/libplay/include -ffunction-sections -fdata-sections $(filter %.c,$^) -Wl,--gc-sections -lm -o $@

$(B)/test_knob_maps: tests/test_knob_maps.c \
                     $(UI_SOUND_SRC) apps/composer/pages/ui_sample_rack.c apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c \
                     $(GEN_BOARD_SRC) \
                     apps/composer/patch/fm_xy.c apps/composer/patch/fm_random.c \
                     apps/composer/patch/wt_random.c apps/composer/patch/smp_random.c \
                     apps/composer/frame/ui_textentry.c \
                     ui/bt/bt_common.c \
                     apps/composer/pages/ui_settings.c apps/composer/pages/ui_settings_pages.c \
                     apps/composer/pages/ui_mod.c apps/composer/control/mod_view.c \
                     apps/composer/core/midi_io.c apps/composer/control/mapping.c \
                     $(UI_MODE_UI_SRC) $(UI_MODE_HDRS) \
                     $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) \
                     $(FX_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui $(COMPOSER_INC) -Isdk/libplay/include $(filter %.c,$^) -lm -o $@

$(B)/test_ux_cols: tests/test_ux_cols.c apps/composer/control/mapping.c \
                   ui/bt/bt_common.c apps/composer/pages/ui_session.c apps/composer/control/session_view.c \
                   apps/composer/frame/ui_knobs.c apps/composer/control/step_lane.c $(GEN_BOARD_SRC) $(FX_SRC) \
                   $(UI_MODE_UI_SRC) $(UI_MODE_HDRS) engine/dsp_lut.c engine/sine_table.c \
                   $(MODEL_SRC) seq/out.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -Iui -Ifx $(COMPOSER_INC) $(filter %.c,$^) -lm -o $@





ui-mode-test: $(B)/test_buttons
	./$(B)/test_buttons
	./$(B)/test_metronome

$(B)/ui/backend_hal.o: ui/backend_hal.c ui/backend_hal.h $(HDRS)
	@mkdir -p $(B)/ui
	$(HOSTCC) $(HOST_CFLAGS) -I. -Isdk/libplay/include -c $< -o $@

# Compile the generated font tables on the host and inspect the 0x94-byte
# layout against libplay's known-good Archivo28 block.
$(B)/font_check: host/font_check.c ui/fonts_data.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -I. $^ -o $@

# The PC simulator.  It uses the Bridgetek EVE emulator when EVE_EMU_ROOT
# exists and the SDK's in-tree rasteriser otherwise (SIM_EVE=raster|bt8xxemu
# overrides).  The screen walks need the emulator's display-list dumps.
SIM_EVE ?= $(if $(wildcard $(UI_EMU_ROOT)),bt8xxemu,raster)
SIM_ARGS := UI_FONT_COMPRESSED=1 PLAY=1 SIM_EVE=$(SIM_EVE) FONT_DIAG=0
sim:
	$(MAKE) -C apps/composer $(SIM_ARGS) sim

# Host boot regression: the same app under ASan + UBSan for 3 s.  The board
# has no stack protector, so an overflow in the first UI frame only shows as
# a hang there; here it is a sanitizer report (for example a stale object
# that mixes two struct layouts).
# Random-input fuzzing of the real firmware in the headless simulator under
# ASan + UBSan (tools/fuzz_ui.py).  FUZZ_SEEDS is a list or range, e.g. 1-40.
FUZZ_SEEDS ?= 1-8
FUZZ_JOBS  ?= 4
fuzz-ui:
	tools/fuzz_ui.py build
	tools/fuzz_ui.py run --seeds $(FUZZ_SEEDS) -j $(FUZZ_JOBS)

asan-boot:
	@if [ ! -d $(UI_EMU_ROOT) ]; then echo "asan-boot: $(UI_EMU_ROOT) missing, skipped"; \
	else bash tools/asan-boot.sh; fi

# Build-ABI gate: every app object must agree on the layout of the structs
# that cross a file boundary (apps/composer/core/abi_stamp.h).  Cheap: it only
# reads a linked image when one exists.
abi-test:
	@elf=$$(ls apps/composer/build/composer.elf build/sim/composer \
	           build/sim-asan/composer 2>/dev/null | head -1); \
	if [ -z "$$elf" ]; then \
	    echo "abi-test: SKIP (no linked image yet; tools/gates.sh checks the board image)"; \
	else \
	    expect=$$(make -s -C apps/composer print-app-src); \
	    python3 tools/check_abi.py --expect "$$expect" "$$elf"; \
	fi

# Exhaustive simulator walk of every screen (see tools/walk.py).
# WALK_SCREENS=keys,step,sound limits one step's screens.
walk: sim
	@if [ ! -d $(UI_EMU_ROOT) ]; then echo "walk: $(UI_EMU_ROOT) missing, skipped"; \
	else python3 tools/walk.py $(if $(WALK_SCREENS),--screens $(WALK_SCREENS),); fi

walk-matrix: sim
	@if [ ! -d $(UI_EMU_ROOT) ]; then echo "walk-matrix: $(UI_EMU_ROOT) missing, skipped"; \
	else python3 tools/walk.py --matrix; fi

# The six right-hand buttons, one table, on the board's screens.
# These three build the simulator they need, and they FAIL (not skip) when
# it cannot be built - a green-but-vacuous pass hid them in a fresh checkout.
buttons-test: sim
	@if [ ! -x apps/composer/build/sim/composer ]; then \
	    echo "buttons-test: the sim could not be built" >&2; exit 1; fi
	python3 tools/buttons_walk.py

# PROJECT page end to end: SAVE AS, NEW, LOAD, DELETE on a blank card.
project-test: sim
	@if [ ! -x apps/composer/build/sim/composer ]; then \
	    echo "project-test: the sim could not be built" >&2; exit 1; fi
	python3 tools/project_walk.py

# Boot resume: the next start reopens the last saved/loaded project (and a
# NEW project stays empty), instead of forcing COMPOSER.SYN or a blank state.
resume-test: sim
	@if [ ! -x apps/composer/build/sim/composer ]; then \
	    echo "resume-test: the sim could not be built" >&2; exit 1; fi
	python3 tools/resume_walk.py

# From the REC ARMED overlay every screen pad lands on its screen.
rec-overlay-test: sim
	@if [ ! -x apps/composer/build/sim/composer ]; then \
	    echo "rec-overlay-test: the sim could not be built" >&2; exit 1; fi
	python3 tools/rec_overlay_walk.py

# Live wiring: the SETTINGS record rows (COUNT-IN, REC QUANT, and the
# METRO bits through composer_metronome_active) must reach the transport.
settings-live-test: sim
	@if [ ! -x apps/composer/build/sim/composer ]; then \
	    echo "settings-live-test: the sim could not be built" >&2; exit 1; fi
	python3 tools/settings_live_walk.py

# The two removed pads' functions: Shift+Save = PROJECT and Shift+View =
# SETTINGS from every screen and overlay, plus HELP from STEP and REC arm/
# disarm.  Shift is held with XTest, so this needs a display.
shift-open-test: sim
	@if [ ! -x apps/composer/build/sim/composer ]; then \
	    echo "shift-open-test: the sim could not be built" >&2; exit 1; fi
	python3 tools/shift_open_walk.py

# Held A/B is owned by PERFORM (the key-repeat leak shows as ~7
# extra frame swaps on the parent build, 0 when owned).
perform-hold-test: sim
	@if [ ! -x apps/composer/build/sim/composer ]; then \
	    echo "perform-hold-test: the sim could not be built" >&2; exit 1; fi
	python3 tools/perform_hold_check.py

font-check: $(B)/font_check
	./$(B)/font_check sdk/assets/fonts/archivo28.eve

# The production table aliases head->value, big->knob and the two display
# fonts->bt_name.  Check that build too, so a missing handle is visible.
$(B)/font_check_bt: host/font_check.c ui/fonts_data.c
	@mkdir -p $(B)
	$(HOSTCC) $(HOST_CFLAGS) -DUI_BT_BOARD_FONTS=1 -I. $^ -o $@

font-check-bt: $(B)/font_check_bt
	./$(B)/font_check_bt sdk/assets/fonts/archivo28.eve

ui-fonts:
	python3 tools/mkfont.py

clean:
	rm -rf $(B)

.PHONY: all help test dead-ui golden invariants layering render wavs \
        bench-host play play-smoke tsan fuzz seq-demo fx-test fx-liquid-test \
        loopstat ui-fonts sim walk walk-matrix buttons-test project-test resume-test font-check \
        font-check-bt p2-demo p2-gain-test e6-2-demos e7-demos asm-test \
        ui-mode-test text-fit clean

# ----------------------------------------------------------------- asm-test ---
ARM_CC ?= $(ARM_CROSS)gcc
ARM_CFLAGS := -std=c11 -O2 -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
              -ffp-contract=off -Wdouble-promotion -fsingle-precision-constant \
              -Wall -Wextra -Werror -Wno-shadow -I. -Iengine -Ifx \
              -Iseq -Iseq/gen -Iseq/harmony \
              -Iseq/mod -Imodel -Irt \
              $(if $(filter 1,$(PLAY)),-DPLAY=1,)

$(B)/asm/test_asm_arm.elf: tests/asm/startup_m4f.s tests/asm/test_asm_arm.c tests/asm/renode_m4f.ld tests/asm/asm_runner.h tests/asm/asm_vectors.h tests/asm/perf_cases.h tests/asm/sub_cases.h tests/asm/fx_cases.h $(ENGINE_SRC) $(PERF_FX_SRC)
	@mkdir -p $(B)/asm $(B)/tmp
	TMPDIR=$(abspath $(B)/tmp) $(ARM_CC) $(ARM_CFLAGS) -nostartfiles -T tests/asm/renode_m4f.ld \
	    tests/asm/startup_m4f.s tests/asm/test_asm_arm.c $(ENGINE_SRC) $(PERF_FX_SRC) -lm -lc -lnosys -o $@

$(B)/asm/test_asm_host: tests/asm/test_asm_host.c tests/asm/asm_runner.h tests/asm/asm_vectors.h tests/asm/perf_cases.h tests/asm/sub_cases.h tests/asm/fx_cases.h $(ENGINE_SRC) $(PERF_FX_SRC)
	@mkdir -p $(B)/asm $(B)/tmp
	TMPDIR=$(abspath $(B)/tmp) $(HOSTCC) $(HOST_CFLAGS) -Wno-shadow \
	    $(if $(filter 1,$(PLAY)),-DPLAY=1,) tests/asm/test_asm_host.c $(ENGINE_SRC) $(PERF_FX_SRC) -lm -o $@

asm-test: $(B)/asm/test_asm_arm.elf $(B)/asm/test_asm_host
	python3 tests/asm/run_renode.py

# --------------------------------------------------------- QA & sanitizers ---
SAN_CFLAGS := -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
              -ffp-contract=off -Wdouble-promotion -fsingle-precision-constant \
              -Wall -Wextra -Werror -I. -Iengine -Ihost -Iseq -Iseq/gen \
              -Iseq/harmony -Imodel -Irt -Ifx

$(B)/test_qa_invariants: tests/test_qa_invariants.c $(ENGINE_SRC) $(SEQ_LIB) seq/out.c $(MODEL_SRC) $(PERF_FX_SRC) fx/fx_global.c fx/fx_params.c $(HDRS) $(FX_HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(SAN_CFLAGS) $(filter %.c,$^) -lm -o $@

$(B)/fuzz_dsp: tests/fuzz_dsp.c $(ENGINE_SRC) $(PERF_FX_SRC) fx/fx_global.c fx/fx_params.c $(HDRS) $(FX_HDRS)
	@mkdir -p $(B)
	$(HOSTCC) $(SAN_CFLAGS) $(filter %.c,$^) -lm -o $@

check-qa: $(B)/test_qa_invariants
	./$(B)/test_qa_invariants

fuzz-all: $(B)/fuzz_persist $(B)/fuzz_dsp
	./$(B)/fuzz_persist
	./$(B)/fuzz_dsp 500

check-san: $(B)/test_qa_invariants
	$(HOSTCC) $(SAN_CFLAGS) tests/seq/test_stepseq.c $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS) -lm -o $(B)/test_stepseq_san
	$(HOSTCC) $(SAN_CFLAGS) tests/model/test_session.c $(MODEL_SRC) $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS) -lm -o $(B)/test_session_san
	$(HOSTCC) $(SAN_CFLAGS) tests/model/test_project.c $(MODEL_SRC) $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS) -lm -o $(B)/test_project_san
	$(HOSTCC) $(SAN_CFLAGS) tests/model/test_sample_edit.c $(MODEL_SRC) $(SEQ_LIB) seq/out.c $(ENGINE_SRC) $(HDRS) -lm -o $(B)/test_sample_edit_san
	$(HOSTCC) $(SAN_CFLAGS) tests/test_mod.c seq/mod/mod.c seq/rng.c rt/fastmath.c $(ENGINE_SRC) $(HDRS) seq/mod/mod.h -lm -o $(B)/test_mod_san
	$(HOSTCC) $(SAN_CFLAGS) tests/rt/test_rt.c rt/cmd.c rt/telemetry.c model/param.c $(SEQ_LIB) $(ENGINE_SRC) $(HDRS) -pthread -lm -o $(B)/test_rt_san
	$(HOSTCC) $(SAN_CFLAGS) tests/fx/test_fx_inserts.c $(FX_SRC) engine/dsp_lut.c engine/sine_table.c $(FX_HDRS) $(HDRS) -lm -o $(B)/test_fx_inserts_san
	./$(B)/test_stepseq_san
	./$(B)/test_session_san
	./$(B)/test_project_san
	./$(B)/test_sample_edit_san
	./$(B)/test_mod_san
	./$(B)/test_rt_san
	ASAN_OPTIONS=detect_leaks=0 ./$(B)/test_fx_inserts_san
	./$(B)/test_qa_invariants

lint:
	cppcheck --enable=warning,performance,portability --suppress=missingIncludeSystem --inline-suppr --quiet -I. -Iengine -Iseq -Ifx -Imodel -Irt engine/ seq/ fx/ model/ rt/

check-budget:
	python3 tools/check_budget.py apps/composer/build/composer.elf

.PHONY: check-qa fuzz-all check-san lint check-budget

