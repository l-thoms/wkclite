#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "graphics.h"
#include "display_control.h"
#include "string.h"
#include "font_management.h"
#include "io/filesystem.h"

// Use for prevent double-read when drawing images with shadows to improve efficiency.
// Clear automatically when commiting buffers into IRAM.
static uint8_t *image_cache = NULL;
static size_t image_cache_size = 0;
static char image_cache_name[60] = { 0 };

typedef void (*display_plot_function_t)(int screen_index, int x, int y, display_color_t color);
typedef void (*display_stripe_function_t)(int screen_index, int x, int y, display_color_t color);

void display_rect_translate(display_rect_t *rect, int x, int y)
{
    rect->x += x;
    rect->y += y;
}

void display_rect_expand(display_rect_t *rect, int x, int y)
{
    rect->x -= x;
    rect->y -= y;
    rect->width += x * 2;
    rect->height += y * 2;
}

void display_rect_union(display_rect_t *result, display_rect_t *item)
{
    int result_right = result->x + result->width;
    int item_right = item->x + item->width;
    int result_bottom = result->y + result->height;
    int item_bottom = item->y + item->height;
    if (item->x < result->x) result->x = item->x;
    if (item->y < result->y) result->y = item->y;
    if (item_right < result_right) result->width = result_right - result->x;
    else result->width = item_right - result->x;
    if (item_bottom < result_bottom) result->height = result_bottom - result->y;
    else result->height = item_bottom - result->y;
}

void display_vector_translate(display_vector_t *vector, int x, int y)
{
    vector->x += x;
    vector->y += y;
}
void display_line_translate(display_line_t *line, int x, int y)
{
    display_vector_translate((display_vector_t*)line, x, y);
    display_vector_translate((display_vector_t*)&line->x2, x, y);
}

display_vector_t display_coordinate_compensation(int x, int y, display_format_t format)
{
    if(format == DISPLAY_FORMAT_NTSC)
    {
        x = (int)roundf(x / 12.0f * 10);
        y = (int)roundf(y / 12.0f * 10);
    }
    return (display_vector_t) {.x = x, .y = y };
}

display_vector_t display_vector_compensation(display_vector_t *vector, display_format_t format)
{
    return display_coordinate_compensation(vector->x, vector->y, format);
}

display_rect_t display_rect_compensation(display_rect_t *rect, display_format_t format)
{
    display_vector_t position = display_coordinate_compensation(rect->x, rect->y,
                                                                format);
    display_vector_t size = display_coordinate_compensation(rect->width, rect->height,
                                                            format);
    return (display_rect_t) {
        .x = position.x, .y = position.y,
        .width = size.x, .height = size.y
    };
}

display_line_t display_line_compensation(display_line_t *line, display_format_t format)
{
    display_vector_t v1 = display_coordinate_compensation(line->x1, line->y1, format);
    display_vector_t v2 = display_coordinate_compensation(line->x2, line->y2, format);
    return (display_line_t) {
        .x1 = v1.x, .y1 = v1.y, .x2 = v2.x, .y2 = v2.y
    };
}

static bool ntsc_vert(int screen_index, display_orientation_t orientation)
{
    display_format_t current_format[2];
    display_control_get_formats(current_format);
    if (orientation != DISPLAY_ORIENTATION_HORIZONTAL &&
        current_format[screen_index % 2] == DISPLAY_FORMAT_NTSC)
        return true;
    else return false;
}

// ---------------------------------------------------------------------------
// Layer buffers and the low level pixel/stripe writers.
//
// Every layer stores 8 pixels in one uint16, two bits per pixel, from the most
// significant pair (pixel 0) to the least significant one (pixel 7). All row
// lengths are a multiple of 8, so a group never crosses a row end.
// The colour values must never change: the FPGA treats 0b01 as transparent and
// any other value as opaque, a different encoding would show up as a shifted
// picture.
// ---------------------------------------------------------------------------

// The XGA vertical tiled picture keeps the two halves in one buffer, 256 lines
// each, with the visible 340 pixels of every line padded to 344 pixels.
#define DISPLAY_WIDTH_XGA_VERTICAL_TILED_STRIDE 344

static inline uint16_t *display_layer_buffer(int screen_index)
{
    if (screen_index == 0) return (uint16_t*)display_control_get_primary_main_buffer();
    if (screen_index == 1) return (uint16_t*)display_control_get_secondary_main_buffer();
    if (screen_index == 2) return (uint16_t*)display_control_get_primary_overlay_buffer();
    if (screen_index == 3) return (uint16_t*)display_control_get_secondary_overlay_buffer();
    return NULL;
}

