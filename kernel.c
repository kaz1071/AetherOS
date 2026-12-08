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
/* Dimensions come from the active GRUB framebuffer. */
#define SCREEN_WIDTH  (fb.width)
#define SCREEN_HEIGHT (fb.height)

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
    uint8_t bpp;
    uint8_t red_pos, red_size;
    uint8_t green_pos, green_size;
    uint8_t blue_pos, blue_size;
} framebuffer_t;

static framebuffer_t fb;

#define WINDOW_WIDTH ((int)(fb.width > 800u ? 720u : fb.width - 80u))
#define WINDOW_HEIGHT ((int)(fb.height > 600u ? 430u : fb.height - 180u))
#define TASKBAR_HEIGHT 48
#define TASKBAR_Y ((int)SCREEN_HEIGHT - TASKBAR_HEIGHT)

static int window_x;
static int window_y;
static int cursor_x;
static int cursor_y;
static int dragging_window;
static int mouse_available;
static int drag_offset_x;
static int drag_offset_y;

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
    volatile uint8_t *pixel;
    uint32_t packed;
    if (x >= fb.width || y >= fb.height)
        return;

    pixel = fb.memory + y * fb.pitch + x * (fb.bpp / 8u);
    packed = pack_rgb(rgb);
    if (fb.bpp == 24) {
        pixel[0] = (uint8_t)packed;
        pixel[1] = (uint8_t)(packed >> 8);
        pixel[2] = (uint8_t)(packed >> 16);
    } else {
        volatile uint32_t *dst = (volatile uint32_t *)pixel;
        *dst = packed;
    }
}

/* Read a framebuffer pixel and convert its VBE bitfields back to RGB888. */
static uint8_t unpack_channel(uint32_t packed, uint8_t size, uint8_t position)
{
    uint32_t maximum;
    uint32_t value;
    if (size == 0 || size > 8 || position >= 32 ||
        (uint32_t)size + position > 32)
        return 0;
    maximum = (1u << size) - 1u;
    value = (packed >> position) & maximum;
    return (uint8_t)((value * 255u + maximum / 2u) / maximum);
}

