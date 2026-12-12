/* ui/app_ai.c — DeepSeek Chat/R1 (математика и физика) + голосовой ввод Deepgram/Groq без TTS */
#include "app_ai.h"
#include "board.h"
#include "shell.h"
#include "watch.h"
#include <stdio.h>
#include <string.h>

extern const lv_font_t font_apple_20, font_apple_28;
extern const lv_font_t lv_font_montserrat_24;

#define AI_UI_TXT_CAP 1536

static lv_obj_t *s_scr, *s_box;
static lv_obj_t *s_lbl_st, *s_lbl_sub, *s_btn_ptt, *s_lbl_ptt;
static lv_obj_t *s_btn_wifi, *s_btn_mic, *s_btn_text, *s_btn_mode, *s_lbl_mode, *s_btn_clr;
static lv_obj_t *s_ov, *s_ta, *s_kb; /* ленивый оверлей текстового ввода */
static lv_timer_t *s_tmr;
static int s_last_st = -1;
static int s_last_rec_t = -1;
static uint32_t s_text_revision;
static int8_t s_last_mic = -1, s_last_wifi = -1, s_last_r1 = -1;

static void sync_toggles(void)
{
    if (s_btn_mic) {
        int8_t m = audio_ctrl_mic_on() ? 1 : 0;
        if (m != s_last_mic) {
            s_last_mic = m;
            lv_obj_set_style_bg_color(s_btn_mic, lv_color_hex(m ? 0x202020 : 0x181818), 0);
            lv_obj_set_style_border_color(s_btn_mic, lv_color_hex(m ? 0x30D158 : 0xFF453A), 0);
            lv_obj_t *lbl = lv_obj_get_child(s_btn_mic, 0);
            if (lbl) {
                lv_obj_set_style_text_color(lbl, lv_color_hex(m ? 0x30D158 : 0xFF453A), 0);
                lv_label_set_text(lbl, m ? "МИКР\nВКЛ" : "МИКР\nВЫКЛ");
            }
        }
    }
    if (s_btn_mode && s_lbl_mode) {
        int8_t r1 = ai_agent_is_reasoner() ? 1 : 0;
        if (r1 != s_last_r1) {
            s_last_r1 = r1;
            lv_obj_set_style_bg_color(s_btn_mode, lv_color_hex(r1 ? 0x2D164D : 0x181818), 0);
            lv_obj_set_style_border_color(s_btn_mode, lv_color_hex(r1 ? 0xBF5AF2 : 0x282828), 0);
            lv_obj_set_style_text_color(s_lbl_mode, lv_color_hex(r1 ? 0xFFFFFF : 0x8E8E93), 0);
            lv_label_set_text(s_lbl_mode, r1 ? "R1" : "БЫСТРО");
        }
    }
}