static inline void display_write_pixel(uint16_t *buffer, int pixel_index,
                                       display_color_t color)
{
    int shift = (7 - pixel_index % 8) * 2;
    uint16_t value = (uint16_t)((color & 3) << shift);
    buffer[pixel_index / 8] = (uint16_t)((buffer[pixel_index / 8] & ~(3 << shift)) |
                                         value);
}

// Fill the whole 8-pixel group containing the pixel.
static inline void display_write_stripe(uint16_t *buffer, int pixel_index,
                                        display_color_t color)
{
    buffer[pixel_index / 8] = (uint16_t)((color & 3) * 0x5555);
}

// Seperate set pixel calls to reduce branching.
// Which type of plotting function to use for victory is determined by the
// higher-level draw function.
static void display_set_pixel_pal(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_WIDTH_PAL || y < 0 || y >= DISPLAY_HEIGHT_PAL) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_pixel(buffer, y * DISPLAY_WIDTH_PAL + x, color);
}

static void display_set_pixel_pal_vert(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_HEIGHT_PAL || y < 0 || y >= DISPLAY_WIDTH_PAL) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_pixel(buffer, x * DISPLAY_WIDTH_PAL + (DISPLAY_WIDTH_PAL - 1 - y), color);
}

static void display_set_pixel_ntsc(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_WIDTH_NTSC || y < 0 || y >= DISPLAY_HEIGHT_NTSC) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_pixel(buffer, y * DISPLAY_WIDTH_PAL + x, color);
}

static void display_set_pixel_ntsc_vert(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_HEIGHT_NTSC || y < 0 || y >= DISPLAY_WIDTH_NTSC) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_pixel(buffer, x * DISPLAY_WIDTH_PAL + (DISPLAY_WIDTH_NTSC - 1 - y), color);
}

static void display_set_pixel_xga(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_WIDTH_XGA || y < 0 || y >= DISPLAY_HEIGHT_XGA) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_pixel(buffer, y * DISPLAY_WIDTH_XGA + x, color);
}

static void display_set_pixel_xga_vert(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_HEIGHT_XGA || y < 0 || y >= DISPLAY_WIDTH_XGA) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_pixel(buffer, x * DISPLAY_WIDTH_XGA + (DISPLAY_WIDTH_XGA - 1 - y), color);
}

static void display_set_pixel_xga_vert_tiled(int screen_index, int x, int y,
                                             display_color_t color)
{
    if (x < 0 || x >= DISPLAY_WIDTH_XGA_VERTICAL_TILED ||
        y < 0 || y >= DISPLAY_HEIGHT_XGA_VERTICAL_TILED) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    int row = (screen_index % 2) * DISPLAY_HEIGHT_XGA_VERTICAL_TILED + y;
    display_write_pixel(buffer, row * DISPLAY_WIDTH_XGA_VERTICAL_TILED_STRIDE + x, color);
}

// Fill stripe for 8-pixel (an uint16) group. pixel in the stripe means filling the
// whole stripe. It's useful for filling operations.

static void display_set_stripe_pal(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_WIDTH_PAL || y < 0 || y >= DISPLAY_HEIGHT_PAL) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_stripe(buffer, y * DISPLAY_WIDTH_PAL + x, color);
}

static void display_set_stripe_pal_vert(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_HEIGHT_PAL || y < 0 || y >= DISPLAY_WIDTH_PAL) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_stripe(buffer, x * DISPLAY_WIDTH_PAL + (DISPLAY_WIDTH_PAL - 1 - y), color);
}

static void display_set_stripe_ntsc(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_WIDTH_NTSC || y < 0 || y >= DISPLAY_HEIGHT_NTSC) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_stripe(buffer, y * DISPLAY_WIDTH_PAL + x, color);
}

static void display_set_stripe_ntsc_vert(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_HEIGHT_NTSC || y < 0 || y >= DISPLAY_WIDTH_NTSC) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_stripe(buffer, x * DISPLAY_WIDTH_PAL + (DISPLAY_WIDTH_NTSC - 1 - y), color);
}

static void display_set_stripe_xga(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_WIDTH_XGA || y < 0 || y >= DISPLAY_HEIGHT_XGA) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_stripe(buffer, y * DISPLAY_WIDTH_XGA + x, color);
}

