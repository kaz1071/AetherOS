/*
 * kernel.c - AetherOS: a tiny neon-colored OS with a keyboard shell.
 * No libraries are available here (there is no OS under us yet!),
 * so we write everything ourselves.
 */

#include <stdint.h>   /* gives us uint8_t, uint16_t, etc. (works without an OS) */

/* ------------------------------------------------------------------ */
/* 1. Talking to hardware ports                                        */
/* ------------------------------------------------------------------ */

/* Send one byte to a hardware port (like writing a note to a device). */
static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

/* Read one byte from a hardware port. */
static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

/* ------------------------------------------------------------------ */
/* 2. The screen (VGA text mode)                                       */
/* ------------------------------------------------------------------ */

#define VGA_MEMORY ((volatile uint16_t *)0xB8000)  /* screen lives here in memory */
#define WIDTH  80
#define HEIGHT 25

/* The 16 color numbers the screen understands. */
enum {
    BLACK = 0, BLUE = 1, GREEN = 2, CYAN = 3, RED = 4, MAGENTA = 5,
    BROWN = 6, LIGHT_GREY = 7, DARK_GREY = 8, LIGHT_BLUE = 9,
    LIGHT_GREEN = 10, LIGHT_CYAN = 11, LIGHT_RED = 12,
    LIGHT_MAGENTA = 13, YELLOW = 14, WHITE = 15
};

static int cursor_x = 0;   /* which column we are writing to */
static int cursor_y = 0;   /* which row we are writing to */
static uint8_t color = (BLACK << 4) | LIGHT_CYAN;  /* background<<4 | text color */

/* Change the real color of a color number, so we get TRUE neon colors.
 * red, green, blue go from 0 (none) to 63 (full). */
static void set_palette(int color_number, uint8_t r, uint8_t g, uint8_t b)
{
    /* On VGA, colors 0-7 use slots 0-7, and colors 8-15 use slots 56-63. */
    uint8_t slot = (color_number < 8) ? color_number : (56 + color_number - 8);
    outb(0x3C8, slot);   /* choose which slot to edit */
    outb(0x3C9, r);      /* then send red, green, blue */
    outb(0x3C9, g);
    outb(0x3C9, b);
}

/* Give the OS its neon look. */
static void setup_neon_palette(void)
{
    set_palette(BLACK,         3,  0,  8);   /* deep dark purple background */
    set_palette(LIGHT_CYAN,    0, 63, 63);   /* neon cyan */
    set_palette(LIGHT_MAGENTA, 63, 0, 50);   /* hot pink */
    set_palette(LIGHT_GREEN,  14, 63,  0);   /* neon green */
    set_palette(YELLOW,       63, 58,  0);   /* neon yellow */
    set_palette(LIGHT_BLUE,   10, 25, 63);   /* electric blue */
    set_palette(DARK_GREY,    25, 20, 35);   /* soft purple-grey */
}

/* Move the blinking cursor to match cursor_x and cursor_y. */
static void update_cursor(void)
{
    uint16_t pos = cursor_y * WIDTH + cursor_x;
    outb(0x3D4, 0x0F);
    outb(0x3D5, (uint8_t)(pos & 0xFF));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (uint8_t)((pos >> 8) & 0xFF));
}

/* Put one character + color into one spot on the screen.
 * Each screen cell is 16 bits: low 8 = the letter, high 8 = the color. */
static void put_at(char c, uint8_t col, int x, int y)
{
    VGA_MEMORY[y * WIDTH + x] = (uint16_t)c | ((uint16_t)col << 8);
}

/* Erase the whole screen and put the cursor at the top-left. */
static void clear_screen(void)
{
    for (int y = 0; y < HEIGHT; y++)
        for (int x = 0; x < WIDTH; x++)
            put_at(' ', color, x, y);
    cursor_x = 0;
    cursor_y = 0;
    update_cursor();
}

/* Move everything up one row to make room at the bottom. */
static void scroll(void)
{
    for (int y = 1; y < HEIGHT; y++)
        for (int x = 0; x < WIDTH; x++)
            VGA_MEMORY[(y - 1) * WIDTH + x] = VGA_MEMORY[y * WIDTH + x];
    for (int x = 0; x < WIDTH; x++)
        put_at(' ', color, x, HEIGHT - 1);
    cursor_y = HEIGHT - 1;
}