static void ai_tick(lv_timer_t *t)
{
    (void)t;
    static const char *const NAMES[] = {
        "AI ВЫКЛ", "ПОДКЛЮЧЕНИЕ", "DEEPSEEK", "ЗАПИСЬ...", "ДУМАЮ...", "ОШИБКА"
    };
    static const uint32_t COLS[] = {
        0x808080, 0xFF9F0A, 0x30D158, 0xFF453A, 0x0A84FF, 0xFF453A
    };

    int st = ai_agent_state();
    if (st < AI_ST_OFF || st > AI_ST_ERROR) st = AI_ST_OFF;

    static char txt[AI_UI_TXT_CAP];
    int8_t has_net = wifi_mgr_is_connected() ? 1 : 0;

    if (st != s_last_st) {
        s_last_st = st;
        const char *st_name = (st == AI_ST_THINKING && ai_agent_is_reasoner()) ? "R1 ДУМАЕТ..." : NAMES[st];
        uint32_t st_col = (st == AI_ST_THINKING && ai_agent_is_reasoner()) ? 0xBF5AF2 : COLS[st];
        lv_label_set_text(s_lbl_st, st_name);
        lv_obj_set_style_text_color(s_lbl_st, lv_color_hex(st_col), 0);
        lv_obj_set_style_border_color(s_btn_ptt, lv_color_hex(st == AI_ST_LISTENING ? 0xFF453A : st_col), 0);
        lv_obj_set_style_bg_color(s_btn_ptt, lv_color_hex(st == AI_ST_LISTENING ? 0x282828 : 0x181818), 0);
        if (st == AI_ST_LISTENING) {
            s_last_rec_t = -2;
        } else {
            s_last_rec_t = -1;
            lv_label_set_text(s_lbl_ptt, "ГОВОРИТЬ");
        }
    }

    if (st == AI_ST_LISTENING) {
        uint32_t tenths = ai_agent_rec_ms() / 100u;
        if ((int)tenths != s_last_rec_t) {
            s_last_rec_t = (int)tenths;
            char rb[32];
            snprintf(rb, sizeof rb, "ЗАПИСЬ\n%u.%uс",
                     (unsigned)(tenths / 10u), (unsigned)(tenths % 10u));
            lv_label_set_text(s_lbl_ptt, rb);
        }
    }

    if (ai_agent_read_text(txt, sizeof txt, &s_text_revision)) {
        lv_label_set_text(s_lbl_sub, txt);
        if (s_box) lv_obj_scroll_to_y(s_box, 0, LV_ANIM_OFF);
    }

    if (has_net != s_last_wifi) {
        s_last_wifi = has_net;
        bool need_wifi_btn = (!has_net);
        lv_obj_set_flag(s_btn_wifi, LV_OBJ_FLAG_HIDDEN, !need_wifi_btn);
        lv_obj_set_flag(s_btn_ptt,  LV_OBJ_FLAG_HIDDEN, need_wifi_btn);
        lv_obj_set_flag(s_btn_mic,  LV_OBJ_FLAG_HIDDEN, need_wifi_btn);
        lv_obj_set_flag(s_btn_text, LV_OBJ_FLAG_HIDDEN, need_wifi_btn);
        lv_obj_set_flag(s_btn_mode, LV_OBJ_FLAG_HIDDEN, need_wifi_btn);
        lv_obj_set_flag(s_btn_clr,  LV_OBJ_FLAG_HIDDEN, need_wifi_btn);
    }

    sync_toggles();
}

/* ---------- ленивый текстовый ввод: оверлей + учебные пресеты + клавиатура ---------- */
static void close_text_ui(void)
{
    if (s_ov) lv_obj_add_flag(s_ov, LV_OBJ_FLAG_HIDDEN);
}

static void submit_ai_text(void)
{
    const char *txt = s_ta ? lv_textarea_get_text(s_ta) : NULL;
    if (txt && txt[0]) {
        ai_agent_submit_text(txt);
        power_mgr_boost(1000);
    }
    if (s_ta) lv_textarea_set_text(s_ta, "");
    close_text_ui();
}

static void on_text_kb(lv_event_t *e)
{
    watch_seen();
    power_mgr_boost(600);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) submit_ai_text();
    else if (code == LV_EVENT_CANCEL) close_text_ui();
}

static void on_text_ok(lv_event_t *e)     { (void)e; watch_seen(); submit_ai_text(); }
static void on_text_cancel(lv_event_t *e) { (void)e; watch_seen(); close_text_ui(); }

