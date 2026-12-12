/* ui/app_weather.c */
#include "weather.h"
#include "board.h"
#include "shell.h"
#include "watch.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern const lv_font_t font_apple_20, font_apple_28, font_apple_96;

static weather_info_t s_w = {.valid = false, .city = "Ташкент", .desc = "Нет данных"};
static lv_obj_t *s_lbl_city, *s_lbl_sign, *s_lbl_temp, *s_lbl_deg, *s_lbl_desc, *s_lbl_det, *s_lbl_src, *s_btn_lbl;
static lv_timer_t *s_tmr;
static bool s_force_draw, s_c_valid, s_c_busy, s_c_setup;
static int64_t s_c_upd;
static char s_c_err[48];

const char *weather_code_desc(int c)
{
    if (c == 0) return "Ясно";
    if (c <= 2) return "Малооблачно";
    if (c == 3) return "Пасмурно";
    if (c == 45 || c == 48) return "Туман";
    if (c >= 51 && c <= 57) return "Морось";
    if (c >= 61 && c <= 67) return "Дождь";
    if (c >= 71 && c <= 77) return "Снег";
    if (c >= 80 && c <= 82) return "Ливень";
    if (c >= 85 && c <= 86) return "Снегопад";
    if (c >= 95) return "Гроза";
    return "Облачно";
}

void weather_set(float temp_c, float feels_c, int humidity, float wind_ms, int wmo_code,
                 const char *city, const char *desc_override, bool from_android)
{
    s_w.valid = true; s_w.temp_c = temp_c; s_w.feels_c = feels_c;
    s_w.humidity = humidity; s_w.wind_ms = wind_ms;
    s_w.wmo_code = wmo_code; s_w.from_android = from_android; s_w.updated_s = time(NULL);
    if (city && city[0]) snprintf(s_w.city, sizeof s_w.city, "%s", city);
    snprintf(s_w.desc, sizeof s_w.desc, "%s", (desc_override && desc_override[0]) ? desc_override : weather_code_desc(wmo_code));
}

void weather_get(weather_info_t *out) { if (out) *out = s_w; }

static void render_weather(lv_timer_t *t)
{
    (void)t;
    if (!s_lbl_temp) return;
    bool busy = weather_net_busy();
    const char *err = weather_net_err();
    char ssid[33] = {0}, pass[65] = {0};
    bool need_setup = false;
    if (!s_w.valid) {
        wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
        need_setup = (!ssid[0] && !ble_android_connected());
    }
    if (!s_force_draw && s_w.valid == s_c_valid && s_w.updated_s == s_c_upd &&
        busy == s_c_busy && need_setup == s_c_setup && strcmp(err, s_c_err) == 0) {
        return;
    }
    s_force_draw = false;
    s_c_valid = s_w.valid;
    s_c_upd = s_w.updated_s;
    s_c_busy = busy;
    s_c_setup = need_setup;
    snprintf(s_c_err, sizeof s_c_err, "%s", err);

    lv_label_set_text(s_lbl_city, s_w.city);
    if (s_w.valid) {
        char b[96];
        int tr = (int)lroundf(s_w.temp_c);
        lv_label_set_text(s_lbl_sign, tr > 0 ? "+" : tr < 0 ? "-" : "");
        snprintf(b, sizeof b, "%d", abs(tr));
        lv_label_set_text(s_lbl_temp, b);
        lv_label_set_text(s_lbl_deg, "°");
        lv_label_set_text(s_lbl_desc, busy ? "Обновление..." : s_w.desc);
        snprintf(b, sizeof b, "Ощущ. %+.0f°, влажн. %d%%\nВетер %.1f м/с", s_w.feels_c, s_w.humidity, s_w.wind_ms);
        lv_label_set_text(s_lbl_det, b);
        lv_label_set_text(s_lbl_src, s_w.from_android ? "Android" : "Open-Meteo");
    } else {
        lv_label_set_text(s_lbl_sign, "--");
        lv_label_set_text(s_lbl_temp, "");
        lv_label_set_text(s_lbl_deg, "°");
        lv_label_set_text(s_lbl_desc, busy ? "Обновление..." : (err[0] ? err : "Ожидание данных"));
        lv_label_set_text(s_lbl_det, need_setup ? "Настройте Wi-Fi\nили подключите телефон" : "Нажмите ОБНОВИТЬ");
        lv_label_set_text(s_lbl_src, "");
        if (s_btn_lbl) lv_label_set_text(s_btn_lbl, need_setup ? "Настроить Wi-Fi" : "ОБНОВИТЬ");
    }
    if (s_w.valid && s_btn_lbl) lv_label_set_text(s_btn_lbl, "ОБНОВИТЬ");
}

