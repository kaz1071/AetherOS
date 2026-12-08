/*
 * kernel.c - AetherOS framebuffer desktop.
 *
 * GRUB supplies a Multiboot v1 information structure containing a VBE
 * linear-framebuffer address, pitch, dimensions, pixel depth, and RGB masks.
 * This kernel deliberately does not use VGA text memory at 0xB8000.
 */

#include <stdint.h>

#define MULTIBOOT_BOOTLOADER_MAGIC 0x2BADB002u
#define MULTIBOOT_INFO_FRAMEBUFFER (1u << 12)
#define FRAMEBUFFER_TYPE_RGB 1u
#define SCREEN_WIDTH  1024u
#define SCREEN_HEIGHT 768u

/* Multiboot v1 information structure, through its framebuffer fields. */
typedef struct __attribute__((packed)) {
    uint32_t flags;
    uint32_t mem_lower;
    uint32_t mem_upper;
    uint32_t boot_device;
    uint32_t cmdline;
    uint32_t mods_count;
    uint32_t mods_addr;
    uint32_t syms[4];
    uint32_t mmap_length;
    uint32_t mmap_addr;
    uint32_t drives_length;
    uint32_t drives_addr;
    uint32_t config_table;
    uint32_t boot_loader_name;
    uint32_t apm_table;
    uint32_t vbe_control_info;
    uint32_t vbe_mode_info;
    uint16_t vbe_mode;
    uint16_t vbe_interface_seg;
    uint16_t vbe_interface_off;
    uint16_t vbe_interface_len;
    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint8_t framebuffer_bpp;
    uint8_t framebuffer_type;
    uint8_t color_info[6]; /* red pos/size, green pos/size, blue pos/size */
} multiboot_info_t;

typedef struct {
    volatile uint8_t *memory;
    uint32_t pitch;
    uint32_t width;
    uint32_t height;
    uint8_t red_pos, red_size;
    uint8_t green_pos, green_size;
    uint8_t blue_pos, blue_size;
} framebuffer_t;

static framebuffer_t fb;