static void display_set_stripe_xga_vert(int screen_index, int x, int y, display_color_t color)
{
    if (x < 0 || x >= DISPLAY_HEIGHT_XGA || y < 0 || y >= DISPLAY_WIDTH_XGA) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    display_write_stripe(buffer, x * DISPLAY_WIDTH_XGA + (DISPLAY_WIDTH_XGA - 1 - y), color);
}

static void display_set_stripe_xga_vert_tiled(int screen_index, int x, int y,
                                              display_color_t color)
{
    if (x < 0 || x >= DISPLAY_WIDTH_XGA_VERTICAL_TILED ||
        y < 0 || y >= DISPLAY_HEIGHT_XGA_VERTICAL_TILED) return;
    uint16_t *buffer = display_layer_buffer(screen_index);
    if (buffer == NULL) return;
    int row = (screen_index % 2) * DISPLAY_HEIGHT_XGA_VERTICAL_TILED + y;
    display_write_stripe(buffer, row * DISPLAY_WIDTH_XGA_VERTICAL_TILED_STRIDE + x, color);
}

// Selects the primitives for the current format and orientation. XGA keeps both
// screens in the primary buffer: non-tiled draws ignore the secondary screen,
// vertical tiled maps the two screens onto the top and bottom half.
static display_plot_function_t display_get_plot_function(int screen_index,
                                                         display_orientation_t orientation)
{
    display_format_t formats[2];
    display_control_get_formats(formats);
    if (formats[screen_index % 2] == DISPLAY_FORMAT_XGA)
    {
        if (orientation == DISPLAY_ORIENTATION_VERTICAL_TILED)
            return display_set_pixel_xga_vert_tiled;
        if (screen_index % 2 != 0) return NULL;
        if (orientation == DISPLAY_ORIENTATION_VERTICAL) return display_set_pixel_xga_vert;
        return display_set_pixel_xga;
    }
    if (orientation == DISPLAY_ORIENTATION_HORIZONTAL)
        return formats[screen_index % 2] == DISPLAY_FORMAT_NTSC ?
               display_set_pixel_ntsc : display_set_pixel_pal;
    return formats[screen_index % 2] == DISPLAY_FORMAT_NTSC ?
           display_set_pixel_ntsc_vert : display_set_pixel_pal_vert;
}

static display_stripe_function_t display_get_stripe_function(int screen_index,
                                                             display_orientation_t orientation)
{
    display_format_t formats[2];
    display_control_get_formats(formats);
    if (formats[screen_index % 2] == DISPLAY_FORMAT_XGA)
    {
        if (orientation == DISPLAY_ORIENTATION_VERTICAL_TILED)
            return display_set_stripe_xga_vert_tiled;
        if (screen_index % 2 != 0) return NULL;
        if (orientation == DISPLAY_ORIENTATION_VERTICAL) return display_set_stripe_xga_vert;
        return display_set_stripe_xga;
    }
    if (orientation == DISPLAY_ORIENTATION_HORIZONTAL)
        return formats[screen_index % 2] == DISPLAY_FORMAT_NTSC ?
               display_set_stripe_ntsc : display_set_stripe_pal;
    return formats[screen_index % 2] == DISPLAY_FORMAT_NTSC ?
           display_set_stripe_ntsc_vert : display_set_stripe_pal_vert;
}

// External interfaces remain unchanged
void display_set_pixel(int screen_index, display_orientation_t orientation, int x, int y,
                       display_color_t color)
{
    display_plot_function_t plot = display_get_plot_function(screen_index, orientation);
    if (plot) plot(screen_index, x, y, color);
}