/* Print one character, handling new lines and backspace. */
static void putchar(char c)
{
    if (c == '\n') {
        cursor_x = 0;
        cursor_y++;
    } else if (c == '\b') {
        if (cursor_x > 0) {
            cursor_x--;
            put_at(' ', color, cursor_x, cursor_y);
        }
    } else {
        put_at(c, color, cursor_x, cursor_y);
        cursor_x++;
    }
    if (cursor_x >= WIDTH) {      /* ran off the right edge: wrap to next line */
        cursor_x = 0;
        cursor_y++;
    }
    if (cursor_y >= HEIGHT)       /* ran off the bottom: scroll */
        scroll();
    update_cursor();
}

/* Print a whole string (text ending in a 0 byte). */
static void print(const char *s)
{
    while (*s) {
        putchar(*s);
        s++;
    }
}

/* Print a string in a specific text color, then switch back. */
static void print_color(const char *s, uint8_t text_color)
{
    uint8_t old = color;
    color = (color & 0xF0) | text_color;   /* keep background, change text */
    print(s);
    color = old;
}

/* ------------------------------------------------------------------ */
/* 3. Small string helpers (we have no standard library!)              */
/* ------------------------------------------------------------------ */

/* Returns 1 if the two strings are exactly the same, otherwise 0. */
static int str_equal(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

/* Returns 1 if "text" begins with "start", otherwise 0. */
static int str_starts_with(const char *text, const char *start)
{
    while (*start) {
        if (*text != *start) return 0;
        text++;
        start++;
    }
    return 1;
}


/* CPU and bootloader information */
#define MULTIBOOT_BOOTLOADER_MAGIC 0x2BADB002u
static uint32_t boot_mem_lower_kb = 0;
static uint32_t boot_mem_upper_kb = 0;
static uint8_t accent_colors[4] = { LIGHT_CYAN, LIGHT_MAGENTA, LIGHT_GREEN, YELLOW };
static int accent_index = 0;
static void cpuid(uint32_t leaf,uint32_t subleaf,uint32_t *a,uint32_t *b,uint32_t *c,uint32_t *d)
{
    __asm__ volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(subleaf));
}
static void print_number(uint32_t value)
{
    char digits[10]; int count=0;
    if (!value) { putchar('0'); return; }
    while (value && count<10) { digits[count++]=(char)('0'+value%10); value/=10; }
    while (count) putchar(digits[--count]);
}
static void print_cpu_info(void)
{
    uint32_t a,b,c,d; char vendor[13];
    cpuid(0,0,&a,&b,&c,&d);
    vendor[0]=(char)(b); vendor[1]=(char)(b>>8); vendor[2]=(char)(b>>16); vendor[3]=(char)(b>>24);
    vendor[4]=(char)(d); vendor[5]=(char)(d>>8); vendor[6]=(char)(d>>16); vendor[7]=(char)(d>>24);
    vendor[8]=(char)(c); vendor[9]=(char)(c>>8); vendor[10]=(char)(c>>16); vendor[11]=(char)(c>>24);
    vendor[12]=0;
    print(vendor);
    if (a>=1) {
        cpuid(1,0,&a,&b,&c,&d);
        print(" (family "); print_number(((a>>8)&0xF)+((a>>20)&0xFF));
        print(", model "); print_number(((a>>4)&0xF)|(((a>>16)&0xF)<<4)); print(")");
    }
}
static void show_sysinfo(void)
{
    /* The AETHER pyramid mark, matching the supplied reference. */
    print_color("          /\\\\n",LIGHT_CYAN);
    print_color("         /  \\\\\n",LIGHT_CYAN);
    print_color("        / /\\ \\\\\n",LIGHT_CYAN);
    print_color("       / /  \\ \\\\\n",LIGHT_MAGENTA);
    print_color("      /_/____\\_\\\\n",LIGHT_MAGENTA);
    print_color("     A E T H E R\n\n",LIGHT_GREEN);
    print_color("  OS:      ",LIGHT_MAGENTA); print("AetherOS 0.2\n");
    print_color("  CPU:     ",LIGHT_MAGENTA); print_cpu_info(); print("\n");
    print_color("  RAM:     ",LIGHT_MAGENTA);
    if (boot_mem_upper_kb || boot_mem_lower_kb) {
        print_number((boot_mem_lower_kb+1024u+boot_mem_upper_kb)/1024);
        print(" MB (Multiboot-reported)\n");
    } else print("Unavailable (no Multiboot memory data)\n");
    print_color("  Shell:   ",LIGHT_MAGENTA); print("Aether command shell\n");
    print_color("  Build:   ",LIGHT_MAGENTA); print("32-bit x86 freestanding kernel\n");
}
static void apply_theme(const char *name)
{
    if (str_equal(name,"matrix")) {
        set_palette(BLACK,0,0,0); set_palette(LIGHT_GREEN,20,63,20);
        set_palette(LIGHT_CYAN,0,35,12); set_palette(LIGHT_MAGENTA,0,45,15);
        accent_index=2; color=(BLACK<<4)|LIGHT_GREEN;
    } else if (str_equal(name,"dr460n")) {
        set_palette(BLACK,5,0,14); set_palette(LIGHT_CYAN,0,55,63);
        set_palette(LIGHT_MAGENTA,63,0,55); set_palette(LIGHT_GREEN,35,0,55);
        accent_index=0; color=(BLACK<<4)|LIGHT_CYAN;
    } else {
        set_palette(BLACK,2,0,10); set_palette(LIGHT_CYAN,0,63,63);
        set_palette(LIGHT_MAGENTA,63,0,50); set_palette(LIGHT_GREEN,14,63,0);
        accent_index=0; color=(BLACK<<4)|LIGHT_CYAN;
    }
}

