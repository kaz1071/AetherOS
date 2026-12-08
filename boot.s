; boot.s - NASM syntax, Multiboot v1 entry point.
; GRUB reads the video request in the Multiboot header and supplies a VBE
; linear framebuffer. The kernel receives the Multiboot magic and info pointer.

MBALIGN  equ 1 << 0
MEMINFO  equ 1 << 1
VIDINFO  equ 1 << 2
FLAGS    equ MBALIGN | MEMINFO | VIDINFO
MAGIC    equ 0x1BADB002
CHECKSUM equ -(MAGIC + FLAGS)

section .multiboot
align 4
    dd MAGIC
    dd FLAGS
    dd CHECKSUM
    ; Multiboot video mode request: linear graphics, 1024x768, 32 bpp.
    dd 0
    dd 1024
    dd 768
    dd 32

section .bss
align 16
stack_bottom:
    resb 16384
stack_top:

section .text
global _start
extern kernel_main

_start:
    cli
    ; Preserve Multiboot registers while setting up the kernel stack.
    mov esi, eax
    mov edi, ebx
    mov esp, stack_top

    ; cdecl: push arguments right-to-left.
    push edi                    ; Multiboot information pointer
    push esi                    ; Multiboot bootloader magic
    call kernel_main

.hang:
    cli
    hlt
    jmp .hang

section .note.GNU-stack noalloc noexec nowrite progbits