static void open_wifi_async(void *p) { (void)p; shell_open("wifi"); }
static void on_refresh(lv_event_t *e)
{
    (void)e;
    watch_seen();
    char ssid[33] = {0}, pass[65] = {0};
    wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
    if (!ssid[0] && !ble_android_connected()) { lv_async_call(open_wifi_async, NULL); return; }
    weather_request_refresh();
    lv_label_set_text(s_lbl_desc, "Обновление...");
}

void app_weather_open(lv_obj_t *scr)
{
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x001020), 0);
    s_lbl_city = lv_label_create(scr);
    lv_obj_set_width(s_lbl_city, 230);
    lv_label_set_long_mode(s_lbl_city, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_lbl_city, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_lbl_city, &font_apple_28, 0);
    lv_obj_set_style_text_color(s_lbl_city, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(s_lbl_city, LV_ALIGN_TOP_MID, 0, 48);

    /* font_apple_96 содержит только цифры, '.', ':', '%': знак и '°' выносим в font_apple_28 */
    lv_obj_t *trow = lv_obj_create(scr);
    lv_obj_remove_style_all(trow);
    lv_obj_set_size(trow, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(trow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(trow, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(trow, 4, 0);
    lv_obj_remove_flag(trow, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(trow, LV_ALIGN_CENTER, 0, -44);

    s_lbl_sign = lv_label_create(trow);
    lv_obj_set_style_text_font(s_lbl_sign, &font_apple_28, 0);
    lv_obj_set_style_text_color(s_lbl_sign, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_pad_top(s_lbl_sign, 14, 0);

    s_lbl_temp = lv_label_create(trow);
    lv_obj_set_style_text_font(s_lbl_temp, &font_apple_96, 0);
    lv_obj_set_style_text_color(s_lbl_temp, lv_color_hex(0xFFFFFF), 0);

    s_lbl_deg = lv_label_create(trow);
    lv_obj_set_style_text_font(s_lbl_deg, &font_apple_28, 0);
    lv_obj_set_style_text_color(s_lbl_deg, lv_color_hex(0x64D2FF), 0);
    lv_obj_set_style_pad_top(s_lbl_deg, 10, 0);

    s_lbl_desc = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_desc, &font_apple_28, 0);
    lv_obj_set_style_text_color(s_lbl_desc, lv_color_hex(0x64D2FF), 0);
    lv_obj_align(s_lbl_desc, LV_ALIGN_CENTER, 0, 26);

    s_lbl_det = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_det, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_lbl_det, lv_color_hex(0xD0D0D0), 0);
    lv_obj_set_style_text_align(s_lbl_det, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lbl_det, LV_ALIGN_CENTER, 0, 74);

    s_lbl_src = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_src, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_lbl_src, lv_color_hex(0x8E8E93), 0);
    lv_obj_align(s_lbl_src, LV_ALIGN_BOTTOM_MID, 0, -96);

    lv_obj_t *btn = lv_button_create(scr);
    lv_obj_set_size(btn, 184, 42); lv_obj_set_style_radius(btn, 21, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x0A84FF), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -48);
    lv_obj_add_event_cb(btn, on_refresh, LV_EVENT_CLICKED, NULL);
    s_btn_lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(s_btn_lbl, &font_apple_20, 0);
    lv_label_set_text(s_btn_lbl, "ОБНОВИТЬ");
    lv_obj_center(s_btn_lbl);

    s_force_draw = true;
    render_weather(NULL);
    weather_request_refresh();
    s_tmr = lv_timer_create(render_weather, 500, NULL);
}

void app_weather_close(void) { if (s_tmr) lv_timer_delete(s_tmr), s_tmr = NULL; s_lbl_temp = NULL; s_btn_lbl = NULL; }
bool app_weather_button(int id) { if (id == PIP_BTN_PWR) { watch_seen(); weather_request_refresh(); return true; } return false; }
