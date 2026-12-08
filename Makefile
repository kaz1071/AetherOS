# Makefile - a recipe book so you can type "make" instead of long commands.
# NOTE: lines under a target must start with a TAB, not spaces.

CFLAGS = -m32 -ffreestanding -fno-pic -fno-stack-protector -fno-asynchronous-unwind-tables -O2 -Wall -Wextra -c
QEMU_RAM ?= 256M

all: aetheros.elf

# Step 1: turn the Assembly file into an object file
boot.o: boot.asm
	nasm -f elf32 boot.asm -o boot.o

# Step 2: turn the C file into an object file
kernel.o: kernel.c
	gcc $(CFLAGS) kernel.c -o kernel.o

# Step 3: glue both together into the final kernel file
aetheros.elf: boot.o kernel.o linker.ld
	ld -m elf_i386 --no-warn-rwx-segments -z noexecstack -T linker.ld -o aetheros.elf boot.o kernel.o

# "make run" builds, then starts QEMU
run: aetheros.elf
	qemu-system-i386 -m $(QEMU_RAM) -kernel aetheros.elf

# "make clean" deletes the files the build made
clean:
	rm -f boot.o kernel.o aetheros.elf
