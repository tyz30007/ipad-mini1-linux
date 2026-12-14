# Cross toolchain: arm-linux-gnueabihf- if installed, else arm-none-eabi- (the
# loader is freestanding, so either works). Override with CROSS_COMPILE=... or CC=...
CROSS_COMPILE ?= $(if $(shell command -v arm-linux-gnueabihf-gcc 2>/dev/null),arm-linux-gnueabihf-,arm-none-eabi-)
CC      := $(CROSS_COMPILE)gcc
OBJCOPY := $(CROSS_COMPILE)objcopy
SIZE    := $(CROSS_COMPILE)size
READELF := $(CROSS_COMPILE)readelf

# -mno-unaligned-access is REQUIRED: iBEC hands over with alignment checking on
# (SCTLR.A), so one unaligned word load (GCC emits them for armv7-a, e.g. to
# copy an odd-addressed string literal into a char array) data-aborts stage1
# and the screen freezes. The host simulator (x86) cannot catch this.
CFLAGS  := -march=armv7-a -marm -mno-unaligned-access -msoft-float -mfloat-abi=soft -Os -ffreestanding \
           -nostdlib -fno-builtin -fno-stack-protector -Wall -Wextra -Werror -I.
LDFLAGS := -T stage1.ld -nostdlib -Wl,--build-id=none

OBJS    := start.o stage1.o ppn_ro.o sha256.o

all: p105-stage1.bin

# Rebuild everything when a header changes (no per-file dependency tracking).
$(OBJS): $(wildcard *.h) Makefile

%.o: %.S
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@
	@if $(READELF) -A $@ | grep -q 'Tag_CPU_unaligned_access: v6'; then \
		echo "ERROR: $@ allows unaligned accesses (needs -mno-unaligned-access)"; rm -f $@; exit 1; fi

p105-stage1.elf: $(OBJS) stage1.ld
	$(CC) $(CFLAGS) $(OBJS) $(LDFLAGS) -lgcc -o $@

p105-stage1.bin: p105-stage1.elf
	$(OBJCOPY) -O binary $< $@
	$(SIZE) $<
	ls -l $@

clean:
	rm -f $(OBJS) p105-stage1.elf p105-stage1.bin
