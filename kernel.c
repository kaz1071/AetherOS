/*
 * kernel.c - AetherOS framebuffer desktop.
 *
 * GRUB supplies a Multiboot v1 information structure containing a VBE
 * linear-framebuffer address, pitch, dimensions, pixel depth, and RGB masks.
 * This kernel deliberately does not use VGA text memory at 0xB8000.
 */

#include <stdint.h>
#include <stddef.h>
#include "cursor.h"
#include "wallpaper_image.h"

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

/* The decorated window is rendered off-screen, then copied to the display. */
#define WINDOW_BUFFER_WIDTH  856u
#define WINDOW_BUFFER_HEIGHT 516u
static uint32_t window_backbuffer[WINDOW_BUFFER_WIDTH * WINDOW_BUFFER_HEIGHT];
static uint32_t *active_render_buffer;
static int active_render_origin_x;
static int active_render_origin_y;

/* A bounded RGB backing store keeps the frosted-glass blur precomputed. */
#define BLUR_MAX_WIDTH  1280u
#define BLUR_MAX_HEIGHT 800u
static uint16_t wallpaper_pixels[BLUR_MAX_WIDTH * BLUR_MAX_HEIGHT];
static uint32_t blurred_wallpaper[BLUR_MAX_WIDTH * BLUR_MAX_HEIGHT];

#define WINDOW_WIDTH ((int)(fb.width > 1200u ? 840u : (fb.width > 800u ? 720u : fb.width - 80u)))
#define WINDOW_HEIGHT ((int)(fb.height > 760u ? 500u : (fb.height > 600u ? 430u : fb.height - 180u)))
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


/* Modern desktop palette (RGB888). */
#define COLOR_BG       0x0B1220u
#define COLOR_PANEL    0x151E2Du
#define COLOR_BAR      0x1B2638u
#define COLOR_CYAN     0x82B7F0u
#define COLOR_MAGENTA  0x9B9FC7u
#define COLOR_WHITE    0xEAF0FAu
#define COLOR_MUTED    0x9AA9BCu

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

    if (active_render_buffer) {
        int local_x = (int)x - active_render_origin_x;
        int local_y = (int)y - active_render_origin_y;
        if (local_x >= 0 && local_y >= 0 &&
            local_x < (int)WINDOW_BUFFER_WIDTH &&
            local_y < (int)WINDOW_BUFFER_HEIGHT) {
            active_render_buffer[(uint32_t)local_y * WINDOW_BUFFER_WIDTH +
                                 (uint32_t)local_x] = rgb & 0x00FFFFFFu;
        }
        return;
    }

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

    if (active_render_buffer) {
        int local_x = (int)x - active_render_origin_x;
        int local_y = (int)y - active_render_origin_y;
        if (local_x >= 0 && local_y >= 0 &&
            local_x < (int)WINDOW_BUFFER_WIDTH &&
            local_y < (int)WINDOW_BUFFER_HEIGHT)
            return active_render_buffer[(uint32_t)local_y * WINDOW_BUFFER_WIDTH +
                                        (uint32_t)local_x];
    }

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
#if WALLPAPER_IMAGE_WIDTH == 0u
static uint32_t wallpaper_color(int y)
{
    uint32_t span = fb.height > 1u ? fb.height - 1u : 1u;
    uint32_t t = (uint32_t)(y < 0 ? 0 : y) * 255u / span;
    /* Restrained midnight-blue base gradient, not a saturated game palette. */
    uint8_t r = (uint8_t)(9u + (8u * t) / 255u);
    uint8_t g = (uint8_t)(13u + (12u * t) / 255u);
    uint8_t b = (uint8_t)(27u + (24u * t) / 255u);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}
#endif

static uint32_t generate_wallpaper_pixel_color(int x, int y)
{
#if WALLPAPER_IMAGE_WIDTH > 0
    uint32_t source_x, source_y;
    uint32_t crop_width, crop_height;

    /* Scale-to-cover while preserving the image's aspect ratio. */
    if ((uint64_t)WALLPAPER_IMAGE_WIDTH * fb.height >
        (uint64_t)WALLPAPER_IMAGE_HEIGHT * fb.width) {
        crop_width = (uint32_t)WALLPAPER_IMAGE_HEIGHT * fb.width / fb.height;
        if (crop_width == 0) crop_width = 1;
        source_x = ((uint32_t)x * crop_width / fb.width) +
                   (WALLPAPER_IMAGE_WIDTH - crop_width) / 2u;
        source_y = (uint32_t)y * WALLPAPER_IMAGE_HEIGHT / fb.height;
    } else {
        crop_height = (uint32_t)WALLPAPER_IMAGE_WIDTH * fb.height / fb.width;
        if (crop_height == 0) crop_height = 1;
        source_x = (uint32_t)x * WALLPAPER_IMAGE_WIDTH / fb.width;
        source_y = ((uint32_t)y * crop_height / fb.height) +
                   (WALLPAPER_IMAGE_HEIGHT - crop_height) / 2u;
    }
    if (source_x >= WALLPAPER_IMAGE_WIDTH) source_x = WALLPAPER_IMAGE_WIDTH - 1u;
    if (source_y >= WALLPAPER_IMAGE_HEIGHT) source_y = WALLPAPER_IMAGE_HEIGHT - 1u;
    {
        uint16_t pixel = wallpaper_image[source_y * WALLPAPER_IMAGE_WIDTH + source_x];
        uint32_t red = ((pixel >> 11) & 31u) * 255u / 31u;
        uint32_t green = ((pixel >> 5) & 63u) * 255u / 63u;
        uint32_t blue = (pixel & 31u) * 255u / 31u;
        return (red << 16) | (green << 8) | blue;
    }
#else
    uint32_t color = wallpaper_color(y);
    int cx = (int)fb.width * 2 / 3;
    int cy = (int)fb.height / 3;
    int dx = x - cx, dy = y - cy;
    int ax = x - (int)fb.width / 5;
    int ay = y - (int)fb.height * 4 / 5;
    int d1 = (dx * dx) / 2 + (dy * dy);
    int d2 = (ax * ax) / 3 + (ay * ay);
    int blue_glow = d1 < 260000 ? (260000 - d1) / 6500 : 0;
    int violet_glow = d2 < 150000 ? (150000 - d2) / 5000 : 0;
    int red = (int)((color >> 16) & 255u) + violet_glow / 2 + blue_glow / 5;
    int green = (int)((color >> 8) & 255u) + blue_glow / 3;
    int blue = (int)(color & 255u) + blue_glow + violet_glow;
    if (red > 255) red = 255;
    if (green > 255) green = 255;
    if (blue > 255) blue = 255;
    return ((uint32_t)red << 16) | ((uint32_t)green << 8) | (uint32_t)blue;
#endif
}

