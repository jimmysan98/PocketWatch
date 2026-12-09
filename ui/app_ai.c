/* ui/app_ai.c — DeepSeek голосовой AI-агент под 466x466 AMOLED с кнопкой Wi-Fi */
#include "app_ai.h"
#include "board.h"
#include "shell.h"
#include "watch.h"
#include <string.h>

extern const lv_font_t font_apple_20, font_apple_28;

static lv_obj_t *s_lbl_st, *s_lbl_sub, *s_btn_ptt, *s_lbl_ptt, *s_btn_wifi, *s_btn_mic, *s_btn_spk;
static lv_timer_t *s_tmr;
static int s_last_st = -1;
static char s_last_txt[384];
static int8_t s_last_mic = -1, s_last_spk = -1, s_last_wifi = -1;

static void sync_toggles(void)
{
    int8_t m = audio_ctrl_mic_on() ? 1 : 0;
    int8_t s = audio_ctrl_spk_on() ? 1 : 0;
    if (m != s_last_mic) {
        s_last_mic = m;
        lv_obj_set_style_bg_color(s_btn_mic, lv_color_hex(m ? 0x166534 : 0x181818), 0);
        lv_obj_set_style_border_color(s_btn_mic, lv_color_hex(m ? 0x30D158 : 0xFF453A), 0);
        lv_label_set_text(lv_obj_get_child(s_btn_mic, 0), m ? "МИКР ВКЛ" : "МИКР ВЫКЛ");
    }
    if (s != s_last_spk) {
        s_last_spk = s;
        lv_obj_set_style_bg_color(s_btn_spk, lv_color_hex(s ? 0x0A4B9C : 0x181818), 0);
        lv_obj_set_style_border_color(s_btn_spk, lv_color_hex(s ? 0x0A84FF : 0xFF453A), 0);
        lv_label_set_text(lv_obj_get_child(s_btn_spk, 0), s ? "ЗВУК ВКЛ" : "ЗВУК ВЫКЛ");
    }
}

static void ai_tick(lv_timer_t *t)
{
    (void)t;
    static const char *const NAMES[] = {"AI ВЫКЛ", "ПОДКЛЮЧЕНИЕ", "DEEPSEEK", "СЛУШАЮ...", "ДУМАЮ...", "ГОВОРЮ...", "ОШИБКА"};
    static const uint32_t COLS[]     = {0x8E8E93, 0xFF9F0A, 0x30D158, 0x64D2FF, 0x0A84FF, 0xBF5AF2, 0xFF453A};
    int st = ai_agent_state();
    if (st < 0 || st > AI_ST_ERROR) st = AI_ST_OFF;
    const char *txt = ai_agent_text();
    int8_t has_net = wifi_mgr_is_connected() ? 1 : 0;

    if (st != s_last_st) {
        s_last_st = st;
        lv_label_set_text(s_lbl_st, NAMES[st]);
        lv_obj_set_style_text_color(s_lbl_st, lv_color_hex(COLS[st]), 0);
        lv_obj_set_style_border_color(s_btn_ptt, lv_color_hex(COLS[st]), 0);
        lv_label_set_text(s_lbl_ptt, st == AI_ST_LISTENING ? "ОТПУСТИТЕ" : "ГОВОРИТЬ");
    }
    if (strcmp(txt, s_last_txt) != 0) {
        strncpy(s_last_txt, txt, sizeof s_last_txt - 1);
        s_last_txt[sizeof s_last_txt - 1] = 0;
        lv_label_set_text(s_lbl_sub, txt);
    }
    if (has_net != s_last_wifi) {
        s_last_wifi = has_net;
        bool need_wifi_btn = (!has_net);
        lv_obj_set_flag(s_btn_wifi, LV_OBJ_FLAG_HIDDEN, !need_wifi_btn);
        lv_obj_set_flag(s_btn_ptt, LV_OBJ_FLAG_HIDDEN, need_wifi_btn);
    }
    sync_toggles();
}

static void on_ptt(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED) { lv_obj_set_style_bg_color(s_btn_ptt, lv_color_hex(0x0A84FF), 0); ai_agent_ptt(true); }
    else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) { lv_obj_set_style_bg_color(s_btn_ptt, lv_color_hex(0x181818), 0); ai_agent_ptt(false); }
}

static void open_wifi_async(void *p) { (void)p; shell_open("wifi"); }
static void on_open_wifi(lv_event_t *e) { (void)e; watch_seen(); lv_async_call(open_wifi_async, NULL); }
static void on_mic(lv_event_t *e) { (void)e; audio_ctrl_set_mic(!audio_ctrl_mic_on()); sync_toggles(); }
static void on_spk(lv_event_t *e) { (void)e; audio_ctrl_set_spk(!audio_ctrl_spk_on()); sync_toggles(); }

