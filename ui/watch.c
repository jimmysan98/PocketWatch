/* ui/watch.c — циферблат Apple Watch Ultra / Modular под круглый 466x466 AMOLED */
#include "watch.h"
#include "board.h"
#include "imu.h"
#include "shell.h"
#include "theme.h"
#include "weather.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

extern const lv_font_t font_apple_20, font_apple_28, font_apple_96;

static struct {
    lv_obj_t *scr, *lbl_date, *btn_wifi_tag, *lbl_wifi_tag, *lbl_link, *btn_eco, *lbl_eco;
    lv_obj_t *lbl_time, *lbl_sec;
    lv_obj_t *arc_w, *lbl_w, *arc_b, *lbl_b, *arc_s, *lbl_s;
    lv_obj_t *btn_mic, *lbl_mic, *btn_spk, *lbl_spk, *btn_wifi, *lbl_wifi;
    imu_t imu;
    int64_t unix_s;
    int tz_min, bat_pct, power_s;
    bool charging, android_connected, hold_awake, face_down, pressed;
    uint32_t last_act_ms;
    void (*swipe_cb)(int dir);
    lv_point_t press_pt;
    /* Кэш для исключения лишней перерисовки AMOLED по QSPI */
    char c_date[32], c_time[12], c_sec[8], c_w[16], c_b[16], c_s[16], c_and[16], c_wtag[16];
    int c_wa, c_ba, c_sa;
    uint32_t c_bc;
    int8_t c_mic, c_spk, c_eco, c_wconn, c_tvalid;
} w = {.bat_pct = -1, .power_s = 60, .tz_min = 300,
       .c_wa = -1, .c_ba = -1, .c_sa = -1, .c_mic = -1, .c_spk = -1, .c_eco = -1, .c_wconn = -1, .c_tvalid = -1};

static const char *const WDAYS[7]   = {"ВС", "ПН", "ВТ", "СР", "ЧТ", "ПТ", "СБ"};
static const char *const MONTHS[12] = {"ЯНВ", "ФЕВ", "МАР", "АПР", "МАЙ", "ИЮН", "ИЮЛ", "АВГ", "СЕН", "ОКТ", "НОЯ", "ДЕК"};

