/* linker.ld - tells the linker how to arrange your OS in memory. */

ENTRY(_start)                    /* start running at the _start label in boot.asm */

SECTIONS
{
    . = 1M;                      /* place the kernel at 1 megabyte in memory */

    .text : {
        *(.multiboot)            /* the Multiboot header MUST come first */
        *(.text)                 /* then all the program code */
    }

    .rodata : { *(.rodata*) }    /* read-only data, like text strings */
    .data   : { *(.data) }       /* normal variables that start with a value */
    .bss    : {                  /* variables that start as zero */
        *(COMMON)
        *(.bss)
    }
}