/* Expand the pre-scaled RGB565 wallpaper sample into the renderer's RGB888 format. */
static uint32_t wallpaper_pixel_color(int x, int y)
{
    uint16_t pixel = wallpaper_pixels[(uint32_t)y * BLUR_MAX_WIDTH + (uint32_t)x];
    uint32_t red = ((pixel >> 11) & 31u) * 255u / 31u;
    uint32_t green = ((pixel >> 5) & 63u) * 255u / 63u;
    uint32_t blue = (pixel & 31u) * 255u / 31u;
    return (red << 16) | (green << 8) | blue;
}

/* Precompute a wider 5x5 frosted backdrop once; pointer movement never blurs. */
static void build_blurred_wallpaper(void)
{
    uint32_t x, y;

    /* Resolve/crop the wallpaper once so blur and glass sampling stay cheap. */
    for (y = 0; y < fb.height; ++y) {
        for (x = 0; x < fb.width; ++x) {
            uint32_t color = generate_wallpaper_pixel_color((int)x, (int)y);
            uint16_t red = (uint16_t)((color >> 19) & 31u);
            uint16_t green = (uint16_t)((color >> 10) & 63u);
            uint16_t blue = (uint16_t)((color >> 3) & 31u);
            wallpaper_pixels[y * BLUR_MAX_WIDTH + x] =
                (uint16_t)((red << 11) | (green << 5) | blue);
        }
    }

    for (y = 0; y < fb.height; ++y) {
        for (x = 0; x < fb.width; ++x) {
            uint32_t sum_r = 0, sum_g = 0, sum_b = 0;
            int ox, oy;
            for (oy = -2; oy <= 2; ++oy) {
                int sy = (int)y + oy;
                if (sy < 0) sy = 0;
                if (sy >= (int)fb.height) sy = (int)fb.height - 1;
                for (ox = -2; ox <= 2; ++ox) {
                    int sx = (int)x + ox;
                    uint32_t color;
                    if (sx < 0) sx = 0;
                    if (sx >= (int)fb.width) sx = (int)fb.width - 1;
                    color = wallpaper_pixel_color(sx, sy);
                    sum_r += (color >> 16) & 0xFFu;
                    sum_g += (color >> 8) & 0xFFu;
                    sum_b += color & 0xFFu;
                }
            }
            blurred_wallpaper[y * BLUR_MAX_WIDTH + x] =
                ((sum_r / 25u) << 16) | ((sum_g / 25u) << 8) | (sum_b / 25u);
        }
    }
}

static void draw_wallpaper(void)
{
    uint32_t x, y;
    for (y = 0; y < fb.height; ++y)
        for (x = 0; x < fb.width; ++x)
            put_pixel(x, y, wallpaper_pixel_color((int)x, (int)y));
}

static uint32_t read_framebuffer_rgb(uint32_t x, uint32_t y);

/* Blend a tint over a pre-blurred wallpaper sample. */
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

static int inside_rounded_rect(int px, int py, int x, int y,
                               int width, int height, int radius)
{
    int dx = 0, dy = 0;
    /* The caller may test border pixels outside the inset rectangle. */
    if (px < x || py < y || px >= x + width || py >= y + height)
        return 0;
    if (radius <= 0) return 1;
    if (px < x + radius && py < y + radius) {
        dx = x + radius - 1 - px; dy = y + radius - 1 - py;
    } else if (px >= x + width - radius && py < y + radius) {
        dx = px - (x + width - radius); dy = y + radius - 1 - py;
    } else if (px < x + radius && py >= y + height - radius) {
        dx = x + radius - 1 - px; dy = py - (y + height - radius);
    } else if (px >= x + width - radius && py >= y + height - radius) {
        dx = px - (x + width - radius); dy = py - (y + height - radius);
    } else {
        return 1;
    }
    return dx * dx + dy * dy <= radius * radius;
}

/* Test a quarter-pixel sample against a rounded rectangle's true curve. */
static int rounded_sample_inside(int sx4, int sy4, int x, int y,
                                 int width, int height, int radius)
{
    int left = x * 4, top = y * 4;
    int right = (x + width) * 4, bottom = (y + height) * 4;
    int cx = sx4, cy = sy4, dx = 0, dy = 0;
    int r4 = radius * 4;
    if (cx < left || cy < top || cx >= right || cy >= bottom)
        return 0;
    if (radius <= 0)
        return 1;
    if (cx < left + r4 && cy < top + r4) {
        dx = left + r4 - cx; dy = top + r4 - cy;
    } else if (cx >= right - r4 && cy < top + r4) {
        dx = cx - (right - r4); dy = top + r4 - cy;
    } else if (cx < left + r4 && cy >= bottom - r4) {
        dx = left + r4 - cx; dy = cy - (bottom - r4);
    } else if (cx >= right - r4 && cy >= bottom - r4) {
        dx = cx - (right - r4); dy = cy - (bottom - r4);
    } else {
        return 1;
    }
    return dx * dx + dy * dy <= r4 * r4;
}

