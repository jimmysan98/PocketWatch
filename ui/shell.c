#include "shell.h"
#include "board.h"
#include "doodle.h"
#include "phone.h"
#include "watch.h"
#include "theme.h"
#include "voice.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SCR 466
#define HEX_MIPS 8
#define HEX_SPACING 118.0f /* расстояние между центрами соседей в сотах */
#define HEX_ICON 112.0f    /* размер центральной иконки */
#define HEX_R 196.0f       /* радиус уменьшения к краю круга */
#define CAR_SPACING 142.0f /* карусель: px между центрами */
#define CAR_Y 196
#define ROW 76.0f          /* список: px между строками */
#define LENS_X 80
#define LENS_W 320
#define LENS_H 56

static const uint8_t mip_sz[HEX_MIPS] = {112, 100, 88, 76, 64, 52, 42, 32};

static struct {
    lv_obj_t *watch_scr, *menu_scr, *app_scr, *name_box, *name;
    lv_obj_t *icons[24], *rows[24], *marker;
    lv_obj_t *bat, *bat_fill;
    bool updating;
    lv_obj_t *lens, *lens_rows[24], *lens_cursor, *chrome, *head, *scroll;
    th_cell_t scroll_cells[24];
    int tick_row;
    lv_draw_buf_t *mips[ICON_COUNT][HEX_MIPS];
    int open;  /* индекс приложения, -1 = нет */
    int style; /* MENU_* */
    /* карусель и список */
    float pos, drag_from, anim_from, anim_to;
    /* соты и кэш состояния для минимальных перерисовок */
    float hx[24], hy[24], pan_x, pan_y, vx, vy, min_x, max_x, min_y, max_y;
    int32_t hx_px[24], hx_py[24];
    int8_t  hx_mip[24];
    bool    hx_hid[24], snapping;
    int     hx_focus;
    lv_opa_t hx_opa;
    lv_timer_t *glide;
    uint32_t last_empty_tap;
    /* ввод */
    lv_point_t press, last;
    uint32_t press_tick, last_tick;
    int64_t now;
    int tz;
    /* подгруппа игр для списка */
    int lo, n;
    const char *group;
    float saved_pos;
} sh = {.open = -1, .style = MENU_HONEYCOMB, .hx_focus = -1, .hx_opa = 255};

/* Билинейное уменьшение straight ARGB8888 спрайта с весом альфы (без тёмной каймы на краях) */
static void shrink_argb(const uint32_t *src, int sw, int sh_px, uint32_t *dst, int dw, int dh)
{
    for (int y = 0; y < dh; y++) {
        float sy = ((y + 0.5f) * sh_px / dh) - 0.5f;
        int y0 = (int)floorf(sy), y1 = y0 + 1;
        float fy = sy - y0;
        if (y0 < 0) y0 = 0;
        if (y1 >= sh_px) y1 = sh_px - 1;
        const uint32_t *r0 = src + y0 * sw;
        const uint32_t *r1 = src + y1 * sw;
        for (int x = 0; x < dw; x++) {
            float sx = ((x + 0.5f) * sw / dw) - 0.5f;
            int x0 = (int)floorf(sx), x1 = x0 + 1;
            float fx = sx - x0;
            if (x0 < 0) x0 = 0;
            if (x1 >= sw) x1 = sw - 1;
            uint32_t c00 = r0[x0], c10 = r0[x1], c01 = r1[x0], c11 = r1[x1];
            float w00 = (1.0f - fx) * (1.0f - fy), w10 = fx * (1.0f - fy);
            float w01 = (1.0f - fx) * fy, w11 = fx * fy;
            float a00 = (c00 >> 24) * w00, a10 = (c10 >> 24) * w10;
            float a01 = (c01 >> 24) * w01, a11 = (c11 >> 24) * w11;
            float oa = a00 + a10 + a01 + a11;
            if (oa < 1.0f) { dst[y * dw + x] = 0; continue; }
            float sr = ((c00 >> 16 & 255) * a00 + (c10 >> 16 & 255) * a10 + (c01 >> 16 & 255) * a01 + (c11 >> 16 & 255) * a11) / oa;
            float sg = ((c00 >> 8 & 255)  * a00 + (c10 >> 8 & 255)  * a10 + (c01 >> 8 & 255)  * a01 + (c11 >> 8 & 255)  * a11) / oa;
            float sb = ((c00 & 255)       * a00 + (c10 & 255)       * a10 + (c01 & 255)       * a01 + (c11 & 255)       * a11) / oa;
            uint32_t ai = (uint32_t)(oa + 0.5f); if (ai > 255) ai = 255;
            uint32_t ri = (uint32_t)(sr + 0.5f); if (ri > 255) ri = 255;
            uint32_t gi = (uint32_t)(sg + 0.5f); if (gi > 255) gi = 255;
            uint32_t bi = (uint32_t)(sb + 0.5f); if (bi > 255) bi = 255;
            dst[y * dw + x] = (ai << 24) | (ri << 16) | (gi << 8) | bi;
        }
    }
}

static bool icons_stale = true;
static void mips_free(void)
{
    for (int i = 0; i < app_count; i++) lv_image_set_src(sh.icons[i], NULL);
    for (int ic = 0; ic < ICON_COUNT; ic++) {
        for (int m = 0; m < HEX_MIPS; m++) {
            if (sh.mips[ic][m]) lv_draw_buf_destroy(sh.mips[ic][m]), sh.mips[ic][m] = NULL;
        }
    }
    icons_stale = true;
}

