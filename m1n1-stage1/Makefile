CC      := arm-linux-gnueabihf-gcc
OBJCOPY := arm-linux-gnueabihf-objcopy
SIZE    := arm-linux-gnueabihf-size

CFLAGS  := -march=armv7-a -marm -msoft-float -mfloat-abi=soft -Os -ffreestanding -nostdlib -fno-builtin \
           -fno-stack-protector -Wall -Wextra -Werror \
           -I. -I/cascadia/pongo
LDFLAGS := -T stage1.ld -nostdlib -Wl,--build-id=none

OBJS    := start.o stage1.o ppn_ro.o sha256.o

all: p105-stage1.bin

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