// Merges one row segment of the main and overlay layers into the output frame.
// Groups that are completely opaque in the overlay are copied as a whole, groups
// that are completely transparent are taken from the main layer, only mixed
// groups are merged pixel by pixel.
static void display_update_span(uint16_t *buffer_main, uint16_t *buffer_overlay,
                                uint16_t *buffer, int begin, int end)
{
    int pixel_index = begin;
    while (pixel_index < end)
    {
        int group = pixel_index / 8;
        if ((pixel_index % 8) == 0 && pixel_index + 8 <= end)
        {
            uint16_t overlay = buffer_overlay[group];
            if ((overlay & 0xAAAA) == 0xAAAA)
                buffer[group] = overlay;            // every pixel is opaque
            else if (overlay == 0x5555)
                buffer[group] = buffer_main[group]; // every pixel is transparent
            else
                for (int i = 0; i < 8; i++)
                {
                    int shift = (7 - i) * 2;
                    uint16_t extract = buffer[group] & ~(3 << shift);
                    if ((overlay >> shift) & 2)
                        extract |= overlay & (3 << shift);
                    else
                        extract |= buffer_main[group] & (3 << shift);
                    buffer[group] = extract;
                }
            pixel_index += 8;
        }
        else
        {
            int shift = (7 - pixel_index % 8) * 2;
            uint16_t extract = buffer[group] & ~(3 << shift);
            if ((buffer_overlay[group] >> shift) & 2)
                extract |= buffer_overlay[group] & (3 << shift);
            else
                extract |= buffer_main[group] & (3 << shift);
            buffer[group] = extract;
            pixel_index++;
        }
    }
}

// XGA compositing is not handled here yet: the XGA frame buffers and their
// mapping belong to display_control.c, which is left untouched until the XGA
// screen controller exists (see display_common.h).
void display_update(int screen_index, display_orientation_t orientation, display_rect_t *range)
{
    display_control_record_operate_time();
    // The image cache only has to survive a shadow plus its picture
    if (image_cache)
    {
        free(image_cache);
        image_cache = NULL;
        image_cache_size = 0;
        image_cache_name[0] = '\0';
    }
    uint16_t *buffer_main, *buffer_overlay, *buffer;
    if (screen_index == 0)
    {
        buffer_main = (uint16_t*)display_control_get_primary_main_buffer();
        buffer_overlay = (uint16_t*)display_control_get_primary_overlay_buffer();
        buffer = (uint16_t*)display_control_get_primary_frame_buffer();
    }
    else
    {
        buffer_main = (uint16_t*)display_control_get_secondary_main_buffer();
        buffer_overlay = (uint16_t*)display_control_get_secondary_overlay_buffer();
        buffer = (uint16_t*)display_control_get_secondary_frame_buffer();
    }
    if (!buffer_main || !buffer_overlay || !buffer) return;
    int width, height;
    if (orientation == DISPLAY_ORIENTATION_HORIZONTAL)
    {
        width = DISPLAY_WIDTH_PAL;
        height = DISPLAY_HEIGHT_PAL;
    }
    else
    {
        width = DISPLAY_HEIGHT_PAL;
        height = ntsc_vert(screen_index, orientation) ?
                 DISPLAY_WIDTH_NTSC : DISPLAY_WIDTH_PAL;
    }
    int x0 = range->x < 0 ? 0 : range->x;
    int x1 = range->x + range->width;
    if (x1 > width) x1 = width;
    int y0 = range->y < 0 ? 0 : range->y;
    int y1 = range->y + range->height;
    if (y1 > height) y1 = height;
    if (orientation == DISPLAY_ORIENTATION_HORIZONTAL)
    {
        for (int y = y0; y < y1; y++)
            display_update_span(buffer_main, buffer_overlay, buffer,
                                y * DISPLAY_WIDTH_PAL + x0,
                                y * DISPLAY_WIDTH_PAL + x1);
    }
    else
    {
        // Rows are stored right to left, one row per logical x
        for (int x = x0; x < x1; x++)
            display_update_span(buffer_main, buffer_overlay, buffer,
                                x * DISPLAY_WIDTH_PAL + height - y1,
                                x * DISPLAY_WIDTH_PAL + height - y0);
    }
}

// Merges the complete buffer (in uint16 groups, i.e. buffer size units) instead of
// a resolution rectangle: nothing of the plane is left behind
void display_update_all(int screen_index)
{
    display_control_record_operate_time();
    if (image_cache)
    {
        free(image_cache);
        image_cache = NULL;
        image_cache_size = 0;
        image_cache_name[0] = '\0';
    }
    uint16_t *buffer_main, *buffer_overlay, *buffer;
    if (screen_index == 0)
    {
        buffer_main = (uint16_t*)display_control_get_primary_main_buffer();
        buffer_overlay = (uint16_t*)display_control_get_primary_overlay_buffer();
        buffer = (uint16_t*)display_control_get_primary_frame_buffer();
    }
    else
    {
        buffer_main = (uint16_t*)display_control_get_secondary_main_buffer();
        buffer_overlay = (uint16_t*)display_control_get_secondary_overlay_buffer();
        buffer = (uint16_t*)display_control_get_secondary_frame_buffer();
    }
    int buffer_size = display_control_get_buffer_size(screen_index);
    if (buffer_main == NULL || buffer_overlay == NULL || buffer == NULL ||
        buffer_size <= 0)
        return;
    // buffer_size bytes hold buffer_size * 4 pixels (2 bits each)
    display_update_span(buffer_main, buffer_overlay, buffer, 0, buffer_size * 4);
}