static void icons_build(void)
{
    if (!icons_stale) return;
    icons_stale = false;
    int style = th->icons == ICONS_GLASS ? ICON_STYLE_GLASS : th->icons == ICONS_BLOCKS ? ICON_STYLE_BLOCKS : ICON_STYLE_OUTLINE;
    int s0 = mip_sz[0];
    for (int i = 0; i < app_count; i++) {
        int ic = apps[i].icon;
        if (!sh.mips[ic][0]) {
            sh.mips[ic][0] = lv_draw_buf_create(s0, s0, LV_COLOR_FORMAT_ARGB8888, 0);
            LV_ASSERT_MALLOC(sh.mips[ic][0]);
        }
        uint32_t disc = style == ICON_STYLE_GLASS ? apps[i].color : th->panel;
        doodle_icon(ic, style, disc, th->text, th->faint, (uint32_t *)sh.mips[ic][0]->data, s0, s0);
        for (int m = 1; m < HEX_MIPS; m++) {
            int sz = mip_sz[m];
            if (!sh.mips[ic][m]) {
                sh.mips[ic][m] = lv_draw_buf_create(sz, sz, LV_COLOR_FORMAT_ARGB8888, 0);
                LV_ASSERT_MALLOC(sh.mips[ic][m]);
            }
            shrink_argb((const uint32_t *)sh.mips[ic][0]->data, s0, s0, (uint32_t *)sh.mips[ic][m]->data, sz, sz);
        }
        sh.hx_mip[i] = -1;
        sh.hx_hid[i] = false;
        lv_obj_invalidate(sh.icons[i]);
    }
}

lv_draw_buf_t *shell_icon(int icon)
{
    if (icon < 0 || icon >= ICON_COUNT) icon = 0;
    if (!sh.mips[icon][0]) {
        int s0 = mip_sz[0];
        sh.mips[icon][0] = lv_draw_buf_create(s0, s0, LV_COLOR_FORMAT_ARGB8888, 0);
        LV_ASSERT_MALLOC(sh.mips[icon][0]);
        int style = th->icons == ICONS_GLASS ? ICON_STYLE_GLASS : th->icons == ICONS_BLOCKS ? ICON_STYLE_BLOCKS : ICON_STYLE_OUTLINE;
        doodle_icon(icon, style, th->panel, th->text, th->faint, (uint32_t *)sh.mips[icon][0]->data, s0, s0);
    }
    return sh.mips[icon][0];
}

int64_t shell_local_time(void) { return sh.now + (int64_t)sh.tz * 60; }

static struct { int pct; bool charging; } bat = {-1, false};
static void bat_show(void)
{
    if (!sh.bat) return;
    lv_obj_set_flag(sh.bat, LV_OBJ_FLAG_HIDDEN, bat.pct < 0);
    if (bat.pct < 0) return;
    uint32_t c = bat.pct < 20 ? 0xFF453A : bat.pct < 50 ? 0xFF9F0A : 0x34C759;
    lv_obj_set_width(sh.bat_fill, 2 + 26 * bat.pct / 100);
    lv_obj_set_style_bg_color(sh.bat_fill, lv_color_hex(c), 0);
}
void shell_battery(int percent, bool charging)
{
    bool changed = percent != bat.pct;
    bat.pct = percent, bat.charging = charging, watch_battery(percent, charging);
    if (changed) bat_show();
}
int shell_battery_level(bool *charging)
{
    if (charging) *charging = bat.charging;
    return bat.pct;
}
const char *shell_battery_text(void)
{
    static char t[8];
    if (bat.pct < 0) return "--";
    lv_snprintf(t, sizeof t, "%d%%%s", bat.pct, bat.charging ? "+" : "");
    return t;
}
int shell_menu_style(void) { return sh.style; }

const char *shell_where(void)
{
    const char *over = phone_where();
    if (over) return over;
    lv_obj_t *a = lv_screen_active();
    return a == sh.watch_scr ? "watch" : a == sh.menu_scr ? "menu" : sh.open >= 0 ? apps[sh.open].id : "?";
}

static void open_app(int i);
static void group_leave(void);

/* ---------- carousel ---------- */

static float wrap(float d) { return d - app_count * roundf(d / app_count); }
static int car_middle(void) { return ((int)roundf(sh.pos) % app_count + app_count) % app_count; }

static void car_layout(void)
{
    for (int i = 0; i < app_count; i++) {
        float d = wrap(i - sh.pos), ad = fabsf(d);
        lv_obj_t *img = sh.icons[i];
        if (ad > 1.9f) { lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN); continue; }
        lv_obj_remove_flag(img, LV_OBJ_FLAG_HIDDEN);
        int sz = mip_sz[0];
        if (lv_image_get_src(img) != sh.mips[apps[i].icon][0]) {
            lv_image_set_src(img, sh.mips[apps[i].icon][0]);
            lv_image_set_pivot(img, sz / 2, sz / 2);
        }
        lv_obj_set_pos(img, (int32_t)(SCR / 2 + d * CAR_SPACING - sz / 2), (int32_t)(CAR_Y + d * d * 26 - sz / 2));
        lv_image_set_scale(img, (uint32_t)(256 * (1 - fminf(ad, 2) * 0.32f)));
        lv_obj_set_style_opa(img, (lv_opa_t)(255 * (1 - fminf(ad, 1.5f) * 0.45f)), 0);
    }
    lv_label_set_text(sh.name, th_label(apps[car_middle()].name));
    lv_obj_set_style_opa(sh.name_box, (lv_opa_t)(255 * fmaxf(0, 1 - 2.5f * fabsf(sh.pos - roundf(sh.pos)))), 0);
}

static void layout(void);

static void snap_exec(void *var, int32_t v)
{
    (void)var;
    sh.pos = sh.anim_from + (sh.anim_to - sh.anim_from) * v / 1000.0f;
    layout();
}

