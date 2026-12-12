#pragma once
#include <stdint.h>
#include <string.h>

/* Inclusive pixel coordinates. CO5300 windows cover pairs of rows and columns. */
typedef struct { int x1, y1, x2, y2; } display_region_t;

static inline void display_include(display_region_t *r, int x1, int y1, int x2, int y2)
{
    if (x1 < r->x1) r->x1 = x1 & ~1;
    if (y1 < r->y1) r->y1 = y1 & ~1;
    if (x2 > r->x2) r->x2 = x2 | 1;
    if (y2 > r->y2) r->y2 = y2 | 1;
}

/* Copy whole rows from the LVGL DIRECT framebuffer into a packed RGB565 DMA buffer.
   The caller provides enough space for at least one row. */
static inline size_t display_pack_rows(uint8_t *dst, size_t capacity, const uint16_t *frame,
                                       int stride, const display_region_t *r, int *y)
{
    size_t row_bytes = (r->x2 - r->x1 + 1) * sizeof(*frame);
    int rows = r->y2 - *y + 1;
    if ((size_t)rows > capacity / row_bytes) rows = (int)(capacity / row_bytes);
    const uint16_t *src = frame + *y * stride + r->x1;
    if (row_bytes == stride * sizeof(*frame)) {
        memcpy(dst, src, rows * row_bytes);
    } else {
        for (int i = 0; i < rows; ++i)
            memcpy(dst + i * row_bytes, src + i * stride, row_bytes);
    }
    *y += rows;
    return rows * row_bytes;
}