// Clears the whole main layer without going through rectangle drawing. The toast
// layer is intentionally left untouched.
void display_clear_screen(int screen_index, bool clear_all)
{
    uint8_t *main_buffer = screen_index == 0 ?
        display_control_get_primary_main_buffer() :
        display_control_get_secondary_main_buffer();
    int buffer_size = display_control_get_buffer_size(screen_index);
    if (main_buffer == NULL || buffer_size <= 0) return;
    // 0x55 repeats DISPLAY_COLOR_TRANSPARENT (0b01) over every pixel
    memset(main_buffer, 0x55, buffer_size);
    if (clear_all)
    {
        uint8_t *overlay_buffer = screen_index == 0 ?
            display_control_get_primary_overlay_buffer() :
            display_control_get_secondary_overlay_buffer();
        if (overlay_buffer != NULL && buffer_size > 0)
        {
            memset(overlay_buffer, 0x55, buffer_size);
        }
    }
    display_update_all(screen_index);
}

void display_fill_rect(int screen_index, display_orientation_t orientation, display_rect_t *rect,
                       display_color_t color)
{
    display_control_record_operate_time();
    display_plot_function_t plot = display_get_plot_function(screen_index, orientation);
    display_stripe_function_t stripe = display_get_stripe_function(screen_index, orientation);
    if (plot == NULL) return;
    int x0 = rect->x, x1 = rect->x + rect->width;
    int y0 = rect->y, y1 = rect->y + rect->height;
    if (orientation == DISPLAY_ORIENTATION_HORIZONTAL)
    {
        // Groups run along x: fill the aligned middle with stripes, the
        // unaligned ends pixel by pixel
        for (int y = y0; y < y1; y++)
        {
            int x = x0;
            for (; x < x1 && (x % 8) != 0; x++) plot(screen_index, x, y, color);
            for (; stripe != NULL && x + 8 <= x1; x += 8) stripe(screen_index, x, y, color);
            for (; x < x1; x++) plot(screen_index, x, y, color);
        }
    }
    else
    {
        // Groups run along y, from the bottom of a group upwards. Same structure
        // as the horizontal branch: unaligned head, one stripe per 8 pixels, then
        // the unaligned tail. All row lengths are a multiple of 8, so a group
        // never crosses a row end and every y with (y % 8) == 0 starts a group.
        for (int x = x0; x < x1; x++)
        {
            int y = y0;
            for (; y < y1 && (y % 8) != 0; y++) plot(screen_index, x, y, color);
            for (; stripe != NULL && y + 8 <= y1; y += 8) stripe(screen_index, x, y, color);
            for (; y < y1; y++) plot(screen_index, x, y, color);
        }
    }
}

void display_fill_ellipse(int screen_index, display_orientation_t orientation,
                          display_rect_t *rect, display_color_t color)
{
    display_control_record_operate_time();
    if(rect->width <= 2 || rect->height <= 2)
    {
        display_fill_rect(screen_index, orientation, rect, color);
        return;
    }
    display_plot_function_t plot = display_get_plot_function(screen_index, orientation);
    if (plot == NULL) return;
    float ox = rect->x + rect->width / 2.0f - 0.5f,
          oy = rect->y + rect->height / 2.0f - 0.5f;
    for(int y = rect->y; y < rect->y + rect->height; y++)
        for(int x = rect->x; x < rect->x + rect->width; x++)
        {
            float func = powf(x - ox, 2) / powf(rect->width / 2.0f, 2) +
                         powf(y - oy, 2) / powf(rect->height / 2.0f, 2);
            if(func <= 1)
                plot(screen_index, x, y, color);
        }
}