static void snap_ms(float target, uint32_t ms)
{
    sh.anim_from = sh.pos;
    sh.anim_to = target;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &sh);
    lv_anim_set_exec_cb(&a, snap_exec);
    lv_anim_set_values(&a, 0, 1000);
    lv_anim_set_duration(&a, ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static void snap_to(float target) { snap_ms(target, 260); }

static void car_input(lv_event_code_t code, lv_point_t p)
{
    int dx = p.x - sh.press.x, dy = p.y - sh.press.y;
    if (code == LV_EVENT_PRESSED) {
        lv_anim_delete(&sh, snap_exec);
        sh.drag_from = sh.pos;
    } else if (code == LV_EVENT_PRESSING) {
        if (abs(dx) > abs(dy)) { sh.pos = sh.drag_from - dx / CAR_SPACING; car_layout(); }
    } else if (code == LV_EVENT_RELEASED) {
        uint32_t ms = lv_tick_elaps(sh.press_tick);
        if (dy > 70 && abs(dx) < dy) { snap_to(roundf(sh.drag_from)); shell_home(); return; }
        if (abs(dx) < 12 && abs(dy) < 12) {
            if (hypotf(p.x - SCR / 2, p.y - CAR_Y) < 70) open_app(car_middle());
            else snap_to(roundf(sh.pos) + (p.x > SCR / 2 ? 1 : -1));
            return;
        }
        float target = roundf(sh.pos);
        if (ms < 300 && abs(dx) > 40 && target == roundf(sh.drag_from)) target -= dx > 0 ? 1 : -1;
        snap_to(target);
    }
}

/* ---------- honeycomb: быстрые 1:1 mip-спрайты (LV_SCALE_NONE = без sw transform) ---------- */

static float hex_place(int i, float *x, float *y)
{
    float px = sh.hx[i] + sh.pan_x, py = sh.hy[i] + sh.pan_y, d = hypotf(px, py), t = d / HEX_R;
    float edge = fmaxf(0, t - 0.45f);
    float pull = 1 - 0.22f * edge;
    *x = px * pull, *y = py * pull;
    return fmaxf(0, 1 - edge * 0.92f);
}

static int hex_focus(void)
{
    int best = 0;
    float bd = 1e9f;
    for (int i = 0; i < app_count; i++) {
        float d = hypotf(sh.hx[i] + sh.pan_x, sh.hy[i] + sh.pan_y);
        if (d < bd) bd = d, best = i;
    }
    return best;
}

static void hex_layout(void)
{
    for (int i = 0; i < app_count; i++) {
        float x, y, k = hex_place(i, &x, &y);
        lv_obj_t *img = sh.icons[i];
        int target_px = (int)lroundf(HEX_ICON * k);
        int m = -1;
        if (k >= 0.14f && target_px >= 20) {
            int best_d = 999;
            for (int j = 0; j < HEX_MIPS; j++) {
                int df = abs((int)mip_sz[j] - target_px);
                if (df < best_d) { best_d = df; m = j; }
            }
        }
        if (m < 0) {
            if (!sh.hx_hid[i]) { lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN); sh.hx_hid[i] = true; }
            continue;
        }
        if (sh.hx_hid[i]) { lv_obj_remove_flag(img, LV_OBJ_FLAG_HIDDEN); sh.hx_hid[i] = false; }
        if (sh.hx_mip[i] != m) {
            sh.hx_mip[i] = (int8_t)m;
            lv_image_set_src(img, sh.mips[apps[i].icon][m]);
            lv_image_set_scale(img, LV_SCALE_NONE);
        }
        int sz = mip_sz[m];
        int32_t px_x = (int32_t)lroundf(SCR / 2.0f + x - sz * 0.5f);
        int32_t px_y = (int32_t)lroundf(SCR / 2.0f + y - sz * 0.5f);
        if (px_x != sh.hx_px[i] || px_y != sh.hx_py[i]) {
            sh.hx_px[i] = px_x; sh.hx_py[i] = px_y;
            lv_obj_set_pos(img, px_x, px_y);
        }
    }
    int f = hex_focus();
    if (f != sh.hx_focus) {
        sh.hx_focus = f;
        lv_label_set_text(sh.name, th_label(apps[f].name));
    }
    float d = hypotf(sh.hx[f] + sh.pan_x, sh.hy[f] + sh.pan_y);
    lv_opa_t op = (lv_opa_t)(255 * fmaxf(0, 1 - d / 55.0f));
    if (op != sh.hx_opa) {
        sh.hx_opa = op;
        lv_obj_set_style_opa(sh.name_box, op, 0);
    }
}

static void hex_clamp(void)
{
    sh.pan_x = fmaxf(-sh.max_x, fminf(-sh.min_x, sh.pan_x));
    sh.pan_y = fmaxf(-sh.max_y, fminf(-sh.min_y, sh.pan_y));
}

static void hex_glide(lv_timer_t *t)
{
    (void)t;
    if (lv_screen_active() != sh.menu_scr || sh.style != MENU_HONEYCOMB) {
        sh.vx = sh.vy = 0; sh.snapping = false;
        lv_timer_pause(sh.glide);
        return;
    }
    power_mgr_boost(200);
    if (!sh.snapping) {
        sh.pan_x += sh.vx * 16.0f;
        sh.pan_y += sh.vy * 16.0f;
        sh.vx *= 0.88f;
        sh.vy *= 0.88f;
        hex_clamp();
        if (fabsf(sh.vx) < 0.04f && fabsf(sh.vy) < 0.04f) {
            sh.vx = sh.vy = 0;
            sh.snapping = true;
        }
    } else {
        int f = hex_focus();
        float dx = -sh.hx[f] - sh.pan_x, dy = -sh.hy[f] - sh.pan_y;
        sh.pan_x += dx * 0.28f;
        sh.pan_y += dy * 0.28f;
        if (fabsf(dx) < 0.6f && fabsf(dy) < 0.6f) {
            sh.pan_x = -sh.hx[f];
            sh.pan_y = -sh.hy[f];
            sh.snapping = false;
            lv_timer_pause(sh.glide);
        }
    }
    hex_layout();
}