/* COM1 serial diagnostics: visible in QEMU with -serial stdio. */
static void serial_out(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static uint8_t serial_in(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static void serial_init(void)
{
    serial_out(0x3F9, 0x00);
    serial_out(0x3FB, 0x80);
    serial_out(0x3F8, 0x03);
    serial_out(0x3F9, 0x00);
    serial_out(0x3FB, 0x03);
    serial_out(0x3FA, 0xC7);
    serial_out(0x3FC, 0x0B);
}

static void serial_char(char value)
{
    while (!(serial_in(0x3FD) & 0x20)) { }
    serial_out(0x3F8, (uint8_t)value);
}

static void serial_text(const char *value)
{
    while (*value) serial_char(*value++);
}

static void serial_hex(uint32_t value)
{
    static const char digits[] = "0123456789ABCDEF";
    int shift;
    for (shift = 28; shift >= 0; shift -= 4)
        serial_char(digits[(value >> shift) & 0xF]);
}


/* Cyberpunk palette (RGB888). */
#define COLOR_BG       0x0D0221u
#define COLOR_PANEL    0x160B2Du
#define COLOR_BAR      0x190A32u
#define COLOR_CYAN     0x00F5D4u
#define COLOR_MAGENTA  0xFF007Fu
#define COLOR_WHITE    0xEDE7FFu
#define COLOR_MUTED    0x9B8EBDu

static void halt_forever(void)
{
    for (;;) __asm__ volatile ("cli; hlt");
}

/* Scale an 8-bit channel into the bitfield supplied by the VBE mode. */
static uint32_t pack_channel(uint8_t value, uint8_t size, uint8_t position)
{
    uint32_t maximum;
    if (size == 0 || size > 8 || position >= 32 || (uint32_t)size + position > 32)
        return 0;
    maximum = (1u << size) - 1u;
    return (((uint32_t)value * maximum + 127u) / 255u) << position;
}

static uint32_t pack_rgb(uint32_t rgb)
{
    uint8_t red = (uint8_t)(rgb >> 16);
    uint8_t green = (uint8_t)(rgb >> 8);
    uint8_t blue = (uint8_t)rgb;

    return pack_channel(red, fb.red_size, fb.red_pos) |
           pack_channel(green, fb.green_size, fb.green_pos) |
           pack_channel(blue, fb.blue_size, fb.blue_pos);
}

static void put_pixel(uint32_t x, uint32_t y, uint32_t rgb)
{
    volatile uint32_t *row;
    if (x >= fb.width || y >= fb.height)
        return;

    row = (volatile uint32_t *)(fb.memory + y * fb.pitch);
    row[x] = pack_rgb(rgb);
}

static void fill_rect(int x, int y, int width, int height, uint32_t rgb)
{
    int px, py;
    if (width <= 0 || height <= 0)
        return;

    for (py = y; py < y + height; ++py)
        for (px = x; px < x + width; ++px)
            if (px >= 0 && py >= 0)
                put_pixel((uint32_t)px, (uint32_t)py, rgb);
}

static void draw_hline(int x, int y, int width, uint32_t rgb)
{
    fill_rect(x, y, width, 1, rgb);
}

static void draw_outline(int x, int y, int width, int height,
                         int thickness, uint32_t rgb)
{
    fill_rect(x, y, width, thickness, rgb);
    fill_rect(x, y + height - thickness, width, thickness, rgb);
    fill_rect(x, y, thickness, height, rgb);
    fill_rect(x + width - thickness, y, thickness, height, rgb);
}

/* Compact 5x7 uppercase font: A-Z, 0-9, space, dash, colon, period. */
static const uint8_t font[40][7] = {
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30},
    {14,17,16,16,16,17,14}, {30,17,17,17,17,17,30},
    {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16},
    {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17},
    {14,4,4,4,4,4,14}, {7,2,2,2,18,18,12},
    {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},
    {17,27,21,21,17,17,17}, {17,25,21,19,17,17,17},
    {14,17,17,17,17,17,14}, {30,17,17,30,16,16,16},
    {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17},
    {15,16,16,14,1,1,30}, {31,4,4,4,4,4,4},
    {17,17,17,17,17,17,14}, {17,17,17,17,17,10,4},
    {17,17,17,21,21,21,10}, {17,17,10,4,10,17,17},
    {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14},
    {14,17,1,2,4,8,31}, {30,1,1,14,1,1,30},
    {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
    {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8},
    {14,17,17,14,17,17,14}, {14,17,17,15,1,1,14},
    {0,0,0,0,0,0,0}, {0,0,0,31,0,0,0},
    {0,4,4,0,4,4,0}, {0,0,0,0,0,6,6}
};

static int glyph_index(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= '0' && c <= '9') return 26 + c - '0';
    if (c == ' ') return 36;
    if (c == '-') return 37;
    if (c == ':') return 38;
    if (c == '.') return 39;
    return 36;
}

static void draw_text(int x, int y, const char *text, uint32_t rgb, int scale)
{
    int origin_x = x;
    while (*text) {
        char c = *text++;
        if (c == '\n') {
            y += 9 * scale;
            x = origin_x;
            continue;
        }
        {
            int index = glyph_index(c);
            int row, col;
            for (row = 0; row < 7; ++row)
                for (col = 0; col < 5; ++col)
                    if (font[index][row] & (1u << (4 - col)))
                        fill_rect(x + col * scale, y + row * scale,
                                  scale, scale, rgb);
        }
        x += 6 * scale;
    }
}

/* Validate the bootloader data before touching the framebuffer. */
static int framebuffer_init(uint32_t magic, uint32_t info_address)
{
    const multiboot_info_t *info;
    if (magic != MULTIBOOT_BOOTLOADER_MAGIC || info_address == 0)
        return 1;

    info = (const multiboot_info_t *)info_address;
    serial_text("MBI flags: "); serial_hex(info->flags); serial_text("\r\n");
    serial_text("FB addr low: "); serial_hex((uint32_t)info->framebuffer_addr);
    serial_text(" high: "); serial_hex((uint32_t)(info->framebuffer_addr >> 32)); serial_text("\r\n");
    serial_text("FB pitch: "); serial_hex(info->framebuffer_pitch);
    serial_text(" width: "); serial_hex(info->framebuffer_width);
    serial_text(" height: "); serial_hex(info->framebuffer_height); serial_text("\r\n");
    serial_text("FB bpp: "); serial_hex(info->framebuffer_bpp);
    serial_text(" type: "); serial_hex(info->framebuffer_type); serial_text("\r\n");
    serial_text("RGB masks: ");
    serial_hex(info->color_info[0]); serial_char('/');
    serial_hex(info->color_info[1]); serial_char(' ');
    serial_hex(info->color_info[2]); serial_char('/');
    serial_hex(info->color_info[3]); serial_char(' ');
    serial_hex(info->color_info[4]); serial_char('/');
    serial_hex(info->color_info[5]); serial_text("\r\n");

    if (!(info->flags & MULTIBOOT_INFO_FRAMEBUFFER))
        return 2;
    if (info->framebuffer_type != FRAMEBUFFER_TYPE_RGB ||
        info->framebuffer_bpp != 32)
        return 3;
    if (info->framebuffer_width != SCREEN_WIDTH ||
        info->framebuffer_height != SCREEN_HEIGHT ||
        info->framebuffer_pitch < SCREEN_WIDTH * 4u)
        return 4;
    /* Paging is not enabled yet, so this 32-bit kernel needs a <=4 GiB address. */
    if ((info->framebuffer_addr >> 32) != 0 || info->framebuffer_addr == 0)
        return 5;

    fb.memory = (volatile uint8_t *)(uint32_t)info->framebuffer_addr;
    fb.pitch = info->framebuffer_pitch;
    fb.width = info->framebuffer_width;
    fb.height = info->framebuffer_height;
    fb.red_pos = info->color_info[0];
    fb.red_size = info->color_info[1];
    fb.green_pos = info->color_info[2];
    fb.green_size = info->color_info[3];
    fb.blue_pos = info->color_info[4];
    fb.blue_size = info->color_info[5];

    /*
     * QEMU's standard VGA VBE mode can report an incomplete red mask
     * (red size = 0) even though the 32-bit framebuffer is usable.
     * Fall back to the conventional XRGB8888 channel layout.
     */
    if (fb.red_size == 0 || fb.green_size == 0 || fb.blue_size == 0 ||
        fb.red_size > 8 || fb.green_size > 8 || fb.blue_size > 8 ||
        fb.red_pos + fb.red_size > 32 ||
        fb.green_pos + fb.green_size > 32 ||
        fb.blue_pos + fb.blue_size > 32) {
        serial_text("Incomplete RGB masks; using XRGB8888 fallback.\\r\\n");
        fb.red_pos = 16;   fb.red_size = 8;
        fb.green_pos = 8;  fb.green_size = 8;
        fb.blue_pos = 0;   fb.blue_size = 8;
    }
    return 0;
}

static void draw_desktop(void)
{
    const int win_w = 720;
    const int win_h = 430;
    const int win_x = (SCREEN_WIDTH - win_w) / 2;
    const int win_y = (SCREEN_HEIGHT - win_h) / 2;

    /* Full-screen midnight-purple desktop. */
    fill_rect(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, COLOR_BG);

    /* Subtle scanlines create texture without obscuring the interface. */
    {
        uint32_t y;
        for (y = 120; y < SCREEN_HEIGHT; y += 4)
            draw_hline(0, (int)y, SCREEN_WIDTH, 0x10062Au);
    }

    /* Top status bar: magenta upper glow and cyan lower edge. */
    fill_rect(0, 0, SCREEN_WIDTH, 76, COLOR_BAR);
    fill_rect(0, 0, SCREEN_WIDTH, 2, COLOR_MAGENTA);
    fill_rect(0, 3, SCREEN_WIDTH, 2, 0x7A145Au);
    fill_rect(0, 70, SCREEN_WIDTH, 2, 0x007B70u);
    fill_rect(0, 73, SCREEN_WIDTH, 3, COLOR_CYAN);
    draw_text(30, 25, "AETHEROS", COLOR_CYAN, 3);
    draw_text(735, 31, "VBE 1024X768X32", COLOR_WHITE, 2);

    /* Layered outer edges simulate a soft neon glow. */
    draw_outline(win_x - 8, win_y - 8, win_w + 16, win_h + 16, 3, 0x35104Au);
    draw_outline(win_x - 4, win_y - 4, win_w + 8, win_h + 8, 2, 0x00665Fu);
    fill_rect(win_x, win_y, win_w, win_h, COLOR_PANEL);
    draw_outline(win_x, win_y, win_w, win_h, 2, COLOR_CYAN);
    fill_rect(win_x + 2, win_y + 2, win_w - 4, 54, 0x21103Cu);
    draw_hline(win_x + 2, win_y + 55, win_w - 4, COLOR_MAGENTA);

    /* Window title and desktop information. */
    draw_text(win_x + 28, win_y + 20, "AETHEROS DESKTOP", COLOR_WHITE, 2);
    draw_text(win_x + 42, win_y + 112, "GRAPHICS MODE ACTIVE", COLOR_CYAN, 3);
    draw_text(win_x + 42, win_y + 184, "1024 X 768 / 32-BIT", COLOR_WHITE, 2);
    draw_text(win_x + 42, win_y + 232, "MULTIBOOT VBE FRAMEBUFFER", COLOR_MUTED, 2);

    /* Neon activity indicator along the bottom of the window. */
    fill_rect(win_x + 42, win_y + 330, 180, 5, COLOR_CYAN);
    fill_rect(win_x + 230, win_y + 330, 110, 5, COLOR_MAGENTA);
    fill_rect(win_x + 348, win_y + 330, 290, 5, 0x56305Fu);
    draw_text(win_x + 42, win_y + 365, "SYSTEM ONLINE", COLOR_CYAN, 1);
    draw_text(win_x + win_w - 170, win_y + 365, "PIXEL GRAPHICS", COLOR_MAGENTA, 1);
}

void kernel_main(uint32_t multiboot_magic, uint32_t multiboot_info_addr)
{
    int error;
    serial_init();
    serial_text("\r\nAetherOS kernel entered.\r\n");
    serial_text("Multiboot magic: "); serial_hex(multiboot_magic);
    serial_text(" info: "); serial_hex(multiboot_info_addr); serial_text("\r\n");

    error = framebuffer_init(multiboot_magic, multiboot_info_addr);
    if (error) {
        serial_text("Framebuffer validation failed at check ");
        serial_hex((uint32_t)error);
        serial_text(".\r\n");
        halt_forever();
    }

    serial_text("Framebuffer accepted. Drawing desktop...\r\n");
    draw_desktop();
    serial_text("Desktop drawn. Kernel idle.\r\n");
    halt_forever();
}