static void on_preset(lv_event_t *e)
{
    watch_seen();
    power_mgr_boost(1000);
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
    lv_obj_add_event_cb(s_ov, on_ov_gesture, LV_EVENT_GESTURE, NULL);

    lv_obj_t *ttl = lv_label_create(s_ov);
    lv_obj_set_style_text_font(ttl, &font_apple_20, 0);
    lv_obj_set_style_text_color(ttl, lv_color_hex(0xBF5AF2), 0);
    lv_label_set_text(ttl, "ЗАДАЧА / ФОРМУЛА");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 24);

    s_ta = lv_textarea_create(s_ov);
    lv_obj_set_size(s_ta, 306, 46);
    lv_obj_align(s_ta, LV_ALIGN_TOP_MID, 0, 54);
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_max_length(s_ta, 200);
    lv_textarea_set_placeholder_text(s_ta, "Запрос...");
    lv_obj_set_style_text_font(s_ta, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_ta, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_color(s_ta, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_color(s_ta, lv_color_hex(0xBF5AF2), 0);
    lv_obj_set_style_border_width(s_ta, 2, 0);
    lv_obj_set_style_radius(s_ta, 12, 0);

    /* 3 учебные быстрые кнопки */
    static const char *const PRESETS[3] = {"Формула", "Проще", "Ответ в СИ"};
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_button_create(s_ov);
        lv_obj_set_size(b, 108, 34);
        lv_obj_set_style_radius(b, 17, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x202020), 0);
        lv_obj_set_style_border_color(b, lv_color_hex(0xBF5AF2), 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_align(b, LV_ALIGN_TOP_MID, (i - 1) * 114, 108);
        lv_obj_add_event_cb(b, on_preset, LV_EVENT_CLICKED, (void *)PRESETS[i]);
        lv_obj_t *bl = lv_label_create(b);
        lv_obj_set_style_text_font(bl, &font_apple_20, 0);
        lv_obj_set_style_text_color(bl, lv_color_hex(0xFFFFFF), 0);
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
    lv_obj_set_style_border_color(b_cancel, lv_color_hex(0x282828), 0);
    lv_obj_set_style_border_width(b_cancel, 1, 0);
    lv_obj_set_style_shadow_width(b_cancel, 0, 0);
    lv_obj_align(b_cancel, LV_ALIGN_BOTTOM_MID, -66, -34);
    lv_obj_add_event_cb(b_cancel, on_text_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(b_cancel);
    lv_obj_set_style_text_font(cl, &font_apple_20, 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(0xFFFFFF), 0);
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
    lv_obj_set_style_text_color(ol, lv_color_hex(0xFFFFFF), 0);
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
    power_mgr_boost(1000);
}

static void on_text_btn(lv_event_t *e) { (void)e; watch_seen(); power_mgr_boost(800); open_text_ui(); }

/* ---------- обработчики кнопок ---------- */
static void on_ptt(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED) {
        watch_seen();
        power_mgr_boost(1500);
        lv_obj_set_style_bg_color(s_btn_ptt, lv_color_hex(0x282828), 0);
        ai_agent_ptt(true);
    } else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) {
        lv_obj_set_style_bg_color(s_btn_ptt, lv_color_hex(0x181818), 0);
        ai_agent_ptt(false);
    }
}

static void open_wifi_async(void *p) { (void)p; shell_open("wifi"); }
static void on_open_wifi(lv_event_t *e) { (void)e; watch_seen(); lv_async_call(open_wifi_async, NULL); }
static void on_mic(lv_event_t *e)       { (void)e; watch_seen(); audio_ctrl_set_mic(!audio_ctrl_mic_on()); sync_toggles(); }
static void on_mode(lv_event_t *e)      { (void)e; watch_seen(); power_mgr_boost(600); ai_agent_set_reasoner(!ai_agent_is_reasoner()); sync_toggles(); }
static void on_clear(lv_event_t *e)     { (void)e; watch_seen(); power_mgr_boost(600); ai_agent_clear_history(); }