static void hex_input(lv_event_code_t code, lv_point_t p)
{
    if (code == LV_EVENT_PRESSED) {
        sh.vx = sh.vy = 0;
        sh.snapping = false;
        lv_timer_pause(sh.glide);
    } else if (code == LV_EVENT_PRESSING) {
        power_mgr_boost(450);
        uint32_t el = lv_tick_elaps(sh.last_tick);
        float dx = p.x - sh.last.x, dy = p.y - sh.last.y;
        sh.pan_x += dx, sh.pan_y += dy;
        if (el > 0) sh.vx = 0.6f * sh.vx + 0.4f * dx / el, sh.vy = 0.6f * sh.vy + 0.4f * dy / el;
        hex_clamp();
        hex_layout();
    } else if (code == LV_EVENT_RELEASED) {
        if (abs(p.x - sh.press.x) > 12 || abs(p.y - sh.press.y) > 12) {
            if (lv_tick_elaps(sh.last_tick) > 60) sh.vx = sh.vy = 0, sh.snapping = true;
            lv_timer_resume(sh.glide);
            return;
        }
        sh.vx = sh.vy = 0;
        sh.snapping = false;
        int hit = -1;
        float best = 0;
        for (int i = 0; i < app_count; i++) {
            float x, y, k = hex_place(i, &x, &y);
            if (k > best && hypotf(p.x - SCR / 2 - x, p.y - SCR / 2 - y) < HEX_ICON / 2 * k) best = k, hit = i;
        }
        if (hit >= 0) { open_app(hit); return; }
        if (lv_tick_elaps(sh.last_empty_tap) < 400) shell_home();
        sh.last_empty_tap = lv_tick_get();
    }
}

/* ---------- vertical list ---------- */

static int list_middle(void) { return (int)fmaxf(0, fminf(sh.n - 1, roundf(sh.pos))); }
static float row_scale(float ad) { return (ad < 1 ? 36 - ad * 10 : ad < 2 ? 26 - (ad - 1) * 6 : 20) / 36.0f; }

#define SHRINK_MAX 512
static void shrink_weights(int n_out, float f, int n_in, int16_t idx[][3], uint8_t wt[][3])
{
    for (int o = 0; o < n_out; o++) {
        float a = o / f, b = (o + 1) / f;
        int t = 0;
        for (int s = (int)a; s < (int)ceilf(b) && s < n_in && t < 3; s++, t++) {
            float cover = fminf(b, s + 1) - fmaxf(a, s);
            idx[o][t] = (int16_t)s, wt[o][t] = (uint8_t)lroundf(cover * f * 255);
        }
        for (; t < 3; t++) idx[o][t] = 0, wt[o][t] = 0;
    }
}

static void shrink(const uint8_t *src, int sstride, int w, int h, uint8_t *dst, int dstride, int mw, int mh, float f)
{
    static int16_t xi[SHRINK_MAX][3], yi[SHRINK_MAX][3];
    static uint8_t xw[SHRINK_MAX][3], yw[SHRINK_MAX][3];
    if (mw > SHRINK_MAX || mh > SHRINK_MAX) return;
    shrink_weights(mw, f, w, xi, xw);
    shrink_weights(mh, f, h, yi, yw);
    for (int y = 0; y < mh; y++)
        for (int x = 0; x < mw; x++) {
            uint32_t v = 0;
            for (int j = 0; j < 3; j++) {
                const uint8_t *row = src + yi[y][j] * sstride;
                v += yw[y][j] * (uint32_t)(row[xi[x][0]] * xw[x][0] + row[xi[x][1]] * xw[x][1] + row[xi[x][2]] * xw[x][2]);
            }
            v = (v + 32512) / 65025;
            dst[y * dstride + x] = (uint8_t)(v > 255 ? 255 : v);
        }
}

#define ROW_PX_MIN 20
#define ROW_PX_MAX 36
#define ROW_SIZES (ROW_PX_MAX - ROW_PX_MIN + 1)
static lv_draw_buf_t *row_mask[24][ROW_SIZES];
static bool rows_stale = true;

static void rows_free(void)
{
    for (int i = 0; i < app_total; i++) {
        if (sh.rows[i]) lv_image_set_src(sh.rows[i], NULL);
        if (sh.lens_rows[i]) lv_image_set_src(sh.lens_rows[i], NULL);
        for (int k = 0; k < ROW_SIZES; k++) {
            if (row_mask[i][k]) lv_draw_buf_destroy(row_mask[i][k]), row_mask[i][k] = NULL;
        }
    }
    rows_stale = true;
}

