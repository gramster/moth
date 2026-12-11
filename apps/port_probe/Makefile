# SPDX-License-Identifier: MIT
# M7-only boot and portable-sequencer probe. Does not run the composer app.
.DEFAULT_GOAL := all
ROOT := ../..
SDK := $(ROOT)/sdk
include $(SDK)/libplay/boards/imx/app_sources.mk
-include $(ROOT)/config.mk
CROSS ?= arm-none-eabi-
CC := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
CFLAGS := $(LP_IMX_CPUFLAGS) \
          -Os -ffreestanding -fno-builtin -ffunction-sections -fdata-sections \
          -Wall -Wextra -Werror -I$(SDK)/libplay/include \
          -I$(ROOT)/seq/harmony
SOURCES := $(SDK)/libplay/boards/imx/startup.S main.c \
           $(SDK)/libplay/src/hal_board.c $(ROOT)/seq/harmony/scales.c
LINKER := $(SDK)/libplay/boards/imx/probe.ld

build/probe-rt.elf: $(SOURCES) $(LINKER)
	@mkdir -p build
	$(CC) $(CFLAGS) $(LP_IMX_RT_CFLAGS) -nostdlib \
		-Wl,--gc-sections,--defsym=APP_ORIGIN=$(LP_IMX_RT_APP_ORIGIN) \
		-T $(LINKER) $(SOURCES) -lgcc -o $@
build/probe-plus.elf: $(SOURCES) $(LINKER)
	@mkdir -p build
	$(CC) $(CFLAGS) $(LP_IMX_PLUS_CFLAGS) -nostdlib \
		-Wl,--gc-sections,--defsym=APP_ORIGIN=$(LP_IMX_PLUS_APP_ORIGIN) \
		-T $(LINKER) $(SOURCES) -lgcc -o $@
build/probe-%.bin: build/probe-%.elf
	$(OBJCOPY) -j .isr_vector -j .text -O binary --gap-fill 0xFF $< $@
all: build/probe-rt.bin build/probe-plus.bin
.PHONY: all

PLAYEMU_QEMU ?= $(ROOT)/../playemu/.qemu-src/build/qemu-system-arm
check: all
	@test -x $(PLAYEMU_QEMU) || { echo "Set PLAYEMU_QEMU to a built PlayEmu QEMU" >&2; exit 2; }
	python3 $(SDK)/tools/check_board_probes.py --qemu $(PLAYEMU_QEMU) \
		--images build --extra 62
.PHONY: check

# Candidate full Moth pool layout and production-style M7 startup.
IMX_APP_LINKER := $(ROOT)/apps/composer/app_imx.ld
MEMORY_SOURCES := $(SDK)/libplay/boards/imx/startup_app.S memory.c \
                  $(SDK)/libplay/boards/imx/hal_clock_imx.c \
                  $(SDK)/libplay/boards/imx/hal_semc_imx.c
build/memory/probe-rt.elf: $(MEMORY_SOURCES) $(IMX_APP_LINKER)
	@mkdir -p build/memory
	$(CC) $(CFLAGS) $(LP_IMX_RT_CFLAGS) -DMEMORY_PROBE_EMULATOR -nostdlib \
		-Wl,--gc-sections,--defsym=APP_ORIGIN=$(LP_IMX_RT_APP_ORIGIN),--defsym=APP_FLASH_LENGTH=$(LP_IMX_RT_FLASH_LENGTH) \
		-L $(SDK)/libplay/boards/imx -T $(IMX_APP_LINKER) $(MEMORY_SOURCES) -lgcc -o $@
build/memory/probe-plus.elf: $(MEMORY_SOURCES) $(IMX_APP_LINKER)
	@mkdir -p build/memory
	$(CC) $(CFLAGS) $(LP_IMX_PLUS_CFLAGS) -DMEMORY_PROBE_EMULATOR -nostdlib \
		-Wl,--gc-sections,--defsym=APP_ORIGIN=$(LP_IMX_PLUS_APP_ORIGIN),--defsym=APP_FLASH_LENGTH=$(LP_IMX_PLUS_FLASH_LENGTH) \
		-L $(SDK)/libplay/boards/imx -T $(IMX_APP_LINKER) $(MEMORY_SOURCES) -lgcc -o $@
build/memory/probe-%.bin: build/memory/probe-%.elf
	$(OBJCOPY) -j .isr_vector -j .text -j .ramfunc -j .ramfunc_hi \
		-j .data -O binary --gap-fill 0xFF $< $@
memory-probes: build/memory/probe-rt.bin build/memory/probe-plus.bin
.PHONY: memory-probes
memory-check: memory-probes
	@test -x $(PLAYEMU_QEMU) || { echo "Set PLAYEMU_QEMU to a built PlayEmu QEMU" >&2; exit 2; }
	PLAY_SEMC_STRICT=1 python3 $(SDK)/tools/check_board_probes.py --qemu $(PLAYEMU_QEMU) \
		--images build/memory --extra 255
	$(MAKE) memory-failure-check
.PHONY: memory-check

build/memory-fail/probe-rt.elf: $(MEMORY_SOURCES) $(IMX_APP_LINKER)
	@mkdir -p build/memory-fail
	$(CC) $(CFLAGS) $(LP_IMX_RT_CFLAGS) -DMEMORY_INIT_FAIL -nostdlib \
		-Wl,--gc-sections,--defsym=APP_ORIGIN=$(LP_IMX_RT_APP_ORIGIN),--defsym=APP_FLASH_LENGTH=$(LP_IMX_RT_FLASH_LENGTH) \
		-L $(SDK)/libplay/boards/imx -T $(IMX_APP_LINKER) $(MEMORY_SOURCES) -lgcc -o $@
build/memory-fail/probe-rt.bin: build/memory-fail/probe-rt.elf
	$(OBJCOPY) -j .isr_vector -j .text -j .ramfunc -j .ramfunc_hi \
		-j .data -O binary --gap-fill 0xFF $< $@
memory-failure-check: build/memory-fail/probe-rt.bin
	python3 check_memory_init_failure.py --qemu $(PLAYEMU_QEMU) \
		--image build/memory-fail/probe-rt.bin
.PHONY: memory-failure-check