static uint32_t read_framebuffer_rgb(uint32_t x, uint32_t y)
{
    volatile uint8_t *pixel;
    uint32_t packed;
    if (x >= fb.width || y >= fb.height)
        return 0;

    pixel = fb.memory + y * fb.pitch + x * (fb.bpp / 8u);
    packed = (uint32_t)pixel[0] |
             ((uint32_t)pixel[1] << 8) |
             ((uint32_t)pixel[2] << 16);
    if (fb.bpp == 32)
        packed |= ((uint32_t)pixel[3] << 24);

    return ((uint32_t)unpack_channel(packed, fb.red_size, fb.red_pos) << 16) |
           ((uint32_t)unpack_channel(packed, fb.green_size, fb.green_pos) << 8) |
           (uint32_t)unpack_channel(packed, fb.blue_size, fb.blue_pos);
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

/* A static, scanline-rendered wallpaper: colorful at boot, nearly free at runtime. */
static uint32_t wallpaper_color(int y)
{
    uint32_t span = fb.height > 1u ? fb.height - 1u : 1u;
    uint32_t t = (uint32_t)(y < 0 ? 0 : y) * 255u / span;
    /* A deliberately visible deep-indigo to vivid-purple gradient. */
    uint8_t r = (uint8_t)(14u + (48u * t) / 255u);
    uint8_t g = (uint8_t)(7u + (20u * t) / 255u);
    uint8_t b = (uint8_t)(43u + (92u * t) / 255u);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

static void draw_wallpaper(void)
{
    uint32_t y;
    for (y = 0; y < fb.height; ++y) {
        uint32_t color = wallpaper_color((int)y);
        /* Sparse darker scanlines add texture without hiding the gradient. */
        if (y >= 120u && (y & 7u) == 0u)
            color = 0x1A0B3Bu;
        draw_hline(0, (int)y, (int)fb.width, color);
    }
}

static void draw_outline(int x, int y, int width, int height,
                         int thickness, uint32_t rgb)
{
    fill_rect(x, y, width, thickness, rgb);
    fill_rect(x, y + height - thickness, width, thickness, rgb);
    fill_rect(x, y, thickness, height, rgb);
    fill_rect(x + width - thickness, y, thickness, height, rgb);
}

static uint32_t read_framebuffer_rgb(uint32_t x, uint32_t y);

/* Blend a tint over the actual pixels underneath to create lightweight faux glass. */
static uint32_t blend_rgb(uint32_t background, uint32_t tint, uint8_t alpha)
{
    uint32_t inverse = 255u - alpha;
    uint32_t red = ((((background >> 16) & 0xFFu) * inverse) +
                    (((tint >> 16) & 0xFFu) * alpha)) / 255u;
    uint32_t green = ((((background >> 8) & 0xFFu) * inverse) +
                      (((tint >> 8) & 0xFFu) * alpha)) / 255u;
    uint32_t blue = (((background & 0xFFu) * inverse) +
                     ((tint & 0xFFu) * alpha)) / 255u;
    return (red << 16) | (green << 8) | blue;
}

static void glass_rect(int x, int y, int width, int height,
                       uint32_t tint, uint8_t alpha)
{
    int px, py;
    if (width <= 0 || height <= 0)
        return;
    for (py = y; py < y + height; ++py) {
        for (px = x; px < x + width; ++px) {
            if (px >= 0 && py >= 0 &&
                px < (int)fb.width && py < (int)fb.height) {
                uint32_t base = read_framebuffer_rgb((uint32_t)px, (uint32_t)py);
                put_pixel((uint32_t)px, (uint32_t)py,
                          blend_rgb(base, tint, alpha));
            }
        }
    }}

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

static uint8_t glyph_coverage(int index, int x, int y, int scale)
{
    int sx = ((2 * x + 1) * 128) / scale - 128;
    int sy = ((2 * y + 1) * 128) / scale - 128;
    int x0 = sx / 256, y0 = sy / 256;
    int fx, fy, x1, y1;
    uint32_t a, b, c0, d;
    if (sx < 0 && (sx % 256)) --x0;
    if (sy < 0 && (sy % 256)) --y0;
    fx = sx - x0 * 256;
    fy = sy - y0 * 256;
    x1 = x0 + 1;
    y1 = y0 + 1;
    a = (x0 >= 0 && x0 < 5 && y0 >= 0 && y0 < 7 &&
         (font[index][y0] & (1u << (4 - x0)))) ? 255u : 0u;
    b = (x1 >= 0 && x1 < 5 && y0 >= 0 && y0 < 7 &&
         (font[index][y0] & (1u << (4 - x1)))) ? 255u : 0u;
    c0 = (x0 >= 0 && x0 < 5 && y1 >= 0 && y1 < 7 &&
          (font[index][y1] & (1u << (4 - x0)))) ? 255u : 0u;
    d = (x1 >= 0 && x1 < 5 && y1 >= 0 && y1 < 7 &&
         (font[index][y1] & (1u << (4 - x1)))) ? 255u : 0u;
    return (uint8_t)((a * (256 - fx) * (256 - fy) +
                      b * fx * (256 - fy) +
                      c0 * (256 - fx) * fy +
                      d * fx * fy) / 65536u);
}

static void draw_text(int x, int y, const char *text, uint32_t rgb, int scale)
{
    int origin_x = x;
    while (*text) {
        char ch = *text++;
        if (ch == '\n') {
            y += 9 * scale;
            x = origin_x;
            continue;
        }
        {
            int index = glyph_index(ch);
            int px, py;
            for (py = 0; py < 7 * scale; ++py) {
                for (px = 0; px < 5 * scale; ++px) {
                    uint8_t coverage = glyph_coverage(index, px, py, scale);
                    int dx = x + px, dy = y + py;
                    if (coverage && dx >= 0 && dy >= 0 &&
                        dx < (int)fb.width && dy < (int)fb.height) {
                        uint32_t under = read_framebuffer_rgb((uint32_t)dx, (uint32_t)dy);
                        put_pixel((uint32_t)dx, (uint32_t)dy,
                                  blend_rgb(under, rgb, coverage));
                    }
                }
            }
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
        (info->framebuffer_bpp != 24 && info->framebuffer_bpp != 32))
        return 3;
    if (info->framebuffer_width < 400u ||
        info->framebuffer_height < 320u ||
        info->framebuffer_pitch < info->framebuffer_width * (info->framebuffer_bpp / 8u))
        return 4;
    /* Paging is not enabled yet, so this 32-bit kernel needs a <=4 GiB address. */
    if ((info->framebuffer_addr >> 32) != 0 || info->framebuffer_addr == 0)
        return 5;

    fb.memory = (volatile uint8_t *)(uint32_t)info->framebuffer_addr;
    fb.pitch = info->framebuffer_pitch;
    fb.width = info->framebuffer_width;
    fb.height = info->framebuffer_height;
    fb.bpp = info->framebuffer_bpp;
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
        serial_text("Incomplete RGB masks; using standard RGB fallback.\\r\\n");
        fb.red_pos = 16;   fb.red_size = 8;
        fb.green_pos = 8;  fb.green_size = 8;
        fb.blue_pos = 0;   fb.blue_size = 8;
    }
    return 0;
}

static void draw_window(void)
{
    const int win_w = WINDOW_WIDTH;
    const int win_h = WINDOW_HEIGHT;
    const int win_x = window_x;
    const int win_y = window_y;

    /* Layered outer edges simulate a soft neon glow. */
    draw_outline(win_x - 8, win_y - 8, win_w + 16, win_h + 16, 3, 0x35104Au);
    draw_outline(win_x - 4, win_y - 4, win_w + 8, win_h + 8, 2, 0x00665Fu);
    /* Dark, mostly opaque body with a restrained violet glass tint. */
    fill_rect(win_x + 2, win_y + 2, win_w - 4, win_h - 4, 0x21143Bu);
    glass_rect(win_x + 2, win_y + 2, win_w - 4, win_h - 4, 0xB58CFFu, 72);
    /* Bright glass reflections across the upper edge and one corner. */
    fill_rect(win_x + 12, win_y + 64, win_w - 24, 2, 0x9275B8u);
    fill_rect(win_x + 12, win_y + 67, win_w / 4, 1, 0xC0A5E8u);
    fill_rect(win_x + win_w - 34, win_y + 12, 2, 32, 0x8063A8u);
    draw_outline(win_x, win_y, win_w, win_h, 2, COLOR_CYAN);
    fill_rect(win_x + 2, win_y + 2, win_w - 4, 54, 0x38224Fu);
    glass_rect(win_x + 2, win_y + 2, win_w - 4, 54, 0xD7B8FFu, 82);
    fill_rect(win_x + 3, win_y + 3, win_w - 6, 2, 0xA77BC0u);
    draw_hline(win_x + 2, win_y + 55, win_w - 4, COLOR_MAGENTA);
    draw_hline(win_x + 12, win_y + 58, win_w - 24, 0x684080u);

    /* Window title and desktop information. */
    draw_text(win_x + 28, win_y + 20, "AETHEROS DESKTOP", COLOR_WHITE, 2);
    draw_text(win_x + 28, win_y + win_h / 4, "GRAPHICS MODE ACTIVE", COLOR_CYAN, 2);
    draw_text(win_x + 28, win_y + (win_h * 43) / 100, "ADAPTIVE FRAMEBUFFER", COLOR_WHITE, 2);
    draw_text(win_x + 28, win_y + (win_h * 57) / 100, "DRAG TITLE BAR TO MOVE", COLOR_MUTED, 1);

    /* Keep the activity strip and labels inside shorter windows too. */
    fill_rect(win_x + 28, win_y + (win_h * 76) / 100, win_w / 3, 4, COLOR_CYAN);
    fill_rect(win_x + 32 + win_w / 3, win_y + (win_h * 76) / 100, win_w / 5, 4, COLOR_MAGENTA);
    fill_rect(win_x + 36 + (win_w * 8) / 15, win_y + (win_h * 76) / 100,
              win_w - (win_w * 8) / 15 - 64, 4, 0x56305Fu);
    draw_text(win_x + 28, win_y + (win_h * 86) / 100, "SYSTEM ONLINE", COLOR_CYAN, 1);
    draw_text(win_x + win_w - 170, win_y + (win_h * 86) / 100, "PIXEL GRAPHICS", COLOR_MAGENTA, 1);
}

static void draw_desktop(void)
{
    /* Static purple-to-indigo wallpaper; no animation or periodic redraws. */
    draw_wallpaper();

    /* Top status bar: magenta upper glow and cyan lower edge. */
    glass_rect(0, 0, SCREEN_WIDTH, 76, 0xC49BFFu, 120);
    fill_rect(0, 5, SCREEN_WIDTH, 1, 0x75458Du);
    fill_rect(0, 0, SCREEN_WIDTH, 2, COLOR_MAGENTA);
    fill_rect(0, 3, SCREEN_WIDTH, 2, 0x7A145Au);
    fill_rect(0, 70, SCREEN_WIDTH, 2, 0x007B70u);
    fill_rect(0, 73, SCREEN_WIDTH, 3, COLOR_CYAN);
    draw_text(30, 25, "AETHEROS", COLOR_CYAN, 3);
    draw_text((int)fb.width - 270, 31, "VBE FRAMEBUFFER", COLOR_WHITE, 2);

    /* Draw the window independently for efficient dragging. */
    draw_window();

    /* Bottom taskbar with a simple launcher button and system label. */
    glass_rect(0, TASKBAR_Y, SCREEN_WIDTH, TASKBAR_HEIGHT, 0xC49BFFu, 128);
    fill_rect(0, TASKBAR_Y + 3, SCREEN_WIDTH, 1, 0x75458Du);
    fill_rect(0, TASKBAR_Y, SCREEN_WIDTH, 2, COLOR_CYAN);
    fill_rect(0, TASKBAR_Y + 2, SCREEN_WIDTH, 1, 0x00665Fu);
    glass_rect(18, TASKBAR_Y + 9, 92, 29, 0xF0C8FFu, 150);
    fill_rect(20, TASKBAR_Y + 10, 88, 1, 0xB47CCAu);
    draw_outline(18, TASKBAR_Y + 9, 92, 29, 1, COLOR_MAGENTA);
    draw_text(39, TASKBAR_Y + 19, "MENU", COLOR_WHITE, 1);
    draw_text(132, TASKBAR_Y + 19, "AETHEROS PIXEL DESKTOP", COLOR_CYAN, 1);
    draw_text((int)fb.width - 154, TASKBAR_Y + 19,
              mouse_available ? "MOUSE READY" : "NO MOUSE",
              COLOR_MUTED, 1);
}


/* Minimal polling PS/2 mouse driver (three-byte standard packets). */
static int ps2_wait_input_clear(void)
{
    uint32_t timeout;
    for (timeout = 0; timeout < 100000u; ++timeout)
        if (!(serial_in(0x64) & 0x02))
            return 1;
    return 0;
}

static int ps2_wait_output_full(void)
{
    uint32_t timeout;
    for (timeout = 0; timeout < 100000u; ++timeout)
        if (serial_in(0x64) & 0x01)
            return 1;
    return 0;
}

static void ps2_command(uint8_t command)
{
    if (ps2_wait_input_clear())
        serial_out(0x64, command);
}

static void ps2_data(uint8_t value)
{
    if (ps2_wait_input_clear())
        serial_out(0x60, value);
}

static int ps2_read(uint8_t *value)
{
    if (!ps2_wait_output_full())
        return 0;
    *value = serial_in(0x60);
    return 1;
}

static int mouse_send(uint8_t value)
{
    uint8_t response;
    ps2_command(0xD4);             /* Next byte goes to the auxiliary device. */
    ps2_data(value);
    return ps2_read(&response) && response == 0xFA;
}

static int mouse_init(void)
{
    uint8_t config;
    ps2_command(0xA8);             /* Enable auxiliary (mouse) port. */
    ps2_command(0x20);             /* Read controller configuration byte. */
    if (!ps2_read(&config))
        return 0;
    config = (uint8_t)((config | 0x02u) & ~0x20u);
    ps2_command(0x60);
    ps2_data(config);
    if (!mouse_send(0xF6))         /* Restore mouse defaults. */
        return 0;
    if (!mouse_send(0xF4))         /* Enable data reporting. */
        return 0;
    return 1;
}

#define CURSOR_WIDTH 12
#define CURSOR_HEIGHT 18

/* Save-under buffer: moving the pointer never repaints the desktop. */
static uint32_t cursor_saved[CURSOR_HEIGHT][CURSOR_WIDTH];
static int cursor_saved_x;
static int cursor_saved_y;
static int cursor_is_drawn;



static void restore_mouse_cursor(void)
{
    int row, col;
    if (!cursor_is_drawn)
        return;

    for (row = 0; row < CURSOR_HEIGHT; ++row) {
        for (col = 0; col < CURSOR_WIDTH; ++col) {
            int x = cursor_saved_x + col;
            int y = cursor_saved_y + row;
            if (x >= 0 && y >= 0 &&
                x < (int)fb.width && y < (int)fb.height) {
                volatile uint8_t *dst =
                    fb.memory + (uint32_t)y * fb.pitch + (uint32_t)x * (fb.bpp / 8u);
                uint32_t saved = cursor_saved[row][col];
                if (fb.bpp == 24) {
                    dst[0] = (uint8_t)saved;
                    dst[1] = (uint8_t)(saved >> 8);
                    dst[2] = (uint8_t)(saved >> 16);
                } else {
                    *(volatile uint32_t *)dst = saved;
                }
            }
        }
    }
    cursor_is_drawn = 0;
}

static void draw_mouse_cursor(void)
{
    static const uint16_t shape[CURSOR_HEIGHT] = {
        0x800, 0xC00, 0xE00, 0xF00, 0xF80, 0xFC0,
        0xFE0, 0xFF0, 0xFF8, 0xFFC, 0xFE0, 0xCE0,
        0x860, 0x060, 0x070, 0x030, 0x030, 0x000
    };
    int row, col;

    cursor_saved_x = cursor_x;
    cursor_saved_y = cursor_y;

    /* Capture the pixels that the cursor is about to cover. */
    for (row = 0; row < CURSOR_HEIGHT; ++row) {
        for (col = 0; col < CURSOR_WIDTH; ++col) {
            int x = cursor_x + col;
            int y = cursor_y + row;
            cursor_saved[row][col] =
                (x >= 0 && y >= 0 && x < (int)fb.width && y < (int)fb.height)
                ? read_framebuffer_rgb((uint32_t)x, (uint32_t)y) : 0;
        }
    }

    /* Draw only the 12x18 cursor, leaving every other pixel untouched. */
    for (row = 0; row < CURSOR_HEIGHT; ++row) {
        for (col = 0; col < CURSOR_WIDTH; ++col) {
            if (shape[row] & (1u << (11 - col))) {
                int x = cursor_x + col;
                int y = cursor_y + row;
                if (x >= 0 && y >= 0 &&
                    x < (int)fb.width && y < (int)fb.height) {
                    uint32_t color = 0x05020Du;
                    if (row > 0 && col > 0 &&
                        (shape[row] & (1u << (12 - col))))
                        color = COLOR_CYAN;
                    put_pixel((uint32_t)x, (uint32_t)y, color);
                }
            }
        }
    }
    cursor_is_drawn = 1;
}

/* Full desktop redraw is used only at startup. */
static void redraw_desktop(void)
{
    draw_desktop();
    draw_mouse_cursor();
}

/*
 * Move the existing window pixels in-place. Copy direction is chosen like
 * memmove, so overlapping source/destination rectangles remain safe. Only
 * the newly exposed desktop strips are painted; the window is never redrawn
 * during a drag, avoiding the large flashing repaint.
 */
static void write_raw_pixel(uint32_t x, uint32_t y, uint32_t value)
{
    volatile uint8_t *p = fb.memory + y * fb.pitch + x * (fb.bpp / 8u);
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    if (fb.bpp == 32)
        p[3] = (uint8_t)(value >> 24);
}

static void clear_desktop_rect(int x, int y, int width, int height)
{
    int row;
    if (width <= 0 || height <= 0)
        return;
    for (row = y; row < y + height; ++row) {
        uint32_t color = wallpaper_color(row);
        if (row >= 120 && (row & 7) == 0)
            color = 0x1A0B3Bu;
        draw_hline(x, row, width, color);
    }
}

static void redraw_moved_window(int old_x, int old_y)
{
    int old_left = old_x - 8, old_top = old_y - 8;
    int new_left = window_x - 8, new_top = window_y - 8;
    int width = WINDOW_WIDTH + 16, height = WINDOW_HEIGHT + 16;
    int x_start = 0, x_end = width, x_step = 1;
    int y_start = 0, y_end = height, y_step = 1;
    int row, col;
    int dx = new_left - old_left, dy = new_top - old_top;

    if (dy > 0) { y_start = height - 1; y_end = -1; y_step = -1; }
    else if (dy == 0 && dx > 0) { x_start = width - 1; x_end = -1; x_step = -1; }

    for (row = y_start; row != y_end; row += y_step) {
        for (col = x_start; col != x_end; col += x_step) {
            int sx = old_left + col, sy = old_top + row;
            int tx = new_left + col, ty = new_top + row;
            if (sx >= 0 && sy >= 0 && tx >= 0 && ty >= 0 &&
                sx < (int)fb.width && tx < (int)fb.width &&
                sy < (int)fb.height && ty < (int)fb.height) {
                write_raw_pixel((uint32_t)tx, (uint32_t)ty,
                                read_framebuffer_rgb((uint32_t)sx, (uint32_t)sy));
            }
        }
    }

    /* Restore only the portions of the old window footprint now uncovered. */
    if (dy > 0)
        clear_desktop_rect(old_left, old_top, width, dy);
    else if (dy < 0)
        clear_desktop_rect(old_left, new_top + height, width, -dy);

    if (dx > 0)
        clear_desktop_rect(old_left, old_top, dx, height);
    else if (dx < 0)
        clear_desktop_rect(new_left + width, old_top, -dx, height);

    draw_mouse_cursor();
}

static void mouse_handle_packet(const uint8_t packet[3])
{
    int dx, dy, left;
    int old_x = cursor_x;
    int old_y = cursor_y;
    int old_window_x = window_x;
    int old_window_y = window_y;

    if (packet[0] & 0xC0u)
        return;                    /* Ignore overflowed movement packets. */

    dx = (int)(int8_t)packet[1];
    dy = (int)(int8_t)packet[2];
    cursor_x += dx;
    cursor_y -= dy;
    if (cursor_x < 0) cursor_x = 0;
    if (cursor_y < 0) cursor_y = 0;
    if (cursor_x > (int)SCREEN_WIDTH - 13) cursor_x = (int)SCREEN_WIDTH - 13;
    if (cursor_y > (int)SCREEN_HEIGHT - 19) cursor_y = (int)SCREEN_HEIGHT - 19;

    left = packet[0] & 0x01u;
    if (left && !dragging_window) {
        if (cursor_x >= window_x && cursor_x < window_x + WINDOW_WIDTH &&
            cursor_y >= window_y && cursor_y < window_y + 58) {
            dragging_window = 1;
            drag_offset_x = cursor_x - window_x;
            drag_offset_y = cursor_y - window_y;
        }
    } else if (!left) {
        dragging_window = 0;
    }

    if (left && dragging_window) {
        window_x = cursor_x - drag_offset_x;
        window_y = cursor_y - drag_offset_y;
        if (window_x < 12) window_x = 12;
        if (window_x > (int)SCREEN_WIDTH - WINDOW_WIDTH - 12)
            window_x = (int)SCREEN_WIDTH - WINDOW_WIDTH - 12;
        if (window_y < 88) window_y = 88;
        if (window_y > TASKBAR_Y - WINDOW_HEIGHT - 12)
            window_y = TASKBAR_Y - WINDOW_HEIGHT - 12;
    }

    if (window_x != old_window_x || window_y != old_window_y) {
        /* Restore and repaint only the old/new window area, not the whole screen. */
        restore_mouse_cursor();
        redraw_moved_window(old_window_x, old_window_y);
    } else if (cursor_x != old_x || cursor_y != old_y) {
        /* Ordinary pointer movement updates only the cursor's small footprint. */
        restore_mouse_cursor();
        draw_mouse_cursor();
    }
}

static void mouse_poll(void)
{
    static uint8_t packet[3];
    static uint8_t packet_index;
    uint8_t status, value;

    status = serial_in(0x64);
    if (!(status & 0x01u))
        return;                    /* Output buffer is empty. */

    value = serial_in(0x60);
    if (!(status & 0x20u))
        return;                    /* Discard keyboard data; this driver handles mouse only. */
    if (packet_index == 0 && !(value & 0x08u))
        return;                    /* Synchronize on the packet's always-set bit. */

    packet[packet_index++] = value;
    if (packet_index == 3) {
        packet_index = 0;
        mouse_handle_packet(packet);
    }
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

    serial_text("Framebuffer accepted. Initializing PS/2 mouse...\r\n");
    mouse_available = mouse_init();
    /* Initialize every layout coordinate from the detected framebuffer. */
    cursor_x = (int)(fb.width / 2u);
    cursor_y = (int)(fb.height / 2u);
    window_x = ((int)fb.width - WINDOW_WIDTH) / 2;
    window_y = ((int)fb.height - WINDOW_HEIGHT) / 2;
    if (mouse_available)
        serial_text("PS/2 mouse initialized. Drag the window title bar.\r\n");
    else
        serial_text("PS/2 mouse initialization failed; desktop remains static.\r\n");
    redraw_desktop();
    for (;;) {
        mouse_poll();
        __asm__ volatile ("pause");
    }
}