static void rows_build(void)
{
    if (!rows_stale) return;
    rows_stale = false;
    static lv_obj_t *pen;
    static lv_draw_buf_t *base;
    const lv_font_t *font = th->title ? th->title : th->body;
    int h = lv_font_get_line_height(font), big = th->title ? 40 : 28;
    if (base && base->header.h != h) lv_draw_buf_destroy(base), base = NULL;
    if (!base) base = lv_draw_buf_create(SCR, h, LV_COLOR_FORMAT_A8, 0);
    LV_ASSERT_MALLOC(base);
    if (!pen) pen = lv_canvas_create(sh.menu_scr), lv_obj_add_flag(pen, LV_OBJ_FLAG_HIDDEN);
    lv_canvas_set_draw_buf(pen, base);
    for (int i = 0; i < app_total; i++) {
        char text[48];
        if (apps[i].group) lv_snprintf(text, sizeof text, "%s", apps[i].name);
        else lv_snprintf(text, sizeof text, "%02d  %s", i + 1, apps[i].name);
        const char *t = th_label(text);
        lv_point_t sz;
        lv_text_get_size(&sz, t, font, th->caps, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int isz = apps[i].group ? h : 0, ix = isz ? isz + h / 4 : 0;
        int w = ix + sz.x + 2 < SCR ? ix + sz.x + 2 : SCR;
        lv_draw_buf_clear(base, NULL);
        lv_layer_t layer;
        lv_canvas_init_layer(pen, &layer);
        lv_draw_label_dsc_t dsc;
        lv_draw_label_dsc_init(&dsc);
        dsc.font = font, dsc.text = t, dsc.letter_space = th->caps, dsc.color = lv_color_white();
        lv_area_t a = {ix, 0, w - 1, h - 1};
        lv_draw_label(&layer, &dsc, &a);
        lv_canvas_finish_layer(pen, &layer);
        if (isz) doodle_icon_mask(apps[i].icon, base->data + (h - isz) / 2 * base->header.stride, (int)base->header.stride, isz);
        for (int k = 0; k < ROW_SIZES; k++) {
            if (row_mask[i][k]) lv_draw_buf_destroy(row_mask[i][k]);
            float f = (float)(ROW_PX_MIN + k) / big;
            int mw = (int)lroundf(w * f), mh = (int)lroundf(h * f);
            mw = mw < 1 ? 1 : mw, mh = mh < 1 ? 1 : mh;
            lv_draw_buf_t *m = row_mask[i][k] = lv_draw_buf_create(mw, mh, LV_COLOR_FORMAT_A8, 0);
            LV_ASSERT_MALLOC(m);
            shrink(base->data, base->header.stride, w, h, m->data, m->header.stride, mw, mh, f);
        }
    }
}

static lv_draw_buf_t *row_at(int i, float ad)
{
    int k = (int)lroundf(row_scale(ad) * ROW_PX_MAX) - ROW_PX_MIN;
    return row_mask[i][k < 0 ? 0 : k >= ROW_SIZES ? ROW_SIZES - 1 : k];
}

static void list_layout(void)
{
    bool terminal = TH_TERMINAL;
    float settle = fabsf(sh.pos - roundf(sh.pos));
    for (int i = 0; i < app_total; i++) {
        float d = i - sh.lo - sh.pos, ad = fabsf(d);
        lv_obj_t *r = sh.rows[i], *l = sh.lens_rows[i];
        if (i < sh.lo || i >= sh.lo + sh.n) { lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN), lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN); continue; }
        bool far = ad > (TH_TERMINAL ? 1.9f : 2.3f);
        lv_obj_set_flag(r, LV_OBJ_FLAG_HIDDEN, far);
        lv_obj_set_flag(l, LV_OBJ_FLAG_HIDDEN, ad > 1.2f);
        if (far) continue;
        lv_draw_buf_t *m = row_at(i, ad);
        if (lv_image_get_src(r) != m) lv_image_set_src(r, m), lv_image_set_src(l, m);
        lv_color_t ink = lv_color_mix(lv_color_hex(terminal ? th->mute : th->faint), lv_color_hex(th->dim), (uint8_t)(255 * fminf(fmaxf(ad - 1, 0), 1)));
        lv_obj_set_style_image_recolor(r, ink, 0);
        float fade = terminal ? fminf(1, fmaxf(0, (1.9f - ad) * 2)) : fminf(1, ad);
        lv_obj_set_style_opa(r, (lv_opa_t)(255 * fade), 0);
        lv_obj_align(r, LV_ALIGN_LEFT_MID, LENS_X + 16, (int32_t)roundf(d * ROW));
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, (int32_t)roundf(d * ROW));
    }
    int mid = list_middle();
    if (mid != sh.tick_row) {
        sh.tick_row = mid;
        if (lv_screen_active() == sh.menu_scr) voice_say(VOICE_TICK);
    }
    if (terminal) {
        lv_obj_set_flag(sh.lens_cursor, LV_OBJ_FLAG_HIDDEN, settle > 0.02f);
        lv_obj_update_layout(sh.lens_rows[sh.lo + mid]);
        lv_obj_align_to(sh.lens_cursor, sh.lens_rows[sh.lo + mid], LV_ALIGN_OUT_RIGHT_MID, 6, 0);
        for (int i = 0; i < sh.n; i++) th_cell_set(sh.scroll, &sh.scroll_cells[i], i == mid ? th->text : th->off);
        char t[48];
        if (sh.group) lv_snprintf(t, sizeof t, "игры // %02d/%02d", mid + 1, sh.n);
        else lv_snprintf(t, sizeof t, "заряд %s // %02d/%02d", shell_battery_text(), mid + 1, sh.n);
        const char *u = th_label(t);
        if (strcmp(u, lv_label_get_text(sh.head))) lv_label_set_text(sh.head, u);
    } else lv_obj_add_flag(sh.lens_cursor, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_flag(sh.marker, LV_OBJ_FLAG_HIDDEN, terminal);
}

static void list_input(lv_event_code_t code, lv_point_t p)
{
    int dx = p.x - sh.press.x, dy = p.y - sh.press.y;
    if (code == LV_EVENT_PRESSED) {
        lv_anim_delete(&sh, snap_exec);
        sh.drag_from = sh.pos;
        sh.vy = 0;
    } else if (code == LV_EVENT_PRESSING) {
        uint32_t el = lv_tick_elaps(sh.last_tick);
        if (el > 0) sh.vy = 0.6f * sh.vy + 0.4f * (p.y - sh.last.y) / el;
        if (abs(dy) > abs(dx)) {
            float pos = sh.drag_from - dy / ROW, lo = 0, hi = sh.n - 1;
            if (pos < lo) pos = lo - (lo - pos) / (1 + (lo - pos) * 2);
            if (pos > hi) pos = hi + (pos - hi) / (1 + (pos - hi) * 2);
            sh.pos = pos;
            list_layout();
        }
    } else if (code == LV_EVENT_RELEASED) {
        if (dx > 90 && abs(dy) < dx) {
            if (sh.group) group_leave();
            else snap_to((float)list_middle()), shell_home();
            return;
        }
        if (abs(dx) < 12 && abs(dy) < 12) {
            int row = (int)roundf(sh.pos + (p.y - SCR / 2) / ROW);
            if (row == list_middle() && fabsf(sh.pos - row) < 0.1f) open_app(sh.lo + row);
            else if (row >= 0 && row < sh.n) snap_to((float)row);
            return;
        }
        if (lv_tick_elaps(sh.last_tick) > 60) sh.vy = 0;
        float target = roundf(sh.pos - sh.vy * 330 / ROW);
        target = fmaxf(0, fminf(sh.n - 1, target));
        float rows = fabsf(target - sh.pos);
        snap_ms(target, (uint32_t)fminf(1200, 260 + 110 * rows));
    }
}