/* 4x4 coverage sampling gives rounded panels genuinely soft pixel edges. */
static void rounded_fill_rect(int x, int y, int width, int height,
                              int radius, uint32_t rgb)
{
    int px, py;
    if (width <= 0 || height <= 0) return;
    for (py = y; py < y + height; ++py) {
        for (px = x; px < x + width; ++px) {
            int sx, sy, covered = 0;
            uint8_t alpha;
            for (sy = 0; sy < 4; ++sy)
                for (sx = 0; sx < 4; ++sx)
                    covered += rounded_sample_inside(px * 4 + sx,
                        py * 4 + sy, x, y, width, height, radius);
            if (covered) {
                alpha = (uint8_t)((covered * 255) / 16);
                if (alpha == 255)
                    put_pixel((uint32_t)px, (uint32_t)py, rgb);
                else {
                    uint32_t base = read_framebuffer_rgb((uint32_t)px, (uint32_t)py);
                    put_pixel((uint32_t)px, (uint32_t)py, blend_rgb(base, rgb, alpha));
                }
            }
        }
    }
}

static void rounded_outline(int x, int y, int width, int height,
                            int radius, int thickness, uint32_t rgb)
{
    int px, py;
    if (width <= 0 || height <= 0 || thickness <= 0) return;
    for (py = y; py < y + height; ++py) {
        for (px = x; px < x + width; ++px) {
            int outer = inside_rounded_rect(px, py, x, y, width, height, radius);
            int inner = inside_rounded_rect(px, py, x + thickness, y + thickness,
                                            width - 2 * thickness,
                                            height - 2 * thickness,
                                            radius > thickness ? radius - thickness : 0);
            if (outer && !inner)
                put_pixel((uint32_t)px, (uint32_t)py, rgb);
        }
    }
}

/*
 * Lightweight Liquid Glass surface:
 * - samples a subtly displaced, pre-blurred backdrop for lens refraction;
 * - layers a cool translucent body over the backdrop;
 * - adds a broad specular wash and narrow edge reflections.
 * All backdrop work is read-only and happens only when a surface is painted.
 */
/*
 * Lightweight Liquid Glass surface:
 * - samples the pre-blurred backdrop through a curved, edge-weighted lens;
 * - uses a restrained translucent body so wallpaper colors still show through;
 * - adds broad environmental reflections, Fresnel-like edge light and a lower rim.
 * This paints only the requested pane. It never rebuilds the blur or desktop.
 */
