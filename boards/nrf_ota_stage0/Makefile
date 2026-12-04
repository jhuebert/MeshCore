# Stage0 build. Outputs a 4 KB binary at the SoftDevice end. Bench validation
# is pending, so this Makefile is the only thing that produces the seed.
#
# Usage:
#   make SD=v6 TRACK=dual
#   make SD=v7 TRACK=qspi QSPI_SCK=21 QSPI_CS=22 QSPI_IO0=23 QSPI_IO1=24
#   Optionally add QSPI_IO2 and QSPI_IO3 for the flash WP and HOLD pins.
#
# Inputs: CC arm-none-eabi-gcc from the PlatformIO toolchain, linker scripts
# in boards/ at the repo root, queue pins via -D for QSPI tracks.

TOOLCHAIN ?= $(HOME)/.platformio/packages/toolchain-gccarmnoneeabi/bin
CC = $(TOOLCHAIN)/arm-none-eabi-gcc
OBJCOPY = $(TOOLCHAIN)/arm-none-eabi-objcopy
SIZE = $(TOOLCHAIN)/arm-none-eabi-size

SD ?= v6
TRACK ?= dual
QSPI_SCK ?= 21
QSPI_CS ?= 22
QSPI_IO0 ?= 23
QSPI_IO1 ?= 24
QSPI_IO2 ?=
QSPI_IO3 ?=

LD = boards/nrf52840_stage0_$(SD).ld
ROOT = ../..
OUT = stage0_$(SD)_$(TRACK).bin

CFLAGS = -mcpu=cortex-m4 -mthumb -nostdlib -fno-exceptions -fno-rtti -Os -ffunction-sections -fdata-sections
DEFS =
ifeq ($(TRACK),qspi)
DEFS += -DSTAGE0_QSPI=1 -DPIN_QSPI_SCK=$(QSPI_SCK) -DPIN_QSPI_CS=$(QSPI_CS) -DPIN_QSPI_IO0=$(QSPI_IO0) -DPIN_QSPI_IO1=$(QSPI_IO1)
ifneq ($(QSPI_IO2),)
DEFS += -DPIN_QSPI_IO2=$(QSPI_IO2)
endif
ifneq ($(QSPI_IO3),)
DEFS += -DPIN_QSPI_IO3=$(QSPI_IO3)
endif
endif

all: $(OUT)

stage0.o: stage0.cpp $(ROOT)/examples/simple_repeater/NrfOtaLayout.h
	$(CC) $(CFLAGS) $(DEFS) -c stage0.cpp -o stage0.o

$(OUT): stage0.o $(ROOT)/$(LD)
	$(CC) $(CFLAGS) $(DEFS) stage0.o -T $(ROOT)/$(LD) -o stage0.elf -Wl,--gc-sections -lgcc
	$(OBJCOPY) -O binary stage0.elf $(OUT)
	$(SIZE) stage0.elf
	@echo "Stage0 size:"
	@wc -c $(OUT)

clean:
	rm -f stage0.o stage0.elf stage0_*.bin

.PHONY: all clean