/* ---------- the menu screen ---------- */

static void layout(void)
{
    if (sh.style == MENU_HONEYCOMB) hex_layout();
    else if (sh.style == MENU_CAROUSEL) car_layout();
    else list_layout();
}

static void menu_input(lv_event_t *e)
{
    watch_seen();
    lv_event_code_t code = lv_event_get_code(e);
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    if (code == LV_EVENT_PRESSED) sh.press = p, sh.press_tick = lv_tick_get();
    if (sh.style == MENU_HONEYCOMB) hex_input(code, p);
    else if (sh.style == MENU_CAROUSEL) car_input(code, p);
    else list_input(code, p);
    sh.last = p, sh.last_tick = lv_tick_get();
}

void shell_set_menu_style(int style)
{
    sh.style = style;
    sh.vx = sh.vy = 0;
    sh.snapping = false;
    lv_timer_pause(sh.glide);
    bool list = style == MENU_LIST;
    if (list) {
        mips_free();
        rows_build();
    } else {
        rows_free();
        icons_build();
    }
    if (!list && sh.group) sh.group = NULL, sh.lo = 0, sh.n = app_count, sh.pos = sh.saved_pos;
    for (int i = 0; i < app_total; i++) {
        if (i < app_count) {
            lv_obj_set_flag(sh.icons[i], LV_OBJ_FLAG_HIDDEN, list);
            sh.hx_hid[i] = list;
        }
        lv_obj_set_flag(sh.rows[i], LV_OBJ_FLAG_HIDDEN, !list);
    }
    lv_obj_set_flag(sh.marker, LV_OBJ_FLAG_HIDDEN, !list);
    lv_obj_set_flag(sh.lens, LV_OBJ_FLAG_HIDDEN, !list);
    lv_obj_set_flag(sh.chrome, LV_OBJ_FLAG_HIDDEN, !(list && TH_TERMINAL));
    lv_obj_set_flag(sh.name_box, LV_OBJ_FLAG_HIDDEN, list);
    lv_obj_align(sh.name_box, LV_ALIGN_TOP_MID, 0, style == MENU_HONEYCOMB ? 388 : CAR_Y + 74);
    lv_obj_set_style_text_font(sh.name, style == MENU_HONEYCOMB ? th->small : th->body, 0);
    sh.hx_focus = -1;
    if (list) sh.pos = (float)list_middle(), sh.tick_row = list_middle();
    layout();
}

static void chrome_build(void)
{
    lv_obj_clean(sh.chrome);
    if (!TH_TERMINAL) return;
    sh.head = th_header(sh.chrome, "", 40);
    th_footer(sh.chrome, sh.group ? TH_UP " открыть   " TH_DOWN " назад" : TH_UP " открыть   " TH_DOWN " часы", 392);
    int top = SCR / 2 - (sh.n * 11 - 2) / 2;
    for (int i = 0; i < sh.n; i++) sh.scroll_cells[i] = (th_cell_t){405, (int16_t)(top + i * 11), 9, 9, th->off};
    sh.scroll = th_cells(sh.chrome, sh.scroll_cells, sh.n);
}

static void group_enter(const char *id, int pos)
{
    if (!sh.group) sh.saved_pos = sh.pos;
    sh.group = id, sh.lo = -1, sh.n = 0;
    for (int i = app_count; i < app_total; i++)
        if (apps[i].group && !strcmp(apps[i].group, id)) sh.lo = sh.lo < 0 ? i : sh.lo, sh.n++;
    sh.pos = (float)pos, sh.tick_row = pos;
    chrome_build();
    layout();
}

static void group_leave(void)
{
    sh.group = NULL, sh.lo = 0, sh.n = app_count;
    sh.pos = sh.saved_pos, sh.tick_row = (int)sh.saved_pos;
    chrome_build();
    layout();
}

static bool group_owner(int i)
{
    for (int k = app_count; k < app_total; k++)
        if (apps[k].group && !strcmp(apps[k].group, apps[i].id)) return true;
    return false;
}

