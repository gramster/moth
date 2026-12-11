# SPDX-License-Identifier: MIT
# M7-only boot and portable-sequencer probe. Does not run the composer app.
.DEFAULT_GOAL := all
ROOT := ../..
SDK := $(ROOT)/sdk
CROSS ?= arm-none-eabi-
CC := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
CFLAGS := -mcpu=cortex-m7 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard \
          -Os -ffreestanding -fno-builtin -ffunction-sections -fdata-sections \
          -Wall -Wextra -Werror -I$(SDK)/libplay/include \
          -I$(ROOT)/seq/harmony
SOURCES := $(SDK)/libplay/boards/imx/startup.S main.c \
           $(SDK)/libplay/src/hal_board.c $(ROOT)/seq/harmony/scales.c
LINKER := $(SDK)/libplay/boards/imx/probe.ld

build/probe-rt.elf: $(SOURCES) $(LINKER)
	@mkdir -p build
	$(CC) $(CFLAGS) -DLIBPLAY_BOARD_RT -nostdlib \
		-Wl,--gc-sections,--defsym=APP_ORIGIN=0x60020000 \
		-T $(LINKER) $(SOURCES) -lgcc -o $@
build/probe-plus.elf: $(SOURCES) $(LINKER)
	@mkdir -p build
	$(CC) $(CFLAGS) -DLIBPLAY_BOARD_PLUS -nostdlib \
		-Wl,--gc-sections,--defsym=APP_ORIGIN=0x60030000 \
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