/* ------------------------------------------------------------------ */
/* 4. The keyboard                                                     */
/* ------------------------------------------------------------------ */

/* Maps a key's "scancode" number to the letter it types. */
static const char scancode_normal[58] = {
    0, 27, '1','2','3','4','5','6','7','8','9','0','-','=', '\b',
    '\t', 'q','w','e','r','t','y','u','i','o','p','[',']', '\n',
    0, 'a','s','d','f','g','h','j','k','l',';','\'','`',
    0, '\\','z','x','c','v','b','n','m',',','.','/', 0,
    '*', 0, ' '
};

/* Same thing, but when Shift is held down. */
static const char scancode_shift[58] = {
    0, 27, '!','@','#','$','%','^','&','*','(',')','_','+', '\b',
    '\t', 'Q','W','E','R','T','Y','U','I','O','P','{','}', '\n',
    0, 'A','S','D','F','G','H','J','K','L',':','"','~',
    0, '|','Z','X','C','V','B','N','M','<','>','?', 0,
    '*', 0, ' '
};

static int shift_held = 0;

/* Wait until a key is typed, then return the character (0 if not a letter key). */
static char read_key(void)
{
    while (1) {
        /* Bit 0 of port 0x64 is 1 when a key is waiting for us. */
        if (!(inb(0x64) & 1))
            continue;

        uint8_t code = inb(0x60);          /* read the scancode */

        if (code == 0x2A || code == 0x36) { shift_held = 1; continue; } /* Shift down */
        if (code == 0xAA || code == 0xB6) { shift_held = 0; continue; } /* Shift up */
        if (code & 0x80) continue;         /* a key was RELEASED: ignore it */

        if (code < 58) {
            char c = shift_held ? scancode_shift[code] : scancode_normal[code];
            if (c) return c;
        }
    }
}

/* ------------------------------------------------------------------ */
/* 5. The shell (where you type commands)                              */
/* ------------------------------------------------------------------ */

