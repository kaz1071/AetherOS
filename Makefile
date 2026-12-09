# Build AetherOS as a GRUB-bootable ISO with a Multiboot VBE framebuffer.

NASM          ?= nasm
CC            ?= gcc
LD            ?= ld
QEMU          ?= qemu-system-i386
GRUB_MKRESCUE ?= grub-mkrescue
QEMU_RAM      ?= 256M

CFLAGS = -m32 -std=gnu11 -ffreestanding -fno-pic -fno-pie \
         -fno-stack-protector -fno-asynchronous-unwind-tables \
         -fno-builtin -O2 -Wall -Wextra -c

ISO_ROOT = iso

.PHONY: all iso run clean wallpaper
all: aetheros.iso

boot.o: boot.s
	$(NASM) -f elf32 boot.s -o boot.o

wallpaper_image.h: tools/png_to_header.py $(wildcard wallpaper.png)
	python3 tools/png_to_header.py wallpaper.png wallpaper_image.h

wallpaper: wallpaper_image.h

kernel.o: kernel.c cursor.h wallpaper_image.h
	$(CC) $(CFLAGS) kernel.c -o kernel.o

aetheros.elf: boot.o kernel.o linker.ld
	$(LD) -m elf_i386 --no-warn-rwx-segments -z noexecstack \
		-T linker.ld -o aetheros.elf boot.o kernel.o

iso: aetheros.iso

aetheros.iso: aetheros.elf grub/grub.cfg
	mkdir -p $(ISO_ROOT)/boot/grub
	cp aetheros.elf $(ISO_ROOT)/boot/aetheros.elf
	cp grub/grub.cfg $(ISO_ROOT)/boot/grub/grub.cfg
	$(GRUB_MKRESCUE) -o aetheros.iso $(ISO_ROOT)

run: aetheros.iso
	$(QEMU) -display gtk,grab-on-hover=on,show-cursor=off -boot order=d -m $(QEMU_RAM) -vga std -serial stdio -monitor none -cdrom aetheros.iso

clean:
	rm -f boot.o kernel.o aetheros.elf aetheros.iso wallpaper_image.h
	rm -rf $(ISO_ROOT)
