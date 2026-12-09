/* ui/app_ai.c — DeepSeek AI: голосовой PTT + текстовый чат с экранной клавиатурой */
#include "app_ai.h"
#include "board.h"
#include "shell.h"
#include "watch.h"
#include <stdio.h>
#include <string.h>

extern const lv_font_t font_apple_20, font_apple_28;
extern const lv_font_t lv_font_montserrat_24;

static lv_obj_t *s_scr;
static lv_obj_t *s_lbl_st, *s_lbl_sub, *s_btn_ptt, *s_lbl_ptt, *s_btn_wifi, *s_btn_mic, *s_btn_spk, *s_btn_text;
static lv_obj_t *s_ov, *s_ta, *s_kb; /* оверлей текстового ввода */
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
    char txt[384];
    ai_agent_copy_text(txt, sizeof txt);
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
        lv_label_set_text(s_lbl_sub, s_last_txt);
    }
    if (has_net != s_last_wifi) {
        s_last_wifi = has_net;
        bool need_wifi_btn = (!has_net);
        lv_obj_set_flag(s_btn_wifi, LV_OBJ_FLAG_HIDDEN, !need_wifi_btn);
        lv_obj_set_flag(s_btn_ptt, LV_OBJ_FLAG_HIDDEN, need_wifi_btn);
        if (s_btn_text) lv_obj_set_flag(s_btn_text, LV_OBJ_FLAG_HIDDEN, need_wifi_btn);
    }
    sync_toggles();
}

/* ---------- текстовый ввод: оверлей + системная клавиатура ---------- */
static void close_text_ui(void)
{
    if (s_ov) lv_obj_add_flag(s_ov, LV_OBJ_FLAG_HIDDEN);
}

static void submit_ai_text(void)
{
    const char *txt = s_ta ? lv_textarea_get_text(s_ta) : NULL;
    if (txt && txt[0]) {
        ai_agent_submit_text(txt);
        power_mgr_boost(800);
    }
    if (s_ta) lv_textarea_set_text(s_ta, "");
    close_text_ui();
}

static void on_text_kb(lv_event_t *e)
{
    watch_seen();
    power_mgr_boost(400);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) submit_ai_text();
    else if (code == LV_EVENT_CANCEL) close_text_ui();
}

static void on_text_ok(lv_event_t *e)     { (void)e; watch_seen(); submit_ai_text(); }
static void on_text_cancel(lv_event_t *e) { (void)e; watch_seen(); close_text_ui(); }

static void on_preset(lv_event_t *e)
{
    watch_seen();
    power_mgr_boost(800);
    const char *preset = (const char *)lv_event_get_user_data(e);
    if (preset) ai_agent_submit_text(preset);
    if (s_ta) lv_textarea_set_text(s_ta, "");
    close_text_ui();
}

static void on_ov_gesture(lv_event_t *e) { lv_event_stop_bubbling(e); }

