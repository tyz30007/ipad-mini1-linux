# Cross toolchain: arm-linux-gnueabihf- if installed, else arm-none-eabi- (the
# loader is freestanding, so either works). Override with CROSS_COMPILE=... or CC=...
CROSS_COMPILE ?= $(if $(shell command -v arm-linux-gnueabihf-gcc 2>/dev/null),arm-linux-gnueabihf-,arm-none-eabi-)
CC      := $(CROSS_COMPILE)gcc
OBJCOPY := $(CROSS_COMPILE)objcopy
SIZE    := $(CROSS_COMPILE)size

CFLAGS  := -march=armv7-a -marm -msoft-float -mfloat-abi=soft -Os -ffreestanding -nostdlib -fno-builtin \
           -fno-stack-protector -Wall -Wextra -Werror -I.
LDFLAGS := -T stage1.ld -nostdlib -Wl,--build-id=none

OBJS    := start.o stage1.o ppn_ro.o sha256.o

all: p105-stage1.bin

# Rebuild everything when a header changes (no per-file dependency tracking).
$(OBJS): $(wildcard *.h) Makefile

%.o: %.S
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

p105-stage1.elf: $(OBJS) stage1.ld
	$(CC) $(CFLAGS) $(OBJS) $(LDFLAGS) -lgcc -o $@

p105-stage1.bin: p105-stage1.elf
	$(OBJCOPY) -O binary $< $@
	$(SIZE) $<
	ls -l $@

clean:
	rm -f $(OBJS) p105-stage1.elf p105-stage1.bin
