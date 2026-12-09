/* ui/app_wifi.c — сканер сетей Wi-Fi и экранный ввод пароля для 466x466 AMOLED */
#include "app_wifi.h"
#include "board.h"
#include "watch.h"
#include <stdio.h>
#include <string.h>

extern const lv_font_t font_apple_20, font_apple_28;

#define MAX_APS 16

static wifi_scan_ap_t s_aps[MAX_APS];
static int s_ap_n = 0;

static lv_obj_t *s_scr, *s_lbl_st, *s_btn_scan, *s_lbl_scan, *s_btn_pwr, *s_lbl_pwr, *s_list;
static lv_obj_t *s_pass_ov, *s_pass_ssid, *s_ta, *s_kb;
static lv_timer_t *s_tmr;

static char s_sel_ssid[33];
static uint32_t s_last_seq = 0xFFFFFFFFu;
static bool s_last_busy, s_last_conn, s_last_want, s_need_scan;
static char s_last_err[48];

static void on_kb_ev(lv_event_t *e);
static void on_pass_ok(lv_event_t *e);
static void on_pass_cancel(lv_event_t *e);

static void ensure_pass_ui(void)
{
    if (s_pass_ov || !s_scr) return;
    s_pass_ov = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_pass_ov);
    lv_obj_set_size(s_pass_ov, 466, 466);
    lv_obj_set_style_bg_color(s_pass_ov, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_pass_ov, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_pass_ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_pass_ov, LV_OBJ_FLAG_HIDDEN);

    s_pass_ssid = lv_label_create(s_pass_ov);
    lv_obj_set_width(s_pass_ssid, 230);
    lv_label_set_long_mode(s_pass_ssid, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_pass_ssid, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_pass_ssid, lv_color_hex(0xFF9F0A), 0);
    lv_obj_set_style_text_align(s_pass_ssid, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_pass_ssid, LV_ALIGN_TOP_MID, 0, 32);

    s_ta = lv_textarea_create(s_pass_ov);
    lv_obj_set_size(s_ta, 274, 42);
    lv_obj_align(s_ta, LV_ALIGN_TOP_MID, 0, 60);
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_max_length(s_ta, 64);
    lv_textarea_set_placeholder_text(s_ta, "Пароль...");
    lv_obj_set_style_text_font(s_ta, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_ta, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_color(s_ta, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_color(s_ta, lv_color_hex(0x0A84FF), 0);
    lv_obj_set_style_border_width(s_ta, 2, 0);
    lv_obj_set_style_radius(s_ta, 12, 0);

    s_kb = lv_keyboard_create(s_pass_ov);
    lv_obj_set_size(s_kb, 356, 180);
    lv_obj_align(s_kb, LV_ALIGN_CENTER, 0, 14);
    lv_keyboard_set_textarea(s_kb, s_ta);
    lv_obj_set_style_text_font(s_kb, &lv_font_montserrat_24, 0);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x202020), LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_kb, lv_color_hex(0xFFFFFF), LV_PART_ITEMS);
    lv_obj_set_style_radius(s_kb, 8, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x0A84FF), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_border_width(s_kb, 0, LV_PART_ITEMS);
    lv_obj_add_event_cb(s_kb, on_kb_ev, LV_EVENT_ALL, NULL);

    lv_obj_t *b_cancel = lv_button_create(s_pass_ov);
    lv_obj_set_size(b_cancel, 118, 38);
    lv_obj_set_style_radius(b_cancel, 19, 0);
    lv_obj_set_style_bg_color(b_cancel, lv_color_hex(0x202020), 0);
    lv_obj_set_style_shadow_width(b_cancel, 0, 0);
    lv_obj_align(b_cancel, LV_ALIGN_BOTTOM_MID, -66, -62);
    lv_obj_add_event_cb(b_cancel, on_pass_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(b_cancel);
    lv_obj_set_style_text_font(cl, &font_apple_20, 0);
    lv_label_set_text(cl, "Отмена");
    lv_obj_center(cl);

    lv_obj_t *b_ok = lv_button_create(s_pass_ov);
    lv_obj_set_size(b_ok, 118, 38);
    lv_obj_set_style_radius(b_ok, 19, 0);
    lv_obj_set_style_bg_color(b_ok, lv_color_hex(0x30D158), 0);
    lv_obj_set_style_shadow_width(b_ok, 0, 0);
    lv_obj_align(b_ok, LV_ALIGN_BOTTOM_MID, 66, -62);
    lv_obj_add_event_cb(b_ok, on_pass_ok, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ol = lv_label_create(b_ok);
    lv_obj_set_style_text_font(ol, &font_apple_20, 0);
    lv_obj_set_style_text_color(ol, lv_color_hex(0x000000), 0);
    lv_label_set_text(ol, "Подкл.");
    lv_obj_center(ol);
}

static void open_pass_for(const char *ssid, const char *prefill)
{
    ensure_pass_ui();
    if (!s_pass_ov) return;
    snprintf(s_sel_ssid, sizeof s_sel_ssid, "%s", ssid);
    lv_label_set_text(s_pass_ssid, s_sel_ssid);
    lv_textarea_set_text(s_ta, prefill ? prefill : "");
    lv_keyboard_set_mode(s_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_obj_remove_flag(s_pass_ov, LV_OBJ_FLAG_HIDDEN);
    power_mgr_boost(600);
}

static void close_pass(void)
{
    if (s_pass_ov) lv_obj_add_flag(s_pass_ov, LV_OBJ_FLAG_HIDDEN);
}

static void submit_pass(void)
{
    const char *pw = lv_textarea_get_text(s_ta);
    wifi_mgr_user_connect(s_sel_ssid, pw ? pw : "");
    close_pass();
    s_last_seq = 0xFFFFFFFFu; /* перерисовать список под новый SSID */
}

static void on_ap_click(lv_event_t *e)
{
    watch_seen();
    power_mgr_boost(600);
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_ap_n) return;
    const wifi_scan_ap_t *ap = &s_aps[idx];
    if (!ap->authmode) {
        wifi_mgr_user_connect(ap->ssid, "");
        s_last_seq = 0xFFFFFFFFu;
        return;
    }
    char cur_ssid[33] = {0}, cur_pass[65] = {0};
    wifi_mgr_get_creds(cur_ssid, sizeof cur_ssid, cur_pass, sizeof cur_pass);
    open_pass_for(ap->ssid, (!strcmp(ap->ssid, cur_ssid)) ? cur_pass : "");
}

static void on_scan(lv_event_t *e)
{
    (void)e;
    watch_seen();
    power_mgr_boost(800);
    wifi_mgr_scan_async();
    if (s_ap_n == 0) s_last_seq = 0xFFFFFFFFu;
}

static void on_pwr(lv_event_t *e)
{
    (void)e;
    watch_seen();
    power_mgr_boost(600);
    if (wifi_mgr_is_connected() || wifi_mgr_user_wants_on()) {
        wifi_mgr_user_disconnect();
    } else {
        char ssid[33] = {0}, pass[65] = {0};
        wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
        if (ssid[0]) wifi_mgr_user_connect(ssid, pass);
        else wifi_mgr_scan_async();
    }
    s_last_seq = 0xFFFFFFFFu;
}

static void on_kb_ev(lv_event_t *e)
{
    watch_seen();
    power_mgr_boost(400);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) submit_pass();
    else if (code == LV_EVENT_CANCEL) close_pass();
}