static void glass_rect_rounded(int x, int y, int width, int height,
                               uint32_t tint, uint8_t alpha, int radius)
{
    int px, py;
    if (width <= 0 || height <= 0) return;

    for (py = y; py < y + height; ++py) {
        for (px = x; px < x + width; ++px) {
            if (px >= 0 && py >= 0 && px < (int)fb.width &&
                py < (int)fb.height &&
                inside_rounded_rect(px, py, x, y, width, height, radius)) {
                int rx = px - x;
                int ry = py - y;
                int cx = rx * 2 - width;
                int cy = ry * 2 - height;
                int span = width > height ? width : height;
                int nx, ny, radial, bend_x, bend_y, sx, sy;
                int nearest = rx;
                int edge_light, top_reflection, side_reflection;
                int glass_alpha, edge_distance, blur_strength;
                uint32_t sharp_backdrop, backdrop, surface;

                if (span < 1) span = 1;
                /* Fixed-point normalized coordinates avoid floating point in the kernel. */
                nx = cx * 128 / span;
                ny = cy * 128 / span;
                radial = (nx * nx + ny * ny) / 128;

                /* Strongest optical bend is near the rounded perimeter, not the center. */
                bend_x = (nx * radial) / 180;
                bend_y = (ny * radial) / 220;
                if (bend_x > 7) bend_x = 7;
                if (bend_x < -7) bend_x = -7;
                if (bend_y > 5) bend_y = 5;
                if (bend_y < -5) bend_y = -5;
                sx = px + bend_x;
                sy = py + bend_y;
                if (sx < 0) sx = 0;
                if (sy < 0) sy = 0;
                if (sx >= (int)fb.width) sx = (int)fb.width - 1;
                if (sy >= (int)fb.height) sy = (int)fb.height - 1;

                sharp_backdrop = wallpaper_pixel_color(sx, sy);
                backdrop = blurred_wallpaper[(uint32_t)sy * BLUR_MAX_WIDTH +
                                             (uint32_t)sx];

                /* Clear center detail; let the perimeter carry a little frost. */
                edge_distance = rx;
                if (width - 1 - rx < edge_distance)
                    edge_distance = width - 1 - rx;
                if (ry < edge_distance) edge_distance = ry;
                if (height - 1 - ry < edge_distance)
                    edge_distance = height - 1 - ry;
                blur_strength = edge_distance < 12 ? 10 + (12 - edge_distance) * 4 : 10;
                if (blur_strength > 58) blur_strength = 58;
                backdrop = blend_rgb(sharp_backdrop, backdrop, (uint8_t)blur_strength);

                {
                    int edge_gain = edge_distance < 9 ? (9 - edge_distance) * 3 : 0;
                    glass_alpha = (int)alpha / 6 + 7 - (ry * 2 / height) + edge_gain;
                }
                if (glass_alpha < 10) glass_alpha = 10;
                if (glass_alpha > 58) glass_alpha = 58;
                surface = blend_rgb(backdrop, tint, (uint8_t)glass_alpha);

                /* Large, soft reflection from an imaginary overhead light source. */
                top_reflection = 24 - (ry * 22 / height);
                if (rx < width / 2)
                    top_reflection += (width / 2 - rx) * 8 / (width + 1);
                if (top_reflection > 0)
                    surface = blend_rgb(surface, 0xE4F4FFu,
                                         (uint8_t)top_reflection);

                /* Cool blue on the left and violet on the right create layered depth. */
                side_reflection = (rx < width / 8)
                    ? (width / 8 - rx) * 11 / (width / 8 + 1) : 0;
                if (side_reflection > 0)
                    surface = blend_rgb(surface, 0xA9D9FFu,
                                         (uint8_t)side_reflection);
                if (rx > width * 3 / 4) {
                    int violet = (rx - width * 3 / 4) * 17 /
                                 (width / 4 + 1);
                    surface = blend_rgb(surface, 0xB99AFFu,
                                         (uint8_t)violet);
                }

                /* Fresnel-style rim: brighter at the top, softer along the sides. */
                if (rx < nearest) nearest = rx;
                if (width - 1 - rx < nearest) nearest = width - 1 - rx;
                if (ry < nearest) nearest = ry;
                if (height - 1 - ry < nearest) nearest = height - 1 - ry;
                edge_light = nearest == 0 ? 31 : (nearest == 1 ? 17 : 0);
                if (ry < 2 && rx > radius && rx < width - radius)
                    edge_light += ry == 0 ? 17 : 8;
                if (ry > height - 3 && rx > radius && rx < width - radius)
                    edge_light += ry == height - 1 ? 13 : 6;
                if (edge_light > 0)
                    surface = blend_rgb(surface, 0xE5F4FFu,
                                         (uint8_t)edge_light);

                /* A faint curved highlight follows the upper-left glass curvature. */
                {
                    int curve = (rx * rx) / (width * 5 + 1) + radius / 3;
                    int distance = ry - curve;
                    if (distance < 0) distance = -distance;
                    if (rx < width * 2 / 3 && distance < 2) {
                        int shine = (2 - distance) * 5;
                        surface = blend_rgb(surface, 0xF0F8FFu,
                                             (uint8_t)shine);
                    }
                }

                /* Broad, low-contrast reflection band gives the pane a second light layer. */
                {
                    int band = rx + ry / 2;
                    int target = width * 2 / 3;
                    int distance = band - target;
                    if (distance < 0) distance = -distance;
                    if (distance < 10) {
                        int shine = (10 - distance) * 2;
                        if (shine > 18) shine = 18;
                        surface = blend_rgb(surface, 0xC9E8FFu,
                                             (uint8_t)shine);
                    }
                }

                put_pixel((uint32_t)px, (uint32_t)py, surface);
            }
        }
    }
}
/* Darken the pixels beneath the offset panel silhouette to create a soft shadow. */
static void darken_rounded_rect(int x, int y, int width, int height,
                                int radius, uint8_t alpha)
{
    int px, py;
    for (py = y; py < y + height; ++py) {
        for (px = x; px < x + width; ++px) {
            if (px >= 0 && py >= 0 && px < (int)fb.width &&
                py < (int)fb.height &&
                inside_rounded_rect(px, py, x, y, width, height, radius)) {
                uint32_t base = read_framebuffer_rgb((uint32_t)px, (uint32_t)py);
                put_pixel((uint32_t)px, (uint32_t)py,
                          blend_rgb(base, 0x000000u, alpha));
            }
        }
    }
}

/* Inter Display atlas: 28x36 high-resolution glyphs with four coverage levels.
 * Decode once; the 2x source raster keeps scaled text crisp without blur.
 */
#include "font_inter.h"

static uint8_t font_inter_rle[FONT_INTER_RLE_SIZE];
static int font_inter_ready;

static int font_base64_value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a') + 26;
    if (c >= '0' && c <= '9') return (int)(c - '0') + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static void font_inter_init(void)
{
    uint32_t input = 0;
    uint32_t output = 0;
    if (font_inter_ready) return;

    while (font_inter_rle_b64[input] && output < FONT_INTER_RLE_SIZE) {
        unsigned char ca = (unsigned char)font_inter_rle_b64[input++];
        unsigned char cb = (unsigned char)font_inter_rle_b64[input++];
        unsigned char cc = (unsigned char)font_inter_rle_b64[input++];
        unsigned char cd = (unsigned char)font_inter_rle_b64[input++];
        int a = font_base64_value(ca);
        int b = font_base64_value(cb);
        int c = (cc == '=') ? 0 : font_base64_value(cc);
        int d = (cd == '=') ? 0 : font_base64_value(cd);
        uint32_t value;
        if (a < 0 || b < 0 || c < 0 || d < 0) break;
        value = ((uint32_t)a << 18) | ((uint32_t)b << 12) |
                ((uint32_t)c << 6) | (uint32_t)d;
        font_inter_rle[output++] = (uint8_t)(value >> 16);
        if (cc != '=' && output < FONT_INTER_RLE_SIZE)
            font_inter_rle[output++] = (uint8_t)(value >> 8);
        if (cd != '=' && output < FONT_INTER_RLE_SIZE)
            font_inter_rle[output++] = (uint8_t)value;
    }
    font_inter_ready = (output == FONT_INTER_RLE_SIZE);
}