void app_ai_open(lv_obj_t *scr)
{
    s_last_st = -1; s_last_txt[0] = 0; s_last_mic = -1; s_last_spk = -1; s_last_wifi = -1;
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);

    s_lbl_st = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_st, &font_apple_20, 0);
    lv_obj_align(s_lbl_st, LV_ALIGN_TOP_MID, 0, 32);

    /* Вписывается в верхнюю хорду без обрезки углов + скролл при длинном ответе */
    lv_obj_t *box = lv_obj_create(scr);
    lv_obj_set_size(box, 272, 102);
    lv_obj_align(box, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_color(box, lv_color_hex(0x282828), 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 18, 0);
    lv_obj_set_style_pad_all(box, 10, 0);
    lv_obj_set_scroll_dir(box, LV_DIR_VER);

    s_lbl_sub = lv_label_create(box);
    lv_obj_set_width(s_lbl_sub, 248);
    lv_obj_set_height(s_lbl_sub, LV_SIZE_CONTENT);
    lv_label_set_long_mode(s_lbl_sub, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_lbl_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_lbl_sub, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(0xFFFFFF), 0);

    s_btn_ptt = lv_button_create(scr);
    lv_obj_set_size(s_btn_ptt, 126, 126);
    lv_obj_set_style_radius(s_btn_ptt, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_btn_ptt, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_width(s_btn_ptt, 4, 0);
    lv_obj_set_style_shadow_width(s_btn_ptt, 0, 0);
    lv_obj_align(s_btn_ptt, LV_ALIGN_CENTER, 0, 22);
    lv_obj_add_event_cb(s_btn_ptt, on_ptt, LV_EVENT_ALL, NULL);
    s_lbl_ptt = lv_label_create(s_btn_ptt);
    lv_obj_set_style_text_font(s_lbl_ptt, &font_apple_20, 0);
    lv_obj_center(s_lbl_ptt);

    /* Кнопка настройки Wi-Fi, если нет подключения к сети */
    s_btn_wifi = lv_button_create(scr);
    lv_obj_set_size(s_btn_wifi, 210, 54);
    lv_obj_set_style_radius(s_btn_wifi, 27, 0);
    lv_obj_set_style_bg_color(s_btn_wifi, lv_color_hex(0x0A84FF), 0);
    lv_obj_set_style_shadow_width(s_btn_wifi, 0, 0);
    lv_obj_align(s_btn_wifi, LV_ALIGN_CENTER, 0, 22);
    lv_obj_add_event_cb(s_btn_wifi, on_open_wifi, LV_EVENT_CLICKED, NULL);
    lv_obj_t *wl = lv_label_create(s_btn_wifi);
    lv_obj_set_style_text_font(wl, &font_apple_20, 0);
    lv_label_set_text(wl, "Настроить Wi-Fi");
    lv_obj_center(wl);

    s_btn_mic = lv_button_create(scr);
    lv_obj_set_size(s_btn_mic, 124, 38);
    lv_obj_set_style_radius(s_btn_mic, 19, 0);
    lv_obj_set_style_border_width(s_btn_mic, 2, 0);
    lv_obj_set_style_shadow_width(s_btn_mic, 0, 0);
    lv_obj_set_style_pad_hor(s_btn_mic, 4, 0);
    lv_obj_align(s_btn_mic, LV_ALIGN_BOTTOM_MID, -66, -72);
    lv_obj_add_event_cb(s_btn_mic, on_mic, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ml = lv_label_create(s_btn_mic);
    lv_obj_set_style_text_font(ml, &font_apple_20, 0);
    lv_obj_center(ml);

    s_btn_spk = lv_button_create(scr);
    lv_obj_set_size(s_btn_spk, 124, 38);
    lv_obj_set_style_radius(s_btn_spk, 19, 0);
    lv_obj_set_style_border_width(s_btn_spk, 2, 0);
    lv_obj_set_style_shadow_width(s_btn_spk, 0, 0);
    lv_obj_set_style_pad_hor(s_btn_spk, 4, 0);
    lv_obj_align(s_btn_spk, LV_ALIGN_BOTTOM_MID, 66, -72);
    lv_obj_add_event_cb(s_btn_spk, on_spk, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(s_btn_spk);
    lv_obj_set_style_text_font(sl, &font_apple_20, 0);
    lv_obj_center(sl);

    sync_toggles();
    ai_agent_open();
    s_tmr = lv_timer_create(ai_tick, 150, NULL);
    ai_tick(NULL);
}

void app_ai_close(void) { if (s_tmr) lv_timer_delete(s_tmr), s_tmr = NULL; ai_agent_close(); }
bool app_ai_button(int id) { if (id == PIP_BTN_PWR) { ai_agent_ptt(ai_agent_state() != AI_ST_LISTENING); return true; } return false; }