void display_fill_rounded_rect(int screen_index, display_orientation_t orientation,
                               display_rect_t *rect, display_color_t color, int corner_radius)
{
    display_rect_t c1 = { .x = rect->x, .y = rect->y,
        .width = corner_radius * 2, .height = corner_radius * 2 },
    c2 = { .x = c1.x, .y = rect->y + rect->height - corner_radius * 2,
        .width = c1.width, .height = c1.height },
    c3 = { .x = rect->x + rect->width - corner_radius * 2, .y = c1.y,
        .width = c1.width, .height = c1.height },
    c4 = { .x = c3.x, .y = c2.y, .width = c1.width, .height = c1.height },
    r1 = { .x = c1.x, .y = rect->y + corner_radius, .width = corner_radius,
        .height = rect->height - corner_radius * 2 },
    r2 = { .x = rect->x + corner_radius, .y = c1.y,
        .width = rect->width - corner_radius * 2, .height = rect->height},
    r3 = { .x = c1.x + r1.width + r2.width, .y = r1.y, .width = corner_radius,
        .height = r1.height };

    display_fill_ellipse(screen_index, orientation, &c1, color);
    display_fill_rect(screen_index, orientation, &r1, color);
    display_fill_ellipse(screen_index, orientation, &c3, color);
    display_fill_rect(screen_index, orientation, &r2, color);
    display_fill_ellipse(screen_index, orientation, &c2, color);
    display_fill_rect(screen_index, orientation, &r3, color);
    display_fill_ellipse(screen_index, orientation, &c4, color);
}

void display_draw_line(int screen_index, display_orientation_t orientation, display_line_t *line,
                       display_color_t color, int stroke)
{
    display_control_record_operate_time();
    display_rect_t bound = {
        .x = line->x1 < line->x2 ? line->x1 : line->x2,
        .y = line->y1 < line->y2 ? line->y1 : line->y2,
        .width = abs(line->x1 - line->x2),
        .height = abs(line->y1 - line->y2)
    };
    if(bound.width == 0)
        display_fill_rect(screen_index, orientation, &(display_rect_t) { .x = bound.x - stroke / 2, .y = bound.y,
            .width = stroke, .height = bound.height }, color);
    else if(bound.height == 0)
        display_fill_rect(screen_index, orientation, &(display_rect_t) { .x = bound.x, .y = bound.y - stroke / 2,
            .width = bound.width, .height = stroke }, color);
    else
    {
        display_plot_function_t plot = display_get_plot_function(screen_index, orientation);
        if (plot == NULL) return;
        float deg = atan2f(line->y2 - line->y1, line->x2 - line->x1);
        float k = tanf(deg);
        float b = line->y1 - k * line->x1;
        float comp = fminf(1 / fabsf(sinf(deg)), 1 / fabsf(cosf(deg))) * stroke;
        float length = sqrtf(powf(line->x2 - line->x1, 2) + powf(line->y2 - line->y1, 2));
        for(int y = bound.y - comp; y < bound.y + bound.height + comp; y++)
            for(int x = bound.x - comp; x < bound.x + bound.width + comp; x++)
            {
                float d = fabsf((k * x - y + b)) / sqrtf(powf(k, 2) + 1);
                float inc_ang = ((x - line->x1) * (line->x2 - line->x1) +
                                 (y - line->y1) * (line->y2 - line->y1)) /
                                 sqrtf(powf(x - line->x1, 2) + powf(y - line->y1, 2)) /
                                 length;
                if(inc_ang < 0 ||
                   sqrtf(powf(x - line->x1, 2) + powf(y - line->y1, 2)) * inc_ang > length)
                   continue;

                if(d <= stroke / 2.0f) plot(screen_index, x, y, color);
            }
    }
}

void display_draw_rect(int screen_index, display_orientation_t orientation, display_rect_t *rect,
                       display_color_t color, int stroke)
{
    display_line_t l1 = { .x1 = rect->x - stroke / 2, .y1 = rect->y,
        .x2 = rect->x + rect->width + stroke / 2, .y2 = rect->y },
    l2 = { .x1 = l1.x1, .y1 = rect->y + rect->height, .x2 = l1.x2, .y2 = rect->y + rect->height },
    l3 = { .x1 = rect->x, .y1 = rect->y - stroke / 2, .x2 = rect->x,
        .y2 = rect->y + rect->height + stroke / 2},
    l4 = { .x1 = rect->x + rect->width, .y1 = l3.y1, .x2 = rect->x + rect->width, .y2 = l3.y2 };
    if(stroke % 2 == 1) l2.x2 += 1;
    display_draw_line(screen_index, orientation, &l1, color, stroke);
    display_draw_line(screen_index, orientation, &l2, color, stroke);
    display_draw_line(screen_index, orientation, &l3, color, stroke);
    display_draw_line(screen_index, orientation, &l4, color, stroke);
}

