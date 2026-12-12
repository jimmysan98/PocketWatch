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
#define ROW 76.0f          /* список: px между строками */
#define LENS_X 80
#define LENS_W 320
#define LENS_H 56

#define ROW_PX_MIN 20
#define ROW_PX_MAX 36
#define ROW_PX_STEP 2
#define ROW_SIZES ((ROW_PX_MAX - ROW_PX_MIN) / ROW_PX_STEP + 1) /* 9 уровней: вдвое быстрее сборка и меньше PSRAM */

static struct {
    lv_obj_t *watch_scr, *menu_scr, *app_scr;
    lv_obj_t *rows[24], *marker;
    lv_obj_t *bat, *bat_fill;
    bool updating;
    lv_obj_t *lens, *lens_rows[24], *lens_cursor, *chrome, *head, *scroll;
    th_cell_t scroll_cells[24];
    int tick_row;
    int open;  /* индекс приложения, -1 = нет */
    /* вертикальный список */
    float pos, drag_from, anim_from, anim_to, vy;
    float last_pos;
    int last_lo, last_n;
    bool layout_dirty;
    int32_t row_y[24];
    uint8_t row_opa[24], row_mix[24];
    int8_t  row_hid[24], lens_hid[24];
    /* ввод */
    lv_point_t press, last;
    uint32_t press_tick, last_tick;
    int64_t now;
    int tz;
    /* подгруппа игр для списка */
    int lo, n;
    const char *group;
    float saved_pos;
} sh = {.open = -1, .last_pos = -9999.0f, .layout_dirty = true};

static lv_draw_buf_t *row_mask[24][ROW_SIZES];
static bool rows_stale = true;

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
int shell_menu_style(void) { return MENU_LIST; }

const char *shell_where(void)
{
    const char *over = phone_where();
    if (over) return over;
    lv_obj_t *a = lv_screen_active();
    return a == sh.watch_scr ? "watch" : a == sh.menu_scr ? "menu" : sh.open >= 0 ? apps[sh.open].id : "?";
}

static void open_app(int i);
static void group_leave(void);
static void list_layout(void);

static void row_cache_reset(void)
{
    sh.layout_dirty = true;
    sh.last_pos = -9999.0f;
    for (int i = 0; i < 24; i++) {
        sh.row_y[i] = -9999;
        sh.row_opa[i] = 255;
        sh.row_mix[i] = 255;
        sh.row_hid[i] = -1;
        sh.lens_hid[i] = -1;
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
            float f = (float)(ROW_PX_MIN + k * ROW_PX_STEP) / big;
            int mw = (int)lroundf(w * f), mh = (int)lroundf(h * f);
            mw = mw < 1 ? 1 : mw, mh = mh < 1 ? 1 : mh;
            lv_draw_buf_t *m = row_mask[i][k] = lv_draw_buf_create(mw, mh, LV_COLOR_FORMAT_A8, 0);
            LV_ASSERT_MALLOC(m);
            shrink(base->data, base->header.stride, w, h, m->data, m->header.stride, mw, mh, f);
        }
    }
    row_cache_reset();
}

static lv_draw_buf_t *row_at(int i, float ad)
{
    int px = (int)lroundf(row_scale(ad) * ROW_PX_MAX);
    int k = (px - ROW_PX_MIN + ROW_PX_STEP / 2) / ROW_PX_STEP;
    return row_mask[i][k < 0 ? 0 : k >= ROW_SIZES ? ROW_SIZES - 1 : k];
}