static uint8_t font_glyph_index(uint8_t ch)
{
    if (ch >= 'a' && ch <= 'z') ch = (uint8_t)(ch - 'a' + 'A');
    if (ch == ' ') return 0;
    if (ch >= '0' && ch <= '9') return (uint8_t)(1 + ch - '0');
    if (ch >= 'A' && ch <= 'Z') return (uint8_t)(11 + ch - 'A');
    return 37;
}

static int font_expand_glyph(uint8_t index, uint8_t glyph[252])
{
    uint32_t pos = font_inter_offsets[index];
    uint32_t end = font_inter_offsets[index + 1];
    uint32_t pixel = 0;
    uint32_t i;
    for (i = 0; i < 252u; ++i) glyph[i] = 0;
    while (pos < end && pixel < (FONT_INTER_CELL_W * FONT_INTER_CELL_H)) {
        uint8_t run = font_inter_rle[pos++];
        uint8_t coverage = (uint8_t)(run >> 6);
        uint32_t count = (uint32_t)(run & 63u) + 1u;
        while (count-- && pixel < (FONT_INTER_CELL_W * FONT_INTER_CELL_H)) {
            uint32_t shift = 6u - ((pixel & 3u) * 2u);
            glyph[pixel >> 2] |= (uint8_t)(coverage << shift);
            ++pixel;
        }
    }
    return (pixel == (FONT_INTER_CELL_W * FONT_INTER_CELL_H));
}

static uint8_t font_glyph_pixel(const uint8_t glyph[252], int x, int y)
{
    uint32_t pixel = (uint32_t)y * FONT_INTER_CELL_W + (uint32_t)x;
    uint8_t packed = glyph[pixel >> 2];
    uint8_t coverage = (uint8_t)((packed >> (6u - ((pixel & 3u) * 2u))) & 3u);
    return (uint8_t)(coverage * 85u);
}

static uint8_t glyph_coverage(const uint8_t glyph[252], int x_fp, int y_fp)
{
    int x0 = x_fp >> 8, y0 = y_fp >> 8;
    int fx = x_fp & 255, fy = y_fp & 255;
    int x1 = x0 + 1, y1 = y0 + 1;
    int a, b, c, d, top, bottom;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 >= (int)FONT_INTER_CELL_W) x0 = (int)FONT_INTER_CELL_W - 1;
    if (y0 >= (int)FONT_INTER_CELL_H) y0 = (int)FONT_INTER_CELL_H - 1;
    if (x1 >= (int)FONT_INTER_CELL_W) x1 = (int)FONT_INTER_CELL_W - 1;
    if (y1 >= (int)FONT_INTER_CELL_H) y1 = (int)FONT_INTER_CELL_H - 1;
    a = font_glyph_pixel(glyph, x0, y0);
    b = font_glyph_pixel(glyph, x1, y0);
    c = font_glyph_pixel(glyph, x0, y1);
    d = font_glyph_pixel(glyph, x1, y1);
    top = (a * (256 - fx) + b * fx) >> 8;
    bottom = (c * (256 - fx) + d * fx) >> 8;
    return (uint8_t)((top * (256 - fy) + bottom * fy) >> 8);
}