static lv_obj_t *make_complication(lv_obj_t *parent, int x_off, uint32_t color, lv_event_cb_t cb,
                                   lv_obj_t **out_arc, lv_obj_t **out_lbl)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_set_size(box, 86, 86);
    lv_obj_set_style_radius(box, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(box, LV_ALIGN_CENTER, x_off, 34);
    if (cb) lv_obj_add_event_cb(box, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *arc = lv_arc_create(box);
    lv_obj_set_size(arc, 82, 82);
    lv_obj_center(arc);
    lv_arc_set_rotation(arc, 270);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_range(arc, 0, 100);
    lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(arc, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(0x282828), LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_color_hex(color), LV_PART_INDICATOR);

    lv_obj_t *lbl = lv_label_create(box);
    lv_obj_set_style_text_font(lbl, &font_apple_20, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(lbl);

    *out_arc = arc;
    *out_lbl = lbl;
    return box;
}

static void refresh_toggles(void)
{
    int8_t m = audio_ctrl_mic_on() ? 1 : 0;
    int8_t s = audio_ctrl_spk_on() ? 1 : 0;
    int8_t eco = power_mgr_is_eco() ? 1 : 0;
    int8_t wc = wifi_mgr_is_connected() ? 1 : 0;

    if (m != w.c_mic) {
        w.c_mic = m;
        lv_obj_set_style_bg_color(w.btn_mic, lv_color_hex(m ? 0x166534 : 0x181818), 0);
        lv_obj_set_style_border_color(w.btn_mic, lv_color_hex(m ? 0x30D158 : 0xFF453A), 0);
        lv_label_set_text(w.lbl_mic, m ? "МИКР ВКЛ" : "МИКР ВЫКЛ");
    }
    if (s != w.c_spk) {
        w.c_spk = s;
        lv_obj_set_style_bg_color(w.btn_spk, lv_color_hex(s ? 0x0A4B9C : 0x181818), 0);
        lv_obj_set_style_border_color(w.btn_spk, lv_color_hex(s ? 0x0A84FF : 0xFF453A), 0);
        lv_label_set_text(w.lbl_spk, s ? "ЗВУК ВКЛ" : "ЗВУК ВЫКЛ");
    }
    if (eco != w.c_eco) {
        w.c_eco = eco;
        lv_obj_set_style_bg_color(w.btn_eco, lv_color_hex(eco ? 0xFF9F0A : 0x181818), 0);
        lv_obj_set_style_border_color(w.btn_eco, lv_color_hex(eco ? 0xFF9F0A : 0x282828), 0);
        lv_obj_set_style_text_color(w.lbl_eco, lv_color_hex(eco ? 0x000000 : 0x8E8E93), 0);
    }
    if (wc != w.c_wconn) {
        w.c_wconn = wc;
        lv_obj_set_style_bg_color(w.btn_wifi, lv_color_hex(wc ? 0x0A4B9C : 0x181818), 0);
        lv_obj_set_style_border_color(w.btn_wifi, lv_color_hex(wc ? 0x0A84FF : 0xFF9F0A), 0);
        lv_label_set_text(w.lbl_wifi, wc ? "Wi-Fi ON" : "Wi-Fi");
        lv_obj_set_style_text_color(w.lbl_wifi, lv_color_hex(wc ? 0xFFFFFF : 0xFF9F0A), 0);
        lv_obj_set_style_text_color(w.lbl_wifi_tag, lv_color_hex(wc ? 0x30D158 : 0x8E8E93), 0);
        lv_label_set_text(w.lbl_wifi_tag, wc ? "WiFi:OK" : "WiFi:--");
    }
}

static void on_mic(lv_event_t *e)     { (void)e; watch_seen(); power_mgr_boost(300); audio_ctrl_set_mic(!audio_ctrl_mic_on()); refresh_toggles(); }
static void on_spk(lv_event_t *e)     { (void)e; watch_seen(); power_mgr_boost(300); audio_ctrl_set_spk(!audio_ctrl_spk_on()); refresh_toggles(); }
static void on_eco(lv_event_t *e)     { (void)e; watch_seen(); power_mgr_boost(300); watch_eco(!power_mgr_is_eco()); refresh_toggles(); }
static void on_weather(lv_event_t *e) { (void)e; watch_seen(); shell_open("weather"); }
static void on_wifi(lv_event_t *e)    { (void)e; watch_seen(); shell_open("wifi"); }

static void on_touch(lv_event_t *e)
{
    lv_indev_t *ind = lv_indev_active();
    if (!ind) return;
    lv_point_t p;
    lv_indev_get_point(ind, &p);
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) { watch_seen(); power_mgr_boost(400); w.press_pt = p; w.pressed = true; }
    else if (lv_event_get_code(e) == LV_EVENT_RELEASED && w.pressed) {
        w.pressed = false;
        int dx = p.x - w.press_pt.x, dy = p.y - w.press_pt.y;
        if (w.swipe_cb && (dx > 55 || dx < -55) && (dx * dx > dy * dy * 2)) w.swipe_cb(dx > 0 ? 1 : -1);
    }
}

static void set_lbl_if(lv_obj_t *lbl, char *cache, size_t csz, const char *val)
{
    if (strncmp(cache, val, csz) != 0) {
        size_t len = strnlen(val, csz - 1);
        memcpy(cache, val, len);
        cache[len] = 0;
        lv_label_set_text(lbl, cache);
    }
}

static void watch_tick(lv_timer_t *t)
{
    (void)t;
    if (!watch_display_on()) return;

    int64_t raw_s = (int64_t)time(NULL);
    bool valid = (raw_s >= 1735689600LL);
    if (!valid && w.unix_s >= 1735689600LL) { raw_s = w.unix_s; valid = true; }
    int8_t tv = valid ? 1 : 0;
    if (tv != w.c_tvalid) {
        w.c_tvalid = tv;
        lv_obj_set_style_text_color(w.lbl_date, lv_color_hex(valid ? 0xFF9F0A : 0xFF453A), 0);
        lv_obj_set_style_text_color(w.lbl_time, lv_color_hex(valid ? 0xFFFFFF : 0x8E8E93), 0);
    }

    struct tm tm = {0};
    if (valid) {
        time_t lt = (time_t)(raw_s + (int64_t)w.tz_min * 60);
        gmtime_r(&lt, &tm);
    } else {
        tm.tm_hour = (int)((raw_s / 3600) % 24);
        tm.tm_min  = (int)((raw_s / 60) % 60);
        tm.tm_sec  = (int)(raw_s % 60);
    }
    char b[48];

    if (valid) snprintf(b, sizeof b, "%s, %d %s", WDAYS[tm.tm_wday % 7], tm.tm_mday, MONTHS[tm.tm_mon % 12]);
    else snprintf(b, sizeof b, "СИНХР. ВРЕМЯ");
    set_lbl_if(w.lbl_date, w.c_date, sizeof w.c_date, b);

    snprintf(b, sizeof b, "%02d:%02d", tm.tm_hour, tm.tm_min);
    set_lbl_if(w.lbl_time, w.c_time, sizeof w.c_time, b);

    snprintf(b, sizeof b, ":%02d", tm.tm_sec);
    set_lbl_if(w.lbl_sec, w.c_sec, sizeof w.c_sec, b);

    weather_info_t wi;
    weather_get(&wi);
    int wa = 0;
    if (wi.valid) {
        snprintf(b, sizeof b, "%+.0f°", wi.temp_c);
        int v = (int)((wi.temp_c + 15.0f) * 1.6f);
        wa = v < 5 ? 5 : v > 100 ? 100 : v;
    } else {
        snprintf(b, sizeof b, "--°");
    }
    if (wa != w.c_wa) { w.c_wa = wa; lv_arc_set_value(w.arc_w, wa); }
    set_lbl_if(w.lbl_w, w.c_w, sizeof w.c_w, b);

    int bp = w.bat_pct < 0 ? 0 : w.bat_pct;
    uint32_t bc = bp <= 15 ? 0xFF453A : (w.charging ? 0x64D2FF : (power_mgr_is_eco() ? 0xFF9F0A : 0x30D158));
    if (bp != w.c_ba) { w.c_ba = bp; lv_arc_set_value(w.arc_b, bp); }
    if (bc != w.c_bc) { w.c_bc = bc; lv_obj_set_style_arc_color(w.arc_b, lv_color_hex(bc), LV_PART_INDICATOR); }
    set_lbl_if(w.lbl_b, w.c_b, sizeof w.c_b, shell_battery_text());

    int sp = w.imu.steps * 100 / 10000;
    if (sp > 100) sp = 100;
    if (sp != w.c_sa) { w.c_sa = sp; lv_arc_set_value(w.arc_s, sp); }
    if (w.imu.steps >= 1000) snprintf(b, sizeof b, "%.1fk", w.imu.steps / 1000.0f);
    else snprintf(b, sizeof b, "%d", w.imu.steps);
    set_lbl_if(w.lbl_s, w.c_s, sizeof w.c_s, b);

    snprintf(b, sizeof b, "AND:%s", w.android_connected ? "OK" : "--");
    set_lbl_if(w.lbl_link, w.c_and, sizeof w.c_and, b);
    refresh_toggles();
}

void watch_create(lv_obj_t *parent)
{
    w.scr = parent;
    w.last_act_ms = lv_tick_get();
    lv_obj_set_style_bg_color(parent, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_remove_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(parent, on_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(parent, on_touch, LV_EVENT_RELEASED, NULL);

    lv_obj_t *sc = lv_scale_create(parent);
    lv_obj_set_size(sc, 452, 452);
    lv_obj_center(sc);
    lv_scale_set_mode(sc, LV_SCALE_MODE_ROUND_INNER);
    lv_scale_set_angle_range(sc, 360);
    lv_scale_set_rotation(sc, 270);
    lv_scale_set_total_tick_count(sc, 61);
    lv_scale_set_major_tick_every(sc, 5);
    lv_scale_set_label_show(sc, false);
    lv_obj_set_style_arc_width(sc, 0, 0);
    lv_obj_set_style_length(sc, 6, LV_PART_ITEMS);
    lv_obj_set_style_line_width(sc, 2, LV_PART_ITEMS);
    lv_obj_set_style_line_color(sc, lv_color_hex(0x282828), LV_PART_ITEMS);
    lv_obj_set_style_length(sc, 12, LV_PART_INDICATOR);
    lv_obj_set_style_line_width(sc, 2, LV_PART_INDICATOR);
    lv_obj_set_style_line_color(sc, lv_color_hex(0x686868), LV_PART_INDICATOR);
    lv_obj_remove_flag(sc, LV_OBJ_FLAG_CLICKABLE);

    /* Дата строго по центру в верхней хорде */
    w.lbl_date = lv_label_create(parent);
    lv_obj_set_style_text_font(w.lbl_date, &font_apple_20, 0);
    lv_obj_set_style_text_color(w.lbl_date, lv_color_hex(0xFF9F0A), 0);
    lv_obj_align(w.lbl_date, LV_ALIGN_TOP_MID, 0, 46);

    /* Строка статусов: WiFi + AND + ЭКО в одном flex-ряду */
    lv_obj_t *top_row = lv_obj_create(parent);
    lv_obj_remove_style_all(top_row);
    lv_obj_set_size(top_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top_row, 8, 0);
    lv_obj_align(top_row, LV_ALIGN_TOP_MID, 0, 74);

    w.btn_wifi_tag = lv_obj_create(top_row);
    lv_obj_remove_style_all(w.btn_wifi_tag);
    lv_obj_set_size(w.btn_wifi_tag, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_add_flag(w.btn_wifi_tag, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(w.btn_wifi_tag, on_wifi, LV_EVENT_CLICKED, NULL);
    w.lbl_wifi_tag = lv_label_create(w.btn_wifi_tag);
    lv_obj_set_style_text_font(w.lbl_wifi_tag, &font_apple_20, 0);
    lv_label_set_text(w.lbl_wifi_tag, "WiFi:--");

    w.lbl_link = lv_label_create(top_row);
    lv_obj_set_style_text_font(w.lbl_link, &font_apple_20, 0);
    lv_obj_set_style_text_color(w.lbl_link, lv_color_hex(0x8E8E93), 0);

    w.btn_eco = lv_button_create(top_row);
    lv_obj_set_size(w.btn_eco, 54, 24);
    lv_obj_set_style_radius(w.btn_eco, 12, 0);
    lv_obj_set_style_border_width(w.btn_eco, 1, 0);
    lv_obj_set_style_shadow_width(w.btn_eco, 0, 0);
    lv_obj_set_style_pad_all(w.btn_eco, 0, 0);
    lv_obj_add_event_cb(w.btn_eco, on_eco, LV_EVENT_CLICKED, NULL);
    w.lbl_eco = lv_label_create(w.btn_eco);
    lv_obj_set_style_text_font(w.lbl_eco, &font_apple_20, 0);
    lv_label_set_text(w.lbl_eco, "ЭКО");
    lv_obj_center(w.lbl_eco);

    /* Время ЧЧ:ММ и :СС в едином flex-ряду — никогда не наползают друг на друга */
    lv_obj_t *trow = lv_obj_create(parent);
    lv_obj_remove_style_all(trow);
    lv_obj_set_size(trow, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(trow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(trow, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(trow, 4, 0);
    lv_obj_remove_flag(trow, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(trow, LV_ALIGN_CENTER, 0, -56);

    w.lbl_time = lv_label_create(trow);
    lv_obj_set_style_text_font(w.lbl_time, &font_apple_96, 0);
    lv_obj_set_style_text_color(w.lbl_time, lv_color_hex(0xFFFFFF), 0);

    w.lbl_sec = lv_label_create(trow);
    lv_obj_set_style_text_font(w.lbl_sec, &font_apple_28, 0);
    lv_obj_set_style_text_color(w.lbl_sec, lv_color_hex(0xFF9F0A), 0);
    lv_obj_set_style_pad_bottom(w.lbl_sec, 14, 0);

    /* 3 круглые компликации вписываются в R=210 */
    make_complication(parent, -100, 0x64D2FF, on_weather, &w.arc_w, &w.lbl_w);
    make_complication(parent,    0, 0x30D158, NULL,       &w.arc_b, &w.lbl_b);
    make_complication(parent,  100, 0xFF375F, NULL,       &w.arc_s, &w.lbl_s);

    /* Control Center: внутри безопасной хорды (y = 326..366) */
    w.btn_mic = lv_button_create(parent);
    lv_obj_set_size(w.btn_mic, 126, 38);
    lv_obj_set_style_radius(w.btn_mic, 19, 0);
    lv_obj_set_style_border_width(w.btn_mic, 2, 0);
    lv_obj_set_style_shadow_width(w.btn_mic, 0, 0);
    lv_obj_set_style_pad_hor(w.btn_mic, 4, 0);
    lv_obj_align(w.btn_mic, LV_ALIGN_BOTTOM_MID, -68, -98);
    lv_obj_add_event_cb(w.btn_mic, on_mic, LV_EVENT_CLICKED, NULL);
    w.lbl_mic = lv_label_create(w.btn_mic);
    lv_obj_set_style_text_font(w.lbl_mic, &font_apple_20, 0);
    lv_obj_center(w.lbl_mic);

    w.btn_spk = lv_button_create(parent);
    lv_obj_set_size(w.btn_spk, 126, 38);
    lv_obj_set_style_radius(w.btn_spk, 19, 0);
    lv_obj_set_style_border_width(w.btn_spk, 2, 0);
    lv_obj_set_style_shadow_width(w.btn_spk, 0, 0);
    lv_obj_set_style_pad_hor(w.btn_spk, 4, 0);
    lv_obj_align(w.btn_spk, LV_ALIGN_BOTTOM_MID, 68, -98);
    lv_obj_add_event_cb(w.btn_spk, on_spk, LV_EVENT_CLICKED, NULL);
    w.lbl_spk = lv_label_create(w.btn_spk);
    lv_obj_set_style_text_font(w.lbl_spk, &font_apple_20, 0);
    lv_obj_center(w.lbl_spk);

    /* Нижняя капсула быстрого входа в Wi-Fi (y = 378..412) */
    w.btn_wifi = lv_button_create(parent);
    lv_obj_set_size(w.btn_wifi, 118, 34);
    lv_obj_set_style_radius(w.btn_wifi, 17, 0);
    lv_obj_set_style_border_width(w.btn_wifi, 2, 0);
    lv_obj_set_style_shadow_width(w.btn_wifi, 0, 0);
    lv_obj_align(w.btn_wifi, LV_ALIGN_BOTTOM_MID, 0, -52);
    lv_obj_add_event_cb(w.btn_wifi, on_wifi, LV_EVENT_CLICKED, NULL);
    w.lbl_wifi = lv_label_create(w.btn_wifi);
    lv_obj_set_style_text_font(w.lbl_wifi, &font_apple_20, 0);
    lv_obj_center(w.lbl_wifi);

    refresh_toggles();
    lv_timer_create(watch_tick, 250, NULL);
    watch_tick(NULL);
}

void watch_time(int64_t u, int tz)       { w.unix_s = u; w.tz_min = tz; }
void watch_battery(int p, bool c)        { w.bat_pct = p; w.charging = c; }
void watch_seen(void)                    { w.last_act_ms = lv_tick_get(); }
void watch_wake(void)                    { w.face_down = false; w.last_act_ms = lv_tick_get(); power_mgr_boost(400); }
void watch_hold_awake(bool on)           { w.hold_awake = on; }
void watch_power(int s)                  { w.power_s = s < 0 ? 0 : s; }
int  watch_power_after(void)             { return w.power_s; }
void watch_eco(bool on)                  { power_mgr_set_eco(on); settings_bright(settings_brightness()); }
bool watch_eco_on(void)                  { return power_mgr_is_eco(); }
int  watch_steps(void)                   { return w.imu.steps; }
void watch_on_swipe(void (*cb)(int dir)) { w.swipe_cb = cb; }
void watch_notify_android_link(bool c)   { w.android_connected = c; }

void watch_imu(float ax, float ay, float az, float dt)
{
    int ev = imu_feed(&w.imu, ax, ay, az, dt);
    if ((ev & IMU_FACE_DOWN) && !w.hold_awake) w.face_down = true;
    if (ev & IMU_FACE_UP) watch_wake();
}

void watch_motion(float gx, float gy, float gz, float az)
{
    if (!w.face_down && watch_display_on() && az > 0.15f && (fabsf(gx) + fabsf(gy) + fabsf(gz)) > 35.0f) {
        watch_seen();
    }
}

int watch_display_level(void)
{
    if (w.face_down) return 0;
    if (w.hold_awake) return 100;
    int eff_s = power_mgr_is_eco() ? (w.power_s > 0 && w.power_s < 30 ? w.power_s : 30) : w.power_s;
    if (eff_s <= 0) return 100;
    uint32_t idle = lv_tick_elaps(w.last_act_ms), lim = (uint32_t)eff_s * 1000u;
    if (idle >= lim) return 0;
    if (idle + 6000u >= lim) return 45;
    return 100;
}

bool watch_display_on(void) { return watch_display_level() > 0; }