static void list_layout(void)
{
    if (!sh.layout_dirty && fabsf(sh.pos - sh.last_pos) < 0.001f && sh.lo == sh.last_lo && sh.n == sh.last_n) return;
    sh.layout_dirty = false;
    sh.last_pos = sh.pos;
    sh.last_lo = sh.lo;
    sh.last_n = sh.n;

    bool terminal = TH_TERMINAL;
    float settle = fabsf(sh.pos - roundf(sh.pos));
    lv_color_t c_far = lv_color_hex(terminal ? th->mute : th->faint);
    lv_color_t c_near = lv_color_hex(th->dim);

    for (int i = 0; i < app_total; i++) {
        lv_obj_t *r = sh.rows[i], *l = sh.lens_rows[i];
        if (i < sh.lo || i >= sh.lo + sh.n) {
            if (sh.row_hid[i] != 1) { lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN); sh.row_hid[i] = 1; }
            if (sh.lens_hid[i] != 1) { lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN); sh.lens_hid[i] = 1; }
            continue;
        }
        float d = i - sh.lo - sh.pos, ad = fabsf(d);
        int8_t far = ad > (terminal ? 1.9f : 2.3f) ? 1 : 0;
        int8_t lhid = ad > 1.2f ? 1 : 0;
        if (sh.row_hid[i] != far) { lv_obj_set_flag(r, LV_OBJ_FLAG_HIDDEN, far != 0); sh.row_hid[i] = far; }
        if (sh.lens_hid[i] != lhid) { lv_obj_set_flag(l, LV_OBJ_FLAG_HIDDEN, lhid != 0); sh.lens_hid[i] = lhid; }
        if (far) continue;

        lv_draw_buf_t *m = row_at(i, ad);
        if (lv_image_get_src(r) != m) { lv_image_set_src(r, m); lv_image_set_src(l, m); }

        uint8_t mix = (uint8_t)(255 * fminf(fmaxf(ad - 1.0f, 0.0f), 1.0f));
        if ((int)abs((int)mix - (int)sh.row_mix[i]) >= 4 || sh.row_mix[i] == 255) {
            sh.row_mix[i] = mix;
            lv_obj_set_style_image_recolor(r, lv_color_mix(c_far, c_near, mix), 0);
        }

        float fade = terminal ? fminf(1.0f, fmaxf(0.0f, (1.9f - ad) * 2.0f)) : fminf(1.0f, ad);
        uint8_t opa = (uint8_t)(255 * fade);
        if ((int)abs((int)opa - (int)sh.row_opa[i]) >= 3 || opa == 0 || opa == 255) {
            sh.row_opa[i] = opa;
            lv_obj_set_style_opa(r, (lv_opa_t)opa, 0);
        }

        int32_t y = (int32_t)lroundf(d * ROW);
        if (y != sh.row_y[i]) {
            sh.row_y[i] = y;
            lv_obj_align(r, LV_ALIGN_LEFT_MID, LENS_X + 16, y);
            if (!lhid) lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, y);
        } else if (!lhid) {
            lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, y);
        }
    }

    int mid = list_middle();
    if (mid != sh.tick_row) {
        sh.tick_row = mid;
        if (lv_screen_active() == sh.menu_scr) voice_say(VOICE_TICK);
    }
    if (terminal) {
        bool hide_cur = settle > 0.02f;
        lv_obj_set_flag(sh.lens_cursor, LV_OBJ_FLAG_HIDDEN, hide_cur);
        if (!hide_cur) {
            lv_obj_update_layout(sh.lens_rows[sh.lo + mid]);
            lv_obj_align_to(sh.lens_cursor, sh.lens_rows[sh.lo + mid], LV_ALIGN_OUT_RIGHT_MID, 6, 0);
        }
        for (int i = 0; i < sh.n; i++) th_cell_set(sh.scroll, &sh.scroll_cells[i], i == mid ? th->text : th->off);
        char t[48];
        if (sh.group) lv_snprintf(t, sizeof t, "игры // %02d/%02d", mid + 1, sh.n);
        else lv_snprintf(t, sizeof t, "заряд %s // %02d/%02d", shell_battery_text(), mid + 1, sh.n);
        const char *u = th_label(t);
        if (strcmp(u, lv_label_get_text(sh.head))) lv_label_set_text(sh.head, u);
    } else {
        lv_obj_add_flag(sh.lens_cursor, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_flag(sh.marker, LV_OBJ_FLAG_HIDDEN, terminal);
}

static void snap_exec(void *var, int32_t v)
{
    (void)var;
    sh.pos = sh.anim_from + (sh.anim_to - sh.anim_from) * v / 1000.0f;
    list_layout();
}

static void snap_ms(float target, uint32_t ms)
{
    power_mgr_boost(ms + 400);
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

static void snap_to(float target) { snap_ms(target, 180); }

static void list_input(lv_event_code_t code, lv_point_t p)
{
    int dx = p.x - sh.press.x, dy = p.y - sh.press.y;
    if (code == LV_EVENT_PRESSED) {
        power_mgr_boost(1200);
        lv_anim_delete(&sh, snap_exec);
        sh.drag_from = sh.pos;
        sh.vy = 0;
    } else if (code == LV_EVENT_PRESSING) {
        power_mgr_boost(1200);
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
        if (dx > 85 && abs(dy) < dx) {
            if (sh.group) group_leave();
            else { sh.pos = (float)list_middle(); list_layout(); shell_home(); }
            return;
        }
        if (abs(dx) < 12 && abs(dy) < 12) {
            int row = (int)roundf(sh.pos + (p.y - SCR / 2) / ROW);
            if (row == list_middle() && fabsf(sh.pos - row) < 0.15f) open_app(sh.lo + row);
            else if (row >= 0 && row < sh.n) snap_to((float)row);
            return;
        }
        if (lv_tick_elaps(sh.last_tick) > 60) sh.vy = 0;
        float target = roundf(sh.pos - sh.vy * 280 / ROW);
        target = fmaxf(0, fminf(sh.n - 1, target));
        float rows = fabsf(target - sh.pos);
        snap_ms(target, (uint32_t)fminf(650, 180 + 80 * rows));
    }
}

/* ---------- the menu screen ---------- */

static void menu_input(lv_event_t *e)
{
    watch_seen();
    lv_event_code_t code = lv_event_get_code(e);
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    if (code == LV_EVENT_PRESSED) sh.press = p, sh.press_tick = lv_tick_get();
    list_input(code, p);
    sh.last = p, sh.last_tick = lv_tick_get();
}

void shell_set_menu_style(int style)
{
    (void)style;
    sh.vy = 0;
    rows_build();
    lv_obj_remove_flag(sh.lens, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_flag(sh.chrome, LV_OBJ_FLAG_HIDDEN, !TH_TERMINAL);
    lv_obj_set_flag(sh.marker, LV_OBJ_FLAG_HIDDEN, TH_TERMINAL);
    sh.pos = (float)list_middle();
    sh.tick_row = list_middle();
    row_cache_reset();
    list_layout();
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
    row_cache_reset();
    list_layout();
}

static void group_leave(void)
{
    sh.group = NULL, sh.lo = 0, sh.n = app_count;
    sh.pos = sh.saved_pos, sh.tick_row = (int)sh.saved_pos;
    chrome_build();
    row_cache_reset();
    list_layout();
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
    shell_set_menu_style(MENU_LIST);
}

/* Мгновенная смена экрана без тяжёлых 200-мс слайдов двух 466x466 буферов */
static void go(lv_obj_t *scr, bool delete_old)
{
    power_mgr_boost(600);
    lv_screen_load_anim(scr, LV_SCREEN_LOAD_ANIM_NONE, 0, 0, delete_old);
}

static void show_menu(void)
{
    list_layout();
    go(sh.menu_scr, false);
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
    if (group_owner(i)) {
        group_enter(apps[i].id, 0);
        if (lv_screen_active() != sh.menu_scr) show_menu();
        return;
    }
    power_mgr_boost(800);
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
    if (!TH_TERMINAL && !apps[i].vertical) {
        lv_obj_t *pill = lv_obj_create(sh.app_scr);
        lv_obj_remove_style_all(pill);
        lv_obj_set_size(pill, 44, 5);
        lv_obj_set_style_radius(pill, 3, 0);
        lv_obj_set_style_bg_opa(pill, LV_OPA_50, 0);
        lv_obj_set_style_bg_color(pill, lv_color_hex(th->dim), 0);
        lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 12);
    }
    go(sh.app_scr, old != NULL);
}

static void back_to_menu(void)
{
    if (sh.open < 0) return;
    const char *group = apps[sh.open].group;
    int i = sh.open;
    close_app();
    if (group) {
        int lo = i;
        while (lo > app_count && apps[lo - 1].group && !strcmp(apps[lo - 1].group, group)) lo--;
        group_enter(group, i - lo);
    }
    list_layout();
    go(sh.menu_scr, true);
}

/* ---------- navigation ---------- */

bool shell_open(const char *id)
{
    for (int i = 0; i < app_total; i++)
        if (!strcmp(apps[i].id, id)) {
            if (i < app_count) {
                if (sh.group) group_leave();
                sh.pos = (float)i;
            }
            list_layout();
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
    go(sh.watch_scr, app);
}

void shell_button(int id)
{
    bool dark = !watch_display_on();
    if (dark) {
        watch_wake();
        return;
    }
    watch_seen();
    power_mgr_boost(1200);
    if (phone_button(id)) return;
    lv_obj_t *now = lv_screen_active();
    if (now == sh.watch_scr) {
        if (id == PIP_BTN_PWR) show_menu();
        else shell_open("ai");
    } else if (now == sh.menu_scr) {
        if (id == PIP_BTN_PWR) open_app(sh.lo + list_middle());
        else if (sh.group) group_leave();
        else shell_home();
    } else if (sh.open >= 0) {
        if (!(apps[sh.open].button && apps[sh.open].button(id))) back_to_menu();
    }
}

static void from_watch(int dir)
{
    (void)dir;
    show_menu();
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

    sh.lo = 0, sh.n = app_count;
    for (int i = 0; i < app_total; i++) {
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
    restyle_menu();
    apps_init();
}
