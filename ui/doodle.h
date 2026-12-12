/* Small procedural sprites, drawn once into ARGB8888 buffers. Pure C. */
#pragma once
#include <stdint.h>

void doodle_rain_cloud(uint32_t *px, int w, int h); /* dark rain cloud, about 170x80 */

/* App icons, about 150x150: a glass disc with a white symbol, a thin line drawing, or a mosaic of cells */
enum { ICON_STYLE_GLASS, ICON_STYLE_OUTLINE, ICON_STYLE_BLOCKS };
enum {
    ICON_AI,
    ICON_WIFI,
    ICON_WEATHER,
    ICON_CLOCK,
    ICON_STOPWATCH,
    ICON_GAME,
    ICON_THEME,
    ICON_BT,
    ICON_XO,
    ICON_EIGHT,
    ICON_DICE,
    ICON_MAZE,
    ICON_COUNT
};
void doodle_icon(int icon, int style, uint32_t color, uint32_t ink, uint32_t line, uint32_t *px, int w, int h);
void doodle_icon_mask(int icon, uint8_t *a8, int stride, int size); /* just the symbol as coverage, for a menu row */