void app_ai_open(lv_obj_t *scr)
{
    s_scr = scr;
    s_ov = NULL;
    s_ta = NULL;
    s_kb = NULL;
    s_last_st = -1;
    s_last_rec_t = -1;
    s_text_revision = 0;
    s_last_mic = -1;
    s_last_wifi = -1;
    s_last_r1 = -1;

    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);

    s_lbl_st = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_st, &font_apple_20, 0);
    lv_obj_align(s_lbl_st, LV_ALIGN_TOP_MID, 0, 22);

    /* Просторное прокручиваемое окно формул и решений (308x156, выравнивание влево) */
    s_box = lv_obj_create(scr);
    lv_obj_set_size(s_box, 308, 156);
    lv_obj_align(s_box, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_set_style_bg_color(s_box, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_color(s_box, lv_color_hex(0x282828), 0);
    lv_obj_set_style_border_width(s_box, 1, 0);
    lv_obj_set_style_radius(s_box, 18, 0);
    lv_obj_set_style_pad_hor(s_box, 12, 0);
    lv_obj_set_style_pad_ver(s_box, 8, 0);
    lv_obj_set_scroll_dir(s_box, LV_DIR_VER);

    s_lbl_sub = lv_label_create(s_box);
    lv_obj_set_width(s_lbl_sub, 282);
    lv_obj_set_height(s_lbl_sub, LV_SIZE_CONTENT);
    lv_label_set_long_mode(s_lbl_sub, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_lbl_sub, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_font(s_lbl_sub, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_lbl_sub, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_line_space(s_lbl_sub, 2, 0);

    /* Центральная круглая кнопка ГОВОРИТЬ (100x100) */
    s_btn_ptt = lv_button_create(scr);
    lv_obj_set_size(s_btn_ptt, 100, 100);
    lv_obj_set_style_radius(s_btn_ptt, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_btn_ptt, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_width(s_btn_ptt, 4, 0);
    lv_obj_set_style_shadow_width(s_btn_ptt, 0, 0);
    lv_obj_set_style_pad_all(s_btn_ptt, 0, 0);
    lv_obj_align(s_btn_ptt, LV_ALIGN_TOP_MID, 0, 226);
    lv_obj_add_event_cb(s_btn_ptt, on_ptt, LV_EVENT_ALL, NULL);
    s_lbl_ptt = lv_label_create(s_btn_ptt);
    lv_obj_set_style_text_font(s_lbl_ptt, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_lbl_ptt, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_align(s_lbl_ptt, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_lbl_ptt, "ГОВОРИТЬ");
    lv_obj_center(s_lbl_ptt);

    /* Левая капсула: МИКР (вкл/выкл) */
    s_btn_mic = lv_button_create(scr);
    lv_obj_set_size(s_btn_mic, 104, 48);
    lv_obj_set_style_radius(s_btn_mic, 24, 0);
    lv_obj_set_style_border_width(s_btn_mic, 2, 0);
    lv_obj_set_style_shadow_width(s_btn_mic, 0, 0);
    lv_obj_set_style_pad_all(s_btn_mic, 0, 0);
    lv_obj_align(s_btn_mic, LV_ALIGN_TOP_MID, -114, 252);
    lv_obj_add_event_cb(s_btn_mic, on_mic, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ml = lv_label_create(s_btn_mic);
    lv_obj_set_style_text_font(ml, &font_apple_20, 0);
    lv_obj_set_style_text_align(ml, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(ml, -2, 0);
    lv_obj_center(ml);

    /* Правая капсула: ТЕКСТ */
    s_btn_text = lv_button_create(scr);
    lv_obj_set_size(s_btn_text, 104, 48);
    lv_obj_set_style_radius(s_btn_text, 24, 0);
    lv_obj_set_style_bg_color(s_btn_text, lv_color_hex(0x202020), 0);
    lv_obj_set_style_border_color(s_btn_text, lv_color_hex(0xBF5AF2), 0);
    lv_obj_set_style_border_width(s_btn_text, 2, 0);
    lv_obj_set_style_shadow_width(s_btn_text, 0, 0);
    lv_obj_set_style_pad_all(s_btn_text, 0, 0);
    lv_obj_align(s_btn_text, LV_ALIGN_TOP_MID, 114, 252);
    lv_obj_add_event_cb(s_btn_text, on_text_btn, LV_EVENT_CLICKED, NULL);
    lv_obj_t *tl = lv_label_create(s_btn_text);
    lv_obj_set_style_text_font(tl, &font_apple_20, 0);
    lv_obj_set_style_text_color(tl, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(tl, "ТЕКСТ");
    lv_obj_center(tl);

    /* Нижний ряд: БЫСТРО/R1 + СБРОС (не перекрывают круглую кнопку ГОВОРИТЬ) */
    s_btn_mode = lv_button_create(scr);
    lv_obj_set_size(s_btn_mode, 116, 36);
    lv_obj_set_style_radius(s_btn_mode, 18, 0);
    lv_obj_set_style_border_width(s_btn_mode, 2, 0);
    lv_obj_set_style_shadow_width(s_btn_mode, 0, 0);
    lv_obj_set_style_pad_all(s_btn_mode, 0, 0);
    lv_obj_align(s_btn_mode, LV_ALIGN_TOP_MID, -64, 338);
    lv_obj_add_event_cb(s_btn_mode, on_mode, LV_EVENT_CLICKED, NULL);
    s_lbl_mode = lv_label_create(s_btn_mode);
    lv_obj_set_style_text_font(s_lbl_mode, &font_apple_20, 0);
    lv_obj_center(s_lbl_mode);

    s_btn_clr = lv_button_create(scr);
    lv_obj_set_size(s_btn_clr, 100, 36);
    lv_obj_set_style_radius(s_btn_clr, 18, 0);
    lv_obj_set_style_bg_color(s_btn_clr, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_color(s_btn_clr, lv_color_hex(0x282828), 0);
    lv_obj_set_style_border_width(s_btn_clr, 1, 0);
    lv_obj_set_style_shadow_width(s_btn_clr, 0, 0);
    lv_obj_set_style_pad_all(s_btn_clr, 0, 0);
    lv_obj_align(s_btn_clr, LV_ALIGN_TOP_MID, 60, 338);
    lv_obj_add_event_cb(s_btn_clr, on_clear, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(s_btn_clr);
    lv_obj_set_style_text_font(cl, &font_apple_20, 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(0x8E8E93), 0);
    lv_label_set_text(cl, "СБРОС");
    lv_obj_center(cl);

    /* Кнопка настройки Wi-Fi, если нет подключения к сети */
    s_btn_wifi = lv_button_create(scr);
    lv_obj_set_size(s_btn_wifi, 220, 54);
    lv_obj_set_style_radius(s_btn_wifi, 27, 0);
    lv_obj_set_style_bg_color(s_btn_wifi, lv_color_hex(0x0A84FF), 0);
    lv_obj_set_style_shadow_width(s_btn_wifi, 0, 0);
    lv_obj_align(s_btn_wifi, LV_ALIGN_TOP_MID, 0, 254);
    lv_obj_add_event_cb(s_btn_wifi, on_open_wifi, LV_EVENT_CLICKED, NULL);
    lv_obj_t *wl = lv_label_create(s_btn_wifi);
    lv_obj_set_style_text_font(wl, &font_apple_20, 0);
    lv_obj_set_style_text_color(wl, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(wl, "Настроить Wi-Fi");
    lv_obj_center(wl);

    sync_toggles();
    ai_agent_open();
    s_tmr = lv_timer_create(ai_tick, 100, NULL);
    ai_tick(NULL);
}

void app_ai_close(void)
{
    if (s_tmr) {
        lv_timer_delete(s_tmr);
        s_tmr = NULL;
    }
    s_scr = NULL;
    s_box = NULL;
    s_lbl_st = NULL;
    s_lbl_sub = NULL;
    s_btn_ptt = NULL;
    s_lbl_ptt = NULL;
    s_btn_wifi = NULL;
    s_btn_mic = NULL;
    s_btn_text = NULL;
    s_btn_mode = NULL;
    s_lbl_mode = NULL;
    s_btn_clr = NULL;
    s_ov = NULL;
    s_ta = NULL;
    s_kb = NULL;
    ai_agent_close();
}

bool app_ai_button(int id)
{
    if (s_ov && !lv_obj_has_flag(s_ov, LV_OBJ_FLAG_HIDDEN)) {
        if (id == PIP_BTN_BOOT) {
            close_text_ui();
            return true;
        }
        if (id == PIP_BTN_PWR) {
            submit_ai_text();
            return true;
        }
    }
    if (id == PIP_BTN_PWR) {
        watch_seen();
        ai_agent_ptt(ai_agent_state() != AI_ST_LISTENING);
        return true;
    }
    return false;
}