void display_draw_ellipse(int screen_index, display_orientation_t orientation,
                          display_rect_t *rect, display_color_t color, int stroke)
{
    display_control_record_operate_time();
    display_plot_function_t plot = display_get_plot_function(screen_index, orientation);
    if (plot == NULL) return;
    float a = rect->width / 2.0f;
    float b = rect->height / 2.0f;
    float ox = rect->x + a - 0.5f;
    float oy = rect->y + b - 0.5f;
    float a2 = a * a;
    float b2 = b * b;
    float half_stroke = stroke / 2.0f;

    int start_x = (int)roundf(ox - a - half_stroke);
    int end_x = (int)roundf(ox + a + half_stroke);
    int start_y = (int)roundf(oy - b - half_stroke);
    int end_y = (int)roundf(oy + b + half_stroke);

    for (int y = start_y; y <= end_y; y++)
    {
        for (int x = start_x; x <= end_x; x++)
        {
            float dx = x - ox;
            float dy = y - oy;
            float F = (dx*dx)/a2 + (dy*dy)/b2 - 1.0f;
            float grad_x = 2 * dx / a2;
            float grad_y = 2 * dy / b2;
            float grad_len = sqrtf(grad_x*grad_x + grad_y*grad_y);

            if (grad_len < 1e-6) continue;

            float normal_dist = fabsf(F) / grad_len;
            if (normal_dist <= half_stroke)
            {
                plot(screen_index, x, y, color);
            }
        }
    }
}

void display_draw_rounded_rect(int screen_index, display_orientation_t orientation,
                               display_rect_t *rect, display_color_t color, int corner_radius,
                               int stroke)
{
    display_control_record_operate_time();
    display_plot_function_t plot = display_get_plot_function(screen_index, orientation);
    if (plot == NULL) return;
    // Draw corners
    for(int i = 0; i < 4; i++)
    {
        float ox, oy;
        display_rect_t bound = {
            .width = corner_radius + stroke / 2 + 1,
            .height = corner_radius + stroke / 2 + 1
        };
        if (i == 0)
        {
            ox = rect->x + corner_radius;
            oy = rect->y + corner_radius;
            bound.x = rect->x - stroke / 2;
            bound.y = rect->y - stroke / 2;
        }
        else if (i == 1)
        {
            ox = rect->x + rect->width - corner_radius - (stroke % 2 == 0);
            oy = rect->y + corner_radius;
            bound.x = ox;
            bound.y = rect->y - stroke / 2;
        }
        else if (i == 2)
        {
            ox = rect->x + corner_radius;
            oy = rect->y + rect->height - corner_radius - (stroke % 2 == 0);
            bound.x = rect->x - stroke / 2;
            bound.y = oy;
        }
        else
        {
            ox = rect->x + rect->width - corner_radius - (stroke % 2 == 0);
            oy = rect->y + rect->height - corner_radius - (stroke % 2 == 0);
            bound.x = ox;
            bound.y = oy;
        }
        for(int y = bound.y; y < bound.y + bound.height; y++)
            for(int x = bound.x; x < bound.x + bound.width; x++)
            {
                float r = sqrtf(powf(x - ox, 2) + powf(y - oy, 2));
                if(fabsf(r - corner_radius) <= stroke / 2.0f) plot(screen_index, x, y, color);
            }
    }
    // Draw remains
    display_line_t l1 = { .x1 = rect->x + corner_radius, .y1 = rect->y,
        .x2 = rect->x + rect->width - corner_radius, .y2 = rect->y },
    l2 = { .x1 = l1.x1, .y1 = rect->y + rect->height, .x2 = l1.x2, .y2 = rect->y + rect->height },
    l3 = { .x1 = rect->x, .y1 = rect->y + corner_radius, .x2 = rect->x,
        .y2 = rect->y + rect->height - corner_radius},
    l4 = { .x1 = rect->x + rect->width, .y1 = l3.y1, .x2 = rect->x + rect->width, .y2 = l3.y2 };
    display_draw_line(screen_index, orientation, &l1, color, stroke);
    display_draw_line(screen_index, orientation, &l2, color, stroke);
    display_draw_line(screen_index, orientation, &l3, color, stroke);
    display_draw_line(screen_index, orientation, &l4, color, stroke);
}