static void on_pass_ok(lv_event_t *e)     { (void)e; watch_seen(); submit_pass(); }
static void on_pass_cancel(lv_event_t *e) { (void)e; watch_seen(); close_pass(); }

static void rebuild_list(void)
{
    if (!s_list) return;
    lv_obj_clean(s_list);
    s_ap_n = wifi_mgr_scan_results(s_aps, MAX_APS);

    char saved_ssid[33] = {0}, saved_pass[65] = {0};
    wifi_mgr_get_creds(saved_ssid, sizeof saved_ssid, saved_pass, sizeof saved_pass);
    bool conn = wifi_mgr_is_connected();

    if (s_ap_n == 0) {
        lv_obj_t *empty = lv_label_create(s_list);
        lv_obj_set_width(empty, 280);
        lv_obj_set_style_text_font(empty, &font_apple_20, 0);
        lv_obj_set_style_text_color(empty, lv_color_hex(0x8E8E93), 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(empty, (wifi_mgr_scan_busy() || s_need_scan) ? "Сканирую эфир..." : "Нажмите Поиск\nдля поиска сетей 2.4 ГГц");
        return;
    }

    for (int i = 0; i < s_ap_n; i++) {
        bool is_saved = saved_ssid[0] && !strcmp(s_aps[i].ssid, saved_ssid);
        bool is_active = is_saved && conn;

        lv_obj_t *row = lv_button_create(s_list);
        lv_obj_set_size(row, 286, 46);
        lv_obj_set_style_radius(row, 14, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(is_active ? 0x0E2A16 : 0x181818), 0);
        lv_obj_set_style_border_width(row, is_saved ? 2 : 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(is_active ? 0x30D158 : is_saved ? 0x0A84FF : 0x282828), 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 12, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, on_ap_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *nm = lv_label_create(row);
        lv_obj_set_width(nm, 196);
        lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(nm, &font_apple_20, 0);
        lv_obj_set_style_text_color(nm, lv_color_hex(is_active ? 0x30D158 : 0xFFFFFF), 0);
        lv_label_set_text(nm, s_aps[i].ssid);

        char sig[16];
        snprintf(sig, sizeof sig, "%d%s", (int)s_aps[i].rssi, s_aps[i].authmode ? "*" : "");
        lv_obj_t *rs = lv_label_create(row);
        lv_obj_set_style_text_font(rs, &font_apple_20, 0);
        lv_obj_set_style_text_color(rs, lv_color_hex(s_aps[i].rssi > -65 ? 0x30D158 : s_aps[i].rssi > -80 ? 0xFF9F0A : 0x8E8E93), 0);
        lv_label_set_text(rs, sig);
    }
}

static void wifi_tick(lv_timer_t *t)
{
    if (!s_scr) return;
    if (t && s_need_scan) {
        s_need_scan = false;
        wifi_mgr_scan_async();
    }
    bool busy = wifi_mgr_scan_busy() || s_need_scan;
    bool conn = wifi_mgr_is_connected();
    bool want = wifi_mgr_user_wants_on();
    uint32_t seq = wifi_mgr_scan_seq();
    const char *err = wifi_mgr_last_err();

    if (busy != s_last_busy || conn != s_last_conn || want != s_last_want ||
        seq != s_last_seq || strcmp(err, s_last_err) != 0) {
        s_last_busy = busy;
        s_last_conn = conn;
        s_last_want = want;
        snprintf(s_last_err, sizeof s_last_err, "%s", err);

        char ssid[33] = {0}, pass[65] = {0}, ip[20] = {0}, msg[96];
        wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
        wifi_mgr_get_ip(ip, sizeof ip);

        if (conn) {
            snprintf(msg, sizeof msg, "%s (%s)", ssid, ip[0] ? ip : "IP");
            lv_obj_set_style_text_color(s_lbl_st, lv_color_hex(0x30D158), 0);
        } else if (err[0]) {
            snprintf(msg, sizeof msg, "%s", err);
            lv_obj_set_style_text_color(s_lbl_st, lv_color_hex(0xFF453A), 0);
        } else if (want && ssid[0]) {
            snprintf(msg, sizeof msg, "Подкл: %s...", ssid);
            lv_obj_set_style_text_color(s_lbl_st, lv_color_hex(0xFF9F0A), 0);
        } else if (ssid[0]) {
            snprintf(msg, sizeof msg, "Сохранена: %s", ssid);
            lv_obj_set_style_text_color(s_lbl_st, lv_color_hex(0x8E8E93), 0);
        } else {
            snprintf(msg, sizeof msg, "Сеть не выбрана");
            lv_obj_set_style_text_color(s_lbl_st, lv_color_hex(0x8E8E93), 0);
        }
        lv_label_set_text(s_lbl_st, msg);

        lv_label_set_text(s_lbl_scan, busy ? "Ищу..." : "Поиск");
        lv_obj_set_style_bg_color(s_btn_pwr, lv_color_hex((conn || want) ? 0x166534 : 0x181818), 0);
        lv_obj_set_style_border_color(s_btn_pwr, lv_color_hex((conn || want) ? 0x30D158 : 0x282828), 0);
        lv_label_set_text(s_lbl_pwr, (conn || want) ? "Откл." : "Подкл.");

        if (seq != s_last_seq) {
            s_last_seq = seq;
            rebuild_list();
        }
    }
}

void app_wifi_open(lv_obj_t *scr)
{
    s_scr = scr;
    s_need_scan = true;
    s_last_seq = 0xFFFFFFFFu;
    s_last_busy = false;
    s_last_conn = !wifi_mgr_is_connected();
    s_last_want = !wifi_mgr_user_wants_on();
    s_last_err[0] = 0;

    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);

    lv_obj_t *hdr = lv_label_create(scr);
    lv_obj_set_style_text_font(hdr, &font_apple_20, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x0A84FF), 0);
    lv_label_set_text(hdr, "Wi-Fi");
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 28);

    s_lbl_st = lv_label_create(scr);
    lv_obj_set_width(s_lbl_st, 250);
    lv_label_set_long_mode(s_lbl_st, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_lbl_st, &font_apple_20, 0);
    lv_obj_set_style_text_align(s_lbl_st, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lbl_st, LV_ALIGN_TOP_MID, 0, 54);

    s_btn_scan = lv_button_create(scr);
    lv_obj_set_size(s_btn_scan, 124, 36);
    lv_obj_set_style_radius(s_btn_scan, 18, 0);
    lv_obj_set_style_bg_color(s_btn_scan, lv_color_hex(0x0A84FF), 0);
    lv_obj_set_style_shadow_width(s_btn_scan, 0, 0);
    lv_obj_align(s_btn_scan, LV_ALIGN_TOP_MID, -66, 84);
    lv_obj_add_event_cb(s_btn_scan, on_scan, LV_EVENT_CLICKED, NULL);
    s_lbl_scan = lv_label_create(s_btn_scan);
    lv_obj_set_style_text_font(s_lbl_scan, &font_apple_20, 0);
    lv_obj_center(s_lbl_scan);

    s_btn_pwr = lv_button_create(scr);
    lv_obj_set_size(s_btn_pwr, 124, 36);
    lv_obj_set_style_radius(s_btn_pwr, 18, 0);
    lv_obj_set_style_border_width(s_btn_pwr, 2, 0);
    lv_obj_set_style_shadow_width(s_btn_pwr, 0, 0);
    lv_obj_align(s_btn_pwr, LV_ALIGN_TOP_MID, 66, 84);
    lv_obj_add_event_cb(s_btn_pwr, on_pwr, LV_EVENT_CLICKED, NULL);
    s_lbl_pwr = lv_label_create(s_btn_pwr);
    lv_obj_set_style_text_font(s_lbl_pwr, &font_apple_20, 0);
    lv_obj_center(s_lbl_pwr);

    s_list = lv_obj_create(scr);
    lv_obj_set_size(s_list, 308, 252);
    lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, 128);
    lv_obj_set_style_bg_color(s_list, lv_color_hex(0x000000), 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_all(s_list, 6, 0);
    lv_obj_set_style_pad_row(s_list, 6, 0);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);

    /* Первый скан запускается на следующем тике, чтобы стартовый кадр отрисовался мгновенно */
    wifi_tick(NULL);
    s_tmr = lv_timer_create(wifi_tick, 200, NULL);
}

void app_wifi_close(void)
{
    s_need_scan = false;
    if (s_tmr) lv_timer_delete(s_tmr), s_tmr = NULL;
    s_scr = NULL;
    s_list = NULL;
    s_pass_ov = NULL;
    s_pass_ssid = NULL;
    s_ta = NULL;
    s_kb = NULL;
}

bool app_wifi_button(int id)
{
    if (s_pass_ov && !lv_obj_has_flag(s_pass_ov, LV_OBJ_FLAG_HIDDEN)) {
        if (id == PIP_BTN_BOOT) { close_pass(); return true; }
        if (id == PIP_BTN_PWR)  { submit_pass(); return true; }
    }
    if (id == PIP_BTN_PWR) { wifi_mgr_scan_async(); return true; }
    return false;
}