static void restyle_menu(void)
{
    th_screen(sh.menu_scr);
    icons_stale = true;
    rows_stale = true;
    for (int i = 0; i < app_total; i++) {
        lv_obj_set_style_image_recolor(sh.lens_rows[i], lv_color_hex(TH_TERMINAL ? th->bg : th->text), 0);
        lv_image_set_src(sh.rows[i], NULL), lv_image_set_src(sh.lens_rows[i], NULL);
    }
    lv_obj_set_style_bg_opa(sh.lens, TH_TERMINAL ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(sh.lens, lv_color_hex(th->text), 0);
    lv_obj_set_style_bg_color(sh.lens_cursor, lv_color_hex(th->bg), 0);
    chrome_build();
    lv_obj_set_style_bg_color(sh.marker, lv_color_hex(th->accent), 0);
    lv_obj_set_style_text_color(sh.name, lv_color_hex(th->text), 0);
    lv_obj_set_style_bg_color(sh.name_box, lv_color_hex(th->bg), 0);
    shell_set_menu_style(th->menu);
}

static void go(lv_obj_t *scr, lv_screen_load_anim_t anim, uint32_t ms, bool delete_old)
{
    power_mgr_boost(ms + 150);
    if (!TH_TERMINAL) { lv_screen_load_anim(scr, anim, ms, 0, delete_old); return; }
    lv_obj_t *old = lv_screen_active();
    th_wipe(scr, lv_color_to_u32(lv_obj_get_style_bg_color(scr, 0)) & 0xFFFFFF);
    if (delete_old && old != scr) lv_obj_delete_async(old);
}

static void show_menu(lv_screen_load_anim_t anim)
{
    layout();
    go(sh.menu_scr, anim, anim == LV_SCREEN_LOAD_ANIM_NONE ? 0 : 180, false);
}

/* ---------- apps ---------- */

static void back_to_menu(void);

static void app_gesture(lv_event_t *e)
{
    (void)e;
    if (sh.open >= 0 && apps[sh.open].vertical) return;
    if (lv_indev_get_gesture_dir(lv_indev_active()) == LV_DIR_BOTTOM) back_to_menu();
}

static void close_app(void)
{
    if (sh.open < 0) return;
    if (apps[sh.open].close) apps[sh.open].close();
    sh.open = -1;
}

static void open_app(int i)
{
    watch_wake();
    if (sh.style == MENU_LIST && group_owner(i)) {
        group_enter(apps[i].id, 0);
        if (lv_screen_active() != sh.menu_scr) show_menu(LV_SCREEN_LOAD_ANIM_NONE);
        return;
    }
    power_mgr_boost(600);
    lv_obj_t *old = sh.open >= 0 ? sh.app_scr : NULL;
    close_app();
    sh.open = i;
    watch_hold_awake(apps[i].awake || sh.updating);
    sh.app_scr = lv_obj_create(NULL);
    th_screen(sh.app_scr);
    lv_obj_remove_flag(sh.app_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_text_font(sh.app_scr, th->body, 0);
    lv_obj_set_style_text_color(sh.app_scr, lv_color_hex(th->text), 0);
    lv_obj_add_event_cb(sh.app_scr, app_gesture, LV_EVENT_GESTURE, NULL);
    apps[i].open(sh.app_scr);
    if (TH_TERMINAL) {
        go(sh.app_scr, LV_SCREEN_LOAD_ANIM_NONE, 0, false);
        if (old) lv_obj_delete_async(old);
        return;
    }
    if (!apps[i].vertical) {
        lv_obj_t *pill = lv_obj_create(sh.app_scr);
        lv_obj_remove_style_all(pill);
        lv_obj_set_size(pill, 44, 5);
        lv_obj_set_style_radius(pill, 3, 0);
        lv_obj_set_style_bg_opa(pill, LV_OPA_50, 0);
        lv_obj_set_style_bg_color(pill, lv_color_hex(th->dim), 0);
        lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 12);
    }
    /* В DIRECT-режиме на AMOLED FADE_IN затемняет оба экрана через чёрный #000000
       и может залипать на тяжёлых экранах (например Wi-Fi); грузим кадр сразу 100% opaque. */
    lv_screen_load_anim(sh.app_scr, LV_SCREEN_LOAD_ANIM_NONE, 0, 0, old != NULL);
}

static void back_to_menu(void)
{
    if (sh.open < 0) return;
    const char *group = apps[sh.open].group;
    if (group && sh.style != MENU_LIST) { shell_open(group); return; }
    int i = sh.open;
    close_app();
    if (group) {
        int lo = i;
        while (lo > app_count && apps[lo - 1].group && !strcmp(apps[lo - 1].group, group)) lo--;
        group_enter(group, i - lo);
    }
    layout();
    go(sh.menu_scr, LV_SCREEN_LOAD_ANIM_MOVE_BOTTOM, 220, true);
}

/* ---------- navigation ---------- */

bool shell_open(const char *id)
{
    for (int i = 0; i < app_total; i++)
        if (!strcmp(apps[i].id, id)) {
            if (i < app_count) {
                if (sh.group) group_leave();
                sh.pos = (float)i, sh.pan_x = -sh.hx[i], sh.pan_y = -sh.hy[i];
            }
            layout();
            open_app(i);
            return true;
        }
    return false;
}

void shell_set_theme(int theme)
{
    theme_select(theme);
    lv_obj_t *app = sh.open >= 0 ? sh.app_scr : NULL;
    close_app();
    restyle_menu();
    if (app) {
        lv_screen_load(sh.menu_scr);
        lv_obj_delete_async(app);
    }
}

void shell_updating(void)
{
    if (sh.updating) return;
    sh.updating = true;
    watch_wake();
    lv_obj_t *o = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, SCR, SCR);
    th_screen(o);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    th_text_at(o, th->title ? th->title : th->body, th->text, th_label("Обновление"), -1, 176);
    th_text_at(o, th->small, th->accent, th_label("Не отключай кабель"), -1, 252);
}

void shell_home(void)
{
    if (lv_screen_active() == sh.watch_scr) return;
    if (sh.group) group_leave();
    bool app = sh.open >= 0;
    close_app();
    go(sh.watch_scr, LV_SCREEN_LOAD_ANIM_MOVE_BOTTOM, 220, app);
}

void shell_button(int id)
{
    bool dark = !watch_display_on();
    if (dark) {
        watch_wake();
        return;
    }
    watch_seen();
    if (phone_button(id)) return;
    lv_obj_t *now = lv_screen_active();
    if (now == sh.watch_scr) {
        if (id == PIP_BTN_PWR) show_menu(LV_SCREEN_LOAD_ANIM_MOVE_TOP);
        else shell_open("ai");
    } else if (now == sh.menu_scr) {
        if (id == PIP_BTN_PWR) open_app(sh.style == MENU_HONEYCOMB ? hex_focus() : sh.style == MENU_LIST ? sh.lo + list_middle() : car_middle());
        else if (sh.group) group_leave();
        else shell_home();
    } else if (sh.open >= 0) {
        if (!(apps[sh.open].button && apps[sh.open].button(id))) back_to_menu();
    }
}

static void from_watch(int dir)
{
    show_menu(sh.style == MENU_HONEYCOMB ? LV_SCREEN_LOAD_ANIM_MOVE_TOP
              : dir < 0                  ? LV_SCREEN_LOAD_ANIM_MOVE_LEFT
                                         : LV_SCREEN_LOAD_ANIM_MOVE_RIGHT);
}

void shell_time(int64_t unix_s, int tz_min)
{
    sh.now = unix_s;
    sh.tz = tz_min;
    watch_time(unix_s, tz_min);
}

void shell_button_up(int id)
{
    if (sh.open >= 0 && apps[sh.open].button_up) apps[sh.open].button_up(id);
}