static int get_bit_from_buffer(uint8_t *buffer, int index)
{
    int byte_index = index / 8;
    return (buffer[byte_index] >> (index % 8)) & 1;
}

void display_draw_single_char(int screen_index, display_orientation_t orientation, int x, int y,
                              display_color_t color, display_format_t format, int code_point)
{
    display_control_record_operate_time();
    display_plot_function_t plot = display_get_plot_function(screen_index, orientation);
    if (plot == NULL) return;
    int y_offset = format == DISPLAY_FORMAT_NTSC ? -2 : 0;
    int width, start_position, page_width;
    size_t page_size;
    font_get_glyph_width(code_point, &width, &start_position, format);
    if(width <= 0) return;
    bool preloaded;
    uint8_t *page = font_get_page((uint8_t)(code_point >> 8), format, &page_size,
                                  &preloaded);
    if(page == NULL) return;
    page_width = page_size / FONT_FILE_HEIGHT;
    for(int by = 0; by < FONT_FILE_HEIGHT; by++)
        for (int bx = start_position; bx < start_position + width; bx++)
        {
            int bindex = by * page_width + bx;
            if(get_bit_from_buffer(page, bindex))
                plot(screen_index, x + bx - start_position, y + by + y_offset, color);
        }
    if(!preloaded)
        free(page);
}

void display_draw_text(int screen_index, display_orientation_t orientation, int x, int y,
                       text_position_descriptor_t *descriptor, int length,
                       display_color_t color, display_format_t format)
{
    for(int i = 0; i < length; i++)
        display_draw_single_char(screen_index, orientation, descriptor[i].x + x, descriptor[i].y + y,
            color, format, descriptor[i].utf16_char);
}

void display_draw_image(int screen_index, display_orientation_t orientation, int x, int y,
                        char *path, int source_width, display_color_t color)
{
    display_control_record_operate_time();
    // The same image is usually drawn twice (shadow plus picture), keep it
    // loaded until another image or a commit replaces it
    if (image_cache == NULL || strncmp(image_cache_name, path, sizeof(image_cache_name) - 1) != 0)
    {
        if (image_cache)
        {
            free(image_cache);
            image_cache = NULL;
            image_cache_size = 0;
        }
        image_cache_name[0] = '\0';
        if (wkc_get_file_size(path, &image_cache_size)) return;
        image_cache = (uint8_t*)heap_caps_malloc(image_cache_size, MALLOC_CAP_SPIRAM);
        if (image_cache == NULL)
        {
            image_cache_size = 0;
            return;
        }
        wkc_open(path, (char*)image_cache, image_cache_size);
        snprintf(image_cache_name, sizeof(image_cache_name), "%s", path);
    }
    display_plot_function_t plot = display_get_plot_function(screen_index, orientation);
    if (plot == NULL || image_cache == NULL) return;
    int source_height = image_cache_size * 8 / source_width;
    for(int iy = 0; iy < source_height; iy++)
        for(int ix = 0; ix < source_width; ix++)
        {
            int index = iy * source_width + ix;
            if(image_cache[index / 8] & (1 << (index % 8)))
                plot(screen_index, ix + x, iy + y, color);
        }
}

void display_get_icon(const char *name, display_format_t format,
                      bool prefer_large, char *icon, int *actual_width)
{
    if (name == NULL) return;
    if (format == DISPLAY_FORMAT_UNDEFINDED) format = DISPLAY_FORMAT_PAL;
    if (icon)
        sprintf(icon, "/data_static/images/%s_%s_%s.bin",
                name,
                prefer_large ? "large" : "small",
                format == DISPLAY_FORMAT_NTSC ? "ntsc" : "pal");
    if (actual_width != NULL)
    {
        if (format == DISPLAY_FORMAT_NTSC)
            *actual_width = prefer_large ? 40 : 20;
        else
            *actual_width = prefer_large ? 48 : 24;
    }
}

void display_get_icon_indexed(const char *name, display_format_t format,bool prefer_large,
                              int index, char *icon, int *actual_width)
{
    if(name == NULL) return;
    int name_length = strlen(name);
    int num_length = (int)ceil(log10(index + 1));
    char name_indexed[name_length + num_length + 1];
    sprintf(name_indexed, "%s_%d", name, index);
    display_get_icon(name_indexed, format, prefer_large, icon, actual_width);
}