static void ensure_text_ui(void)
{
    if (s_ov || !s_scr) return;
    s_ov = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_ov);
    lv_obj_set_size(s_ov, 466, 466);
    lv_obj_set_style_bg_color(s_ov, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_ov, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_ov, on_ov_gesture, LV_EVENT_GESTURE, NULL); /* свайп не должен закрывать чат */

    lv_obj_t *ttl = lv_label_create(s_ov);
    lv_obj_set_style_text_font(ttl, &font_apple_20, 0);
    lv_obj_set_style_text_color(ttl, lv_color_hex(0xBF5AF2), 0);
    lv_label_set_text(ttl, "СПРОСИТЕ DEEPSEEK");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 24);

    s_ta = lv_textarea_create(s_ov);
    lv_obj_set_size(s_ta, 306, 46);
    lv_obj_align(s_ta, LV_ALIGN_TOP_MID, 0, 54);
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_max_length(s_ta, 200);
    lv_textarea_set_placeholder_text(s_ta, "Сообщение...");
    lv_obj_set_style_text_font(s_ta, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_ta, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_color(s_ta, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_color(s_ta, lv_color_hex(0xBF5AF2), 0);
    lv_obj_set_style_border_width(s_ta, 2, 0);
    lv_obj_set_style_radius(s_ta, 12, 0);

    /* 3 пресета для проверки чата в один тап */
    static const char *const PRESETS[3] = {"Привет", "Погода", "Факт"};
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_button_create(s_ov);
        lv_obj_set_size(b, 92, 34);
        lv_obj_set_style_radius(b, 17, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x2A1F3D), 0);
        lv_obj_set_style_border_color(b, lv_color_hex(0xBF5AF2), 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_align(b, LV_ALIGN_TOP_MID, (i - 1) * 100, 108);
        lv_obj_add_event_cb(b, on_preset, LV_EVENT_CLICKED, (void *)PRESETS[i]);
        lv_obj_t *bl = lv_label_create(b);
        lv_obj_set_style_text_font(bl, &font_apple_20, 0);
        lv_label_set_text(bl, PRESETS[i]);
        lv_obj_center(bl);
    }

    s_kb = lv_keyboard_create(s_ov);
    lv_obj_set_size(s_kb, 356, 180);
    lv_obj_align(s_kb, LV_ALIGN_CENTER, 0, 40);
    lv_keyboard_set_textarea(s_kb, s_ta);
    lv_obj_set_style_text_font(s_kb, &lv_font_montserrat_24, 0);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x202020), LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_kb, lv_color_hex(0xFFFFFF), LV_PART_ITEMS);
    lv_obj_set_style_radius(s_kb, 8, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0xBF5AF2), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_border_width(s_kb, 0, LV_PART_ITEMS);
    lv_obj_add_event_cb(s_kb, on_text_kb, LV_EVENT_ALL, NULL);

    lv_obj_t *b_cancel = lv_button_create(s_ov);
    lv_obj_set_size(b_cancel, 118, 38);
    lv_obj_set_style_radius(b_cancel, 19, 0);
    lv_obj_set_style_bg_color(b_cancel, lv_color_hex(0x202020), 0);
    lv_obj_set_style_shadow_width(b_cancel, 0, 0);
    lv_obj_align(b_cancel, LV_ALIGN_BOTTOM_MID, -66, -34);
    lv_obj_add_event_cb(b_cancel, on_text_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(b_cancel);
    lv_obj_set_style_text_font(cl, &font_apple_20, 0);
    lv_label_set_text(cl, "Отмена");
    lv_obj_center(cl);

    lv_obj_t *b_ok = lv_button_create(s_ov);
    lv_obj_set_size(b_ok, 118, 38);
    lv_obj_set_style_radius(b_ok, 19, 0);
    lv_obj_set_style_bg_color(b_ok, lv_color_hex(0xBF5AF2), 0);
    lv_obj_set_style_shadow_width(b_ok, 0, 0);
    lv_obj_align(b_ok, LV_ALIGN_BOTTOM_MID, 66, -34);
    lv_obj_add_event_cb(b_ok, on_text_ok, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ol = lv_label_create(b_ok);
    lv_obj_set_style_text_font(ol, &font_apple_20, 0);
    lv_label_set_text(ol, "Отпр.");
    lv_obj_center(ol);
}

static void open_text_ui(void)
{
    ensure_text_ui();
    if (!s_ov) return;
    lv_textarea_set_text(s_ta, "");
    lv_keyboard_set_mode(s_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_obj_remove_flag(s_ov, LV_OBJ_FLAG_HIDDEN);
    power_mgr_boost(800);
}

static void on_text_btn(lv_event_t *e) { (void)e; watch_seen(); power_mgr_boost(600); open_text_ui(); }

/* ---------- остальные обработчики ---------- */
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
    s_scr = scr;
    s_ov = NULL;
    s_ta = NULL;
    s_kb = NULL;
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

    /* Текстовая кнопка: доступна сразу, как только есть Wi-Fi */
    s_btn_text = lv_button_create(scr);
    lv_obj_set_size(s_btn_text, 132, 34);
    lv_obj_set_style_radius(s_btn_text, 17, 0);
    lv_obj_set_style_bg_color(s_btn_text, lv_color_hex(0x2A1F3D), 0);
    lv_obj_set_style_border_color(s_btn_text, lv_color_hex(0x64D2FF), 0);
    lv_obj_set_style_border_width(s_btn_text, 2, 0);
    lv_obj_set_style_shadow_width(s_btn_text, 0, 0);
    lv_obj_align(s_btn_text, LV_ALIGN_BOTTOM_MID, 0, -106);
    lv_obj_add_event_cb(s_btn_text, on_text_btn, LV_EVENT_CLICKED, NULL);
    lv_obj_t *tl = lv_label_create(s_btn_text);
    lv_obj_set_style_text_font(tl, &font_apple_20, 0);
    lv_label_set_text(tl, "ТЕКСТ");
    lv_obj_center(tl);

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
    lv_obj_align(s_btn_mic, LV_ALIGN_BOTTOM_MID, -66, -58);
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
    lv_obj_align(s_btn_spk, LV_ALIGN_BOTTOM_MID, 66, -58);
    lv_obj_add_event_cb(s_btn_spk, on_spk, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(s_btn_spk);
    lv_obj_set_style_text_font(sl, &font_apple_20, 0);
    lv_obj_center(sl);

    sync_toggles();
    ensure_text_ui();
    ai_agent_open();
    s_tmr = lv_timer_create(ai_tick, 150, NULL);
    ai_tick(NULL);
}

void app_ai_close(void)
{
    if (s_tmr) lv_timer_delete(s_tmr), s_tmr = NULL;
    s_scr = NULL; s_lbl_st = NULL; s_lbl_sub = NULL; s_btn_ptt = NULL; s_lbl_ptt = NULL;
    s_btn_wifi = NULL; s_btn_mic = NULL; s_btn_spk = NULL; s_btn_text = NULL;
    s_ov = NULL; s_ta = NULL; s_kb = NULL;
    ai_agent_close();
}

bool app_ai_button(int id)
{
    if (s_ov && !lv_obj_has_flag(s_ov, LV_OBJ_FLAG_HIDDEN)) {
        if (id == PIP_BTN_BOOT) { close_text_ui(); return true; }
        if (id == PIP_BTN_PWR)  { submit_ai_text(); return true; }
    }
    if (id == PIP_BTN_PWR) { ai_agent_ptt(ai_agent_state() != AI_ST_LISTENING); return true; }
    return false;
}