void shell_gyro(float gx, float gy, float gz, float dt)
{
    if (sh.open >= 0 && apps[sh.open].gyro) apps[sh.open].gyro(gx, gy, gz, dt);
}

void shell_imu(float ax, float ay, float az, float dt)
{
    bool awake = sh.open >= 0 && apps[sh.open].awake;
    watch_hold_awake(awake || sh.updating);
    if (!watch_display_on() && lv_screen_active() != sh.watch_scr && !awake && !phone_where()) shell_home();
    watch_imu(ax, ay, az, dt);
    if (sh.open >= 0 && apps[sh.open].imu) apps[sh.open].imu(ax, ay, az, dt);
}

void shell_create(void)
{
    sh.watch_scr = lv_screen_active();
    watch_create(sh.watch_scr);
    watch_on_swipe(from_watch);

    sh.menu_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(sh.menu_scr, LV_OBJ_FLAG_SCROLLABLE);

    /* соты: первое приложение по центру, остальные спиралью */
    static const int dirs[6][2] = {{1, 0}, {0, 1}, {-1, 1}, {-1, 0}, {0, -1}, {1, -1}};
    int n = 0, q = 0, r = 0;
    sh.hx[n] = sh.hy[n] = 0, n++;
    for (int ring = 1; n < app_count; ring++) {
        q = ring * dirs[4][0], r = ring * dirs[4][1];
        for (int side = 0; side < 6 && n < app_count; side++)
            for (int step = 0; step < ring && n < app_count; step++, n++) {
                sh.hx[n] = HEX_SPACING * (q + r * 0.5f), sh.hy[n] = HEX_SPACING * 0.866f * r;
                q += dirs[side][0], r += dirs[side][1];
            }
    }
    sh.min_x = sh.min_y = 1e9f, sh.max_x = sh.max_y = -1e9f;
    for (int i = 0; i < app_count; i++) {
        sh.min_x = fminf(sh.min_x, sh.hx[i]), sh.max_x = fmaxf(sh.max_x, sh.hx[i]);
        sh.min_y = fminf(sh.min_y, sh.hy[i]), sh.max_y = fmaxf(sh.max_y, sh.hy[i]);
    }
    sh.lo = 0, sh.n = app_count;
    for (int i = 0; i < app_total; i++) {
        if (i < app_count) {
            sh.icons[i] = lv_image_create(sh.menu_scr);
            sh.hx_mip[i] = -1;
            sh.hx_px[i] = sh.hx_py[i] = -9999;
        }
        sh.rows[i] = lv_image_create(sh.menu_scr);
        lv_obj_set_style_image_recolor_opa(sh.rows[i], LV_OPA_COVER, 0);
    }
    sh.lens = lv_obj_create(sh.menu_scr);
    lv_obj_remove_style_all(sh.lens);
    lv_obj_set_size(sh.lens, LENS_W, LENS_H);
    lv_obj_set_pos(sh.lens, LENS_X, (SCR - LENS_H) / 2);
    lv_obj_remove_flag(sh.lens, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < app_total; i++) {
        sh.lens_rows[i] = lv_image_create(sh.lens);
        lv_obj_set_style_image_recolor_opa(sh.lens_rows[i], LV_OPA_COVER, 0);
    }
    sh.lens_cursor = th_cursor(sh.lens, 12, 28, 0);
    sh.chrome = lv_obj_create(sh.menu_scr);
    lv_obj_remove_style_all(sh.chrome);
    lv_obj_set_size(sh.chrome, SCR, SCR);
    lv_obj_remove_flag(sh.chrome, LV_OBJ_FLAG_CLICKABLE);
    sh.marker = lv_obj_create(sh.menu_scr);
    lv_obj_remove_style_all(sh.marker);
    lv_obj_set_size(sh.marker, 14, 14);
    lv_obj_set_style_radius(sh.marker, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(sh.marker, LV_OPA_COVER, 0);
    lv_obj_align(sh.marker, LV_ALIGN_LEFT_MID, 62, 0);

    sh.name_box = lv_obj_create(sh.menu_scr);
    lv_obj_remove_style_all(sh.name_box);
    lv_obj_set_size(sh.name_box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(sh.name_box, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(sh.name_box, LV_OPA_80, 0);
    lv_obj_set_style_radius(sh.name_box, 14, 0);
    lv_obj_set_style_pad_hor(sh.name_box, 14, 0);
    lv_obj_set_style_pad_ver(sh.name_box, 4, 0);
    lv_obj_remove_flag(sh.name_box, LV_OBJ_FLAG_CLICKABLE);
    sh.name = lv_label_create(sh.name_box);
    lv_obj_center(sh.name);

    sh.bat = lv_obj_create(sh.menu_scr);
    lv_obj_remove_style_all(sh.bat);
    lv_obj_set_size(sh.bat, 38, 16);
    lv_obj_remove_flag(sh.bat, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(sh.bat, LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_t *body = lv_obj_create(sh.bat);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, 34, 16);
    lv_obj_set_style_radius(body, 4, 0);
    lv_obj_set_style_border_width(body, 2, 0);
    lv_obj_set_style_border_color(body, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_pad_all(body, 2, 0);
    sh.bat_fill = lv_obj_create(body);
    lv_obj_remove_style_all(sh.bat_fill);
    lv_obj_set_size(sh.bat_fill, 2, 8);
    lv_obj_set_style_radius(sh.bat_fill, 2, 0);
    lv_obj_set_style_bg_opa(sh.bat_fill, LV_OPA_COVER, 0);
    th_box(sh.bat, 35, 5, 3, 6, 1, 0x8E8E93);
    bat_show();
    lv_obj_add_flag(sh.menu_scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sh.menu_scr, menu_input, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(sh.menu_scr, menu_input, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(sh.menu_scr, menu_input, LV_EVENT_RELEASED, NULL);
    sh.glide = lv_timer_create(hex_glide, 16, NULL);
    lv_timer_pause(sh.glide);
    restyle_menu();
    apps_init();
}
