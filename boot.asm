; boot.asm - the very first code that runs when your OS starts.
; It talks to the bootloader (QEMU or GRUB) using the "Multiboot" rules,
; sets up a small stack (scratch memory C needs), then jumps into C.

; --- Multiboot header: a little "ID card" the bootloader looks for ---
MBALIGN  equ 1 << 0              ; ask the loader to align things nicely
MEMINFO  equ 1 << 1              ; ask the loader for a memory map
FLAGS    equ MBALIGN | MEMINFO
MAGIC    equ 0x1BADB002          ; magic number that says "I am a Multiboot kernel"
CHECKSUM equ -(MAGIC + FLAGS)    ; MAGIC + FLAGS + CHECKSUM must add up to zero

section .multiboot
align 4
    dd MAGIC
    dd FLAGS
    dd CHECKSUM

; --- Stack: 16 KB of empty memory for C to use for variables and function calls ---
section .bss
align 16
stack_bottom:
    resb 16384
stack_top:                       ; the stack grows DOWN, so we start at the top

; --- Code ---
section .text
global _start                    ; the linker needs to know where we begin
extern kernel_main               ; this function lives in kernel.c

_start:
    ; Preserve Multiboot's boot magic (EAX) and info pointer (EBX).
    ; Pass them to kernel_main(uint32_t magic, uint32_t info) using cdecl.
    mov esi, eax
    mov edi, ebx
    mov esp, stack_top
    push edi
    push esi
    call kernel_main             ; hand control over to C!

.hang:                           ; if kernel_main ever returns, freeze forever
    cli                          ; turn off interrupts
    hlt                          ; stop the CPU until something wakes it
    jmp .hang

; Tells the linker this program does not need an executable stack (silences a warning).
section .note.GNU-stack noalloc noexec nowrite progbits