static void show_banner(void)
{
    print_color("    _           _    _                   ___   ____  \n", LIGHT_MAGENTA);
    print_color("   / \\     ___ | |_ | |__    ___  _ __  / _ \\ / ___| \n", LIGHT_MAGENTA);
    print_color("  / _ \\   / _ \\| __|| '_ \\  / _ \\| '__|| | | |\\___ \\ \n", LIGHT_CYAN);
    print_color(" / ___ \\ |  __/| |_ | | | ||  __/| |   | |_| | ___) |\n", LIGHT_CYAN);
    print_color("/_/   \\_\\ \\___| \\__||_| |_| \\___||_|    \\___/ |____/ \n", LIGHT_GREEN);
    print("\n");
    print_color(" Welcome to AetherOS! Type ", LIGHT_GREY);
    print_color("help", YELLOW);
    print_color(" to see what I can do.\n\n", LIGHT_GREY);
}

static void run_command(const char *cmd)
{
    if (cmd[0] == 0) {
        return;                              /* empty line: do nothing */
    } else if (str_equal(cmd, "help")) {
        print_color("Commands:\n", YELLOW);
        print("  help     - show this list\n");
        print("  clear    - clean the screen\n");
        print("  about    - about AetherOS\n");
        print("  color    - cycle the current theme accent\n");
        print("  sysinfo  - show the AetherOS system dashboard\n");
        print("  fetch    - alias for sysinfo\n");
        print("  theme    - theme cyber|matrix|dr460n\n");
        print("  echo hi  - print whatever you type after echo\n");
        print("  reboot   - restart the computer\n");
    } else if (str_equal(cmd, "clear")) {
        clear_screen();
    } else if (str_equal(cmd, "about")) {
        print_color("AetherOS 0.2", LIGHT_MAGENTA);
        print(" - built from scratch in C and Assembly.\n");
    } else if (str_equal(cmd, "sysinfo") || str_equal(cmd, "fetch")) {
        show_sysinfo();
    } else if (str_equal(cmd, "theme")) {
        print("Usage: theme cyber | theme matrix | theme dr460n\n");
    } else if (str_starts_with(cmd, "theme ")) {
        const char *name = cmd + 6;
        if (str_equal(name, "cyber") || str_equal(name, "matrix") || str_equal(name, "dr460n")) {
            apply_theme(name);
            print_color("Theme switched successfully.\n", LIGHT_MAGENTA);
        } else print_color("Unknown theme. Choose cyber, matrix, or dr460n.\n", LIGHT_RED);
    } else if (str_equal(cmd, "color")) {
        accent_index = (accent_index + 1) % 4;
        color = (BLACK << 4) | accent_colors[accent_index];
        print("Color changed!\n");
    } else if (str_starts_with(cmd, "echo ")) {
        print(cmd + 5);                      /* skip the 5 characters "echo " */
        print("\n");
    } else if (str_equal(cmd, "reboot")) {
        outb(0x64, 0xFE);                    /* tell the keyboard chip to reset the CPU */
    } else {
        print_color("Unknown command: ", LIGHT_RED);
        print(cmd);
        print("\n");
    }
}

/* ------------------------------------------------------------------ */
/* 6. The main function - boot.asm jumps here                          */
/* ------------------------------------------------------------------ */

void kernel_main(uint32_t multiboot_magic, uint32_t multiboot_info_addr)
{
    char line[80];       /* holds what you are currently typing */
    int length = 0;

    setup_neon_palette();
    /* Multiboot info: flags at +0, mem_lower at +4, mem_upper at +8. */
    if (multiboot_magic == MULTIBOOT_BOOTLOADER_MAGIC && multiboot_info_addr) {
        const uint32_t *mb = (const uint32_t *)multiboot_info_addr;
        if (mb[0] & 1u) { boot_mem_lower_kb=mb[1]; boot_mem_upper_kb=mb[2]; }
    }
    clear_screen();
    show_banner();

    while (1) {
        print_color("aether> ", LIGHT_MAGENTA);
        length = 0;

        while (1) {
            char c = read_key();

            if (c == '\n') {                 /* Enter pressed: run the command */
                putchar('\n');
                line[length] = 0;            /* end the string with a 0 byte */
                run_command(line);
                break;
            } else if (c == '\b') {          /* Backspace: delete last letter */
                if (length > 0) {
                    length--;
                    putchar('\b');
                }
            } else if (c >= ' ' && length < 78) {   /* normal printable key */
                line[length++] = c;
                putchar(c);
            }
        }
    }
}