static void draw_text(int x, int y, const char *text, uint32_t rgb, int scale)
{
    int origin_x = x;
    int glyph_width, glyph_height, advance;
    if (scale < 2) scale = 2;
    glyph_width = 7 * scale;
    glyph_height = 9 * scale;
    advance = 8 * scale;
    font_inter_init();
    if (!font_inter_ready) return;

    while (*text) {
        uint8_t ch = (uint8_t)*text++;
        uint8_t glyph[252];
        int px, py;
        if (ch == '\n') { y += glyph_height + scale; x = origin_x; continue; }
        if (!font_expand_glyph(font_glyph_index(ch), glyph)) { x += advance; continue; }
        for (py = 0; py < glyph_height; ++py) {
            for (px = 0; px < glyph_width; ++px) {
                int dx = x + px, dy = y + py;
                int source_x_fp, source_y_fp;
                uint8_t alpha;
                if (dx < 0 || dy < 0 || dx >= (int)fb.width || dy >= (int)fb.height)
                    continue;
                source_x_fp = (((px * 2 + 1) * (int)FONT_INTER_CELL_W * 128) /
                               glyph_width) - 128;
                source_y_fp = (((py * 2 + 1) * (int)FONT_INTER_CELL_H * 128) /
                               glyph_height) - 128;
                alpha = glyph_coverage(glyph, source_x_fp, source_y_fp);
                if (alpha == 255) put_pixel((uint32_t)dx, (uint32_t)dy, rgb);
                else if (alpha) {
                    uint32_t base = read_framebuffer_rgb((uint32_t)dx, (uint32_t)dy);
                    put_pixel((uint32_t)dx, (uint32_t)dy, blend_rgb(base, rgb, alpha));
                }
            }
        }
        x += advance;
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
        info->framebuffer_width > BLUR_MAX_WIDTH ||
        info->framebuffer_height > BLUR_MAX_HEIGHT ||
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

/* Draw the window's foreground over its already-rendered glass surface. */
static void draw_window_details(void)
{
    const int win_w = WINDOW_WIDTH, win_h = WINDOW_HEIGHT;
    const int win_x = window_x, win_y = window_y;

    rounded_fill_rect(win_x + 2, win_y + 2, win_w - 4, 54, 9, 0x25364Au);
    glass_rect_rounded(win_x + 2, win_y + 2, win_w - 4, 54,
                       0x40536Bu, 105, 9);
    fill_rect(win_x + 12, win_y + 64, win_w - 24, 2, 0x506B89u);
    fill_rect(win_x + 12, win_y + 67, win_w / 4, 1, 0xB6CBE4u);
    fill_rect(win_x + win_w - 34, win_y + 12, 2, 32, 0x617B98u);

    draw_hline(win_x + 12, win_y + 2, win_w - 24, 0x82B7F0u);
    draw_hline(win_x + 2, win_y + 55, win_w - 4, COLOR_MAGENTA);
    draw_hline(win_x + 12, win_y + 58, win_w - 24, 0x40536Bu);

    draw_text(win_x + 28, win_y + 10, "AETHEROS DESKTOP", COLOR_WHITE, 4);
    draw_text(win_x + 28, win_y + win_h / 4, "GRAPHICS MODE ACTIVE", COLOR_CYAN, 3);
    draw_text(win_x + 28, win_y + (win_h * 43) / 100, "ADAPTIVE FRAMEBUFFER", COLOR_WHITE, 3);
    draw_text(win_x + 28, win_y + (win_h * 57) / 100, "DRAG TITLE BAR TO MOVE", COLOR_MUTED, 3);

    fill_rect(win_x + 28, win_y + (win_h * 76) / 100, win_w / 3, 4, COLOR_CYAN);
    fill_rect(win_x + 32 + win_w / 3, win_y + (win_h * 76) / 100, win_w / 5, 4, COLOR_MAGENTA);
    fill_rect(win_x + 36 + (win_w * 8) / 15, win_y + (win_h * 76) / 100,
              win_w - (win_w * 8) / 15 - 64, 4, 0x56305Fu);
    draw_text(win_x + 28, win_y + (win_h * 86) / 100, "SYSTEM ONLINE", COLOR_CYAN, 2);
    draw_text(win_x + win_w - 170, win_y + (win_h * 86) / 100, "PIXEL GRAPHICS", COLOR_MAGENTA, 2);
}

/* Re-sample only the moving pane's frosted backdrop at its new screen position. */
static void refresh_window_glass(void)
{
    glass_rect_rounded(window_x + 2, window_y + 2,
                       WINDOW_WIDTH - 4, WINDOW_HEIGHT - 4,
                       0x202D40u, 92, 9);
    draw_window_details();
}

static void draw_window(void)
{
    const int win_w = WINDOW_WIDTH, win_h = WINDOW_HEIGHT;
    const int win_x = window_x, win_y = window_y;
    const int buffer_x = win_x - 8, buffer_y = win_y - 8;
    const int buffer_width = win_w + 16, buffer_height = win_h + 16;
    int spread, x, y;

    /* Preserve the desktop beneath transparent corners and soft shadows. */
    for (y = 0; y < buffer_height; ++y) {
        for (x = 0; x < buffer_width; ++x) {
            window_backbuffer[(uint32_t)y * WINDOW_BUFFER_WIDTH +
                              (uint32_t)x] =
                read_framebuffer_rgb((uint32_t)(buffer_x + x),
                                     (uint32_t)(buffer_y + y));
        }
    }

    /* Render every layer, including refraction and text, away from the screen. */
    active_render_buffer = window_backbuffer;
    active_render_origin_x = buffer_x;
    active_render_origin_y = buffer_y;

    for (spread = 8; spread >= 1; --spread)
        darken_rounded_rect(win_x + 7 - spread, win_y + 7 - spread,
            win_w + spread * 2, win_h + spread * 2,
            12 + spread, (uint8_t)(3 + (8 - spread) * 2));

    rounded_outline(win_x - 8, win_y - 8, win_w + 16, win_h + 16, 18, 3, 0x24364Au);
    rounded_outline(win_x - 4, win_y - 4, win_w + 8, win_h + 8, 14, 2, 0x405A75u);
    rounded_fill_rect(win_x, win_y, win_w, win_h, 11, 0x202D40u);
    rounded_fill_rect(win_x + 2, win_y + 2, win_w - 4, win_h - 4, 9, 0x1A2638u);
    refresh_window_glass();

    /* Publish the completed image in one fast framebuffer pass. */
    active_render_buffer = NULL;
    for (y = 0; y < buffer_height; ++y) {
        for (x = 0; x < buffer_width; ++x) {
            uint32_t rgb = window_backbuffer[(uint32_t)y * WINDOW_BUFFER_WIDTH +
                                             (uint32_t)x];
            put_pixel((uint32_t)(buffer_x + x), (uint32_t)(buffer_y + y), rgb);
        }
    }
}
static void draw_desktop(void)
{
    int dock_width = 360;
    int dock_x = ((int)fb.width - dock_width) / 2;
    int dock_y = TASKBAR_Y + 3;

    draw_wallpaper();

    /* Quiet floating top panel: dark glass, hairline border, restrained type. */
    glass_rect_rounded(0, 0, SCREEN_WIDTH, 48, 0x101827u, 170, 0);
    fill_rect(0, 47, SCREEN_WIDTH, 1, 0x35445Au);
    draw_text(28, 8, "AETHEROS", 0xEAF0FAu, 4);
    draw_text(204, 14, "DESKTOP", 0x9AA9BCu, 2);
    draw_text((int)fb.width - 174, 17, "SYSTEM READY", 0x9AAAC0u, 2);

    draw_window();

    /* A compact centered dock instead of a full-width arcade-style taskbar. */
    glass_rect_rounded(dock_x, dock_y, dock_width, 42, 0x111A2Bu, 190, 13);
    rounded_outline(dock_x, dock_y, dock_width, 42, 13, 1, 0x46536Au);
    rounded_fill_rect(dock_x + 8, dock_y + 6, 78, 30, 8, 0x26364Cu);
    draw_text(dock_x + 23, dock_y + 14, "MENU", 0xE7EDF8u, 2);
    fill_rect(dock_x + 98, dock_y + 10, 1, 22, 0x536078);

    /* Simple, understated app indicators and active-workspace marker. */
    rounded_fill_rect(dock_x + 116, dock_y + 11, 20, 20, 5, 0x547DA8u);
    rounded_fill_rect(dock_x + 150, dock_y + 11, 20, 20, 5, 0x7C6BA8u);
    rounded_fill_rect(dock_x + 184, dock_y + 11, 20, 20, 5, 0x4E8F91u);
    rounded_fill_rect(dock_x + 218, dock_y + 11, 20, 20, 5, 0xA17C69u);
    fill_rect(dock_x + 124, dock_y + 34, 4, 2, 0xB9D8F4u);
    draw_text(dock_x + 258, dock_y + 14, "01", 0xAAB8CCu, 2);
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

#define CURSOR_WIDTH CURSOR_W
#define CURSOR_HEIGHT CURSOR_H

/* The logical mouse position is the sprite's click hotspot. This artwork's
 * visible body begins three pixels right and one pixel below that hotspot. */
#define CURSOR_HOTSPOT_X 4
#define CURSOR_HOTSPOT_Y 1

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
    int row, col;
    int sprite_x = cursor_x - CURSOR_HOTSPOT_X;
    int sprite_y = cursor_y - CURSOR_HOTSPOT_Y;

    cursor_saved_x = sprite_x;
    cursor_saved_y = sprite_y;

    /* Save-under keeps sprite movement local: no desktop repaint or flicker. */
    for (row = 0; row < CURSOR_HEIGHT; ++row) {
        for (col = 0; col < CURSOR_WIDTH; ++col) {
            int x = sprite_x + col;
            int y = sprite_y + row;
            cursor_saved[row][col] =
                (x >= 0 && y >= 0 && x < (int)fb.width && y < (int)fb.height)
                ? read_framebuffer_rgb((uint32_t)x, (uint32_t)y) : 0;
        }
    }

    for (row = 0; row < CURSOR_HEIGHT; ++row) {
        for (col = 0; col < CURSOR_WIDTH; ++col) {
            int x = sprite_x + col;
            int y = sprite_y + row;
            uint32_t color = cursor_sprite[row][col];
            uint8_t alpha = (uint8_t)(color >> 24);
            if (alpha <= 112u) continue;

            /*
             * Keep only the narrow antialiased contour. The source sprite
             * contains a faint outer fringe; compress its alpha range so
             * the edge stays crisp instead of looking airbrushed.
             */
            alpha = (uint8_t)(((uint32_t)(alpha - 112u) * 255u) / 143u);
            if (x >= 0 && y >= 0 &&
                x < (int)fb.width && y < (int)fb.height) {
                uint32_t rgb = color & 0x00FFFFFFu;
                if (alpha == 255u)
                    put_pixel((uint32_t)x, (uint32_t)y, rgb);
                else {
                    uint32_t background = read_framebuffer_rgb((uint32_t)x, (uint32_t)y);
                    put_pixel((uint32_t)x, (uint32_t)y,
                              blend_rgb(background, rgb, alpha));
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
static void clear_desktop_rect(int x, int y, int width, int height)
{
    int row, col;
    if (width <= 0 || height <= 0)
        return;
    for (row = y; row < y + height; ++row)
        for (col = x; col < x + width; ++col)
            if (col >= 0 && row >= 0)
                put_pixel((uint32_t)col, (uint32_t)row,
                          wallpaper_pixel_color(col, row));
}

/* Copy framebuffer bytes directly: drag pixels are already in display format. */
static void copy_framebuffer_rows(int old_left, int old_top,
                                  int new_left, int new_top,
                                  int width, int height, int dx, int dy)
{
    int row;
    int bytes_per_pixel = fb.bpp / 8;
    int row_start = (dy > 0) ? height - 1 : 0;
    int row_end = (dy > 0) ? -1 : height;
    int row_step = (dy > 0) ? -1 : 1;

    for (row = row_start; row != row_end; row += row_step) {
        volatile uint8_t *src = fb.memory +
            (uint32_t)(old_top + row) * fb.pitch +
            (uint32_t)old_left * (uint32_t)bytes_per_pixel;
        volatile uint8_t *dst = fb.memory +
            (uint32_t)(new_top + row) * fb.pitch +
            (uint32_t)new_left * (uint32_t)bytes_per_pixel;

        if (fb.bpp == 32) {
            int word, words = width;
            volatile uint32_t *src32 = (volatile uint32_t *)src;
            volatile uint32_t *dst32 = (volatile uint32_t *)dst;
            /* Word copies cut the hot drag path's loop work by 4x. */
            if (dx > 0) {
                for (word = words - 1; word >= 0; --word)
                    dst32[word] = src32[word];
            } else {
                for (word = 0; word < words; ++word)
                    dst32[word] = src32[word];
            }
        } else {
            int byte, row_bytes = width * bytes_per_pixel;
            if (dx > 0) {
                for (byte = row_bytes - 1; byte >= 0; --byte)
                    dst[byte] = src[byte];
            } else {
                for (byte = 0; byte < row_bytes; ++byte)
                    dst[byte] = src[byte];
            }
        }
    }
}

/*
 * Lightweight live glass refresh for dragging. The full Liquid Glass shader
 * runs when the window is first painted; this path keeps the backdrop anchored
 * to the desktop while using fewer calculations per pixel during motion.
 */
static void refresh_window_glass_fast(void)
{
    int x, y;
    int buffer_left = window_x - 8;
    int buffer_top = window_y - 8;
    int buffer_width = WINDOW_WIDTH + 16;
    int buffer_height = WINDOW_HEIGHT + 16;
    int left = window_x + 2;
    int top = window_y + 2;
    int width = WINDOW_WIDTH - 4;
    int height = WINDOW_HEIGHT - 4;
    int span = width > height ? width : height;

    if (span < 1) return;

    /*
     * Drag refresh must use the same off-screen path as the initial draw.
     * Seed the buffer with the already-moved window/shadow pixels first.
     */
    for (y = 0; y < buffer_height; ++y) {
        for (x = 0; x < buffer_width; ++x) {
            window_backbuffer[(uint32_t)y * WINDOW_BUFFER_WIDTH +
                              (uint32_t)x] =
                read_framebuffer_rgb((uint32_t)(buffer_left + x),
                                     (uint32_t)(buffer_top + y));
        }
    }
    active_render_buffer = window_backbuffer;
    active_render_origin_x = buffer_left;
    active_render_origin_y = buffer_top;

    for (y = 0; y < height; ++y) {
        for (x = 0; x < width; ++x) {
            int edge = x;
            int bend_x, bend_y, sx, sy;
            int blur_strength, tint_alpha;
            uint32_t sharp, blurred, backdrop, surface;

            if (width - 1 - x < edge) edge = width - 1 - x;
            if (y < edge) edge = y;
            if (height - 1 - y < edge) edge = height - 1 - y;
            if (!inside_rounded_rect(left + x, top + y, left, top,
                                     width, height, 9))
                continue;

            /* A small, curved lens offset keeps refraction tied to the desktop. */
            bend_x = ((x * 2 - width) * 5) / span;
            bend_y = ((y * 2 - height) * 3) / span;
            sx = left + x + bend_x;
            sy = top + y + bend_y;
            if (sx < 0) sx = 0;
            if (sy < 0) sy = 0;
            if (sx >= (int)fb.width) sx = (int)fb.width - 1;
            if (sy >= (int)fb.height) sy = (int)fb.height - 1;

            sharp = wallpaper_pixel_color(sx, sy);
            blurred = blurred_wallpaper[(uint32_t)sy * BLUR_MAX_WIDTH +
                                        (uint32_t)sx];
            blur_strength = edge < 10 ? 12 + (10 - edge) * 3 : 12;
            if (blur_strength > 42) blur_strength = 42;
            backdrop = blend_rgb(sharp, blurred, (uint8_t)blur_strength);

            tint_alpha = edge < 8 ? 25 - edge : 15;
            surface = blend_rgb(backdrop, 0x202D40u, (uint8_t)tint_alpha);
            if (edge < 2)
                surface = blend_rgb(surface, 0xB9DFFFu,
                                    (uint8_t)(12 - edge * 4));
            put_pixel((uint32_t)(left + x), (uint32_t)(top + y), surface);
        }
    }

    /* Restore the fixed foreground after the moving backdrop is resampled. */
    draw_window_details();

    /* Publish the completed drag frame only after all glass pixels are ready. */
    active_render_buffer = NULL;
    for (y = 0; y < buffer_height; ++y) {
        for (x = 0; x < buffer_width; ++x) {
            put_pixel((uint32_t)(buffer_left + x),
                      (uint32_t)(buffer_top + y),
                      window_backbuffer[(uint32_t)y * WINDOW_BUFFER_WIDTH +
                                        (uint32_t)x]);
        }
    }
}

/*
 * Fast drag path: move the already-rendered window pixels in place and
 * repaint only the strips uncovered at the old location. No window redraw
 * or glass blending happens on each mouse packet.
 */
static void redraw_moved_window(int old_x, int old_y)
{
    int old_left = old_x - 8, old_top = old_y - 8;
    int new_left = window_x - 8, new_top = window_y - 8;
    int width = WINDOW_WIDTH + 16, height = WINDOW_HEIGHT + 16;
    int dx = new_left - old_left, dy = new_top - old_top;

    /* Window bounds keep this copy wholly inside the framebuffer. */
    copy_framebuffer_rows(old_left, old_top, new_left, new_top,
                          width, height, dx, dy);

    if (dy > 0)
        clear_desktop_rect(old_left, old_top, width, dy);
    else if (dy < 0)
        clear_desktop_rect(old_left, new_top + height, width, -dy);

    if (dx > 0)
        clear_desktop_rect(old_left, old_top, dx, height);
    else if (dx < 0)
        clear_desktop_rect(new_left + width, old_top, -dx, height);

    /* Re-sample the new desktop backdrop without a full-quality window repaint. */
    refresh_window_glass_fast();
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
    if (cursor_x > (int)SCREEN_WIDTH - CURSOR_WIDTH + CURSOR_HOTSPOT_X) cursor_x = (int)SCREEN_WIDTH - CURSOR_WIDTH + CURSOR_HOTSPOT_X;
    if (cursor_y > (int)SCREEN_HEIGHT - CURSOR_HEIGHT + CURSOR_HOTSPOT_Y) cursor_y = (int)SCREEN_HEIGHT - CURSOR_HEIGHT + CURSOR_HOTSPOT_Y;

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
        restore_mouse_cursor();
        redraw_moved_window(old_window_x, old_window_y);
    } else if (cursor_x != old_x || cursor_y != old_y) {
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

    build_blurred_wallpaper();
    serial_text("Wallpaper blur ready. Initializing PS/2 mouse...\r\n");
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
