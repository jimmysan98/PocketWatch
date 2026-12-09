/* ui/app_radar.c — нативный C-порт алгоритма Wi-Fi радара движения на 466x466 AMOLED */
#include "app_radar.h"
#include "board.h"
#include "voice.h"
#include "watch.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <math.h>
#include <string.h>

extern const lv_font_t font_apple_20;

#define RADAR_MAX_APS   24
#define BASELINE_SCANS  20
#define MOTION_DEV_DB   5.0f
#define MOTION_MIN_APS  2
#define CX              233
#define CY              233
#define MAX_R           162

typedef struct {
    uint8_t bssid[6];
    float baseline, cos_a, sin_a;
    int8_t rssi;
    uint16_t samples;
    bool alert, active;
} radar_ap_t;

static radar_ap_t s_aps[RADAR_MAX_APS];
static SemaphoreHandle_t s_mtx;
static TaskHandle_t s_task;
static volatile bool s_run;
static uint32_t s_scans, s_alerts;
static uint8_t s_ap_cnt, s_aff_cnt;
static float s_angle;

static lv_obj_t *s_hdr, *s_stats, *s_sweep, *s_dots[RADAR_MAX_APS];
static lv_point_precise_t s_pts[2];
static lv_timer_t *s_tmr;

static int ap_find_or_add(const uint8_t bssid[6])
{
    int empty = -1;
    for (int i = 0; i < RADAR_MAX_APS; i++) {
        if (s_aps[i].active && !memcmp(s_aps[i].bssid, bssid, 6)) return i;
        if (!s_aps[i].active && empty < 0) empty = i;
    }
    if (empty >= 0) {
        memset(&s_aps[empty], 0, sizeof(radar_ap_t));
        memcpy(s_aps[empty].bssid, bssid, 6);
        s_aps[empty].active = true;
        uint32_t h = (bssid[3] * 131u) ^ (bssid[4] * 37u) ^ bssid[5];
        float rad = (float)(h % 360) * 0.01745329f;
        s_aps[empty].cos_a = cosf(rad);
        s_aps[empty].sin_a = sinf(rad);
    }
    return empty;
}

static void radar_reset(void)
{
    if (s_mtx && xSemaphoreTake(s_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        memset(s_aps, 0, sizeof s_aps);
        s_scans = s_alerts = s_aff_cnt = 0;
        xSemaphoreGive(s_mtx);
    }
}

static void radar_scan_task(void *arg)
{
    (void)arg;
    /* Даём LVGL отрисовать первый кадр экрана до старта Wi-Fi/PHY калибровки */
    vTaskDelay(pdMS_TO_TICKS(120));
    if (!s_run) { s_task = NULL; vTaskDelete(NULL); return; }
    wifi_mgr_acquire(false);
    wifi_ap_record_t *recs = heap_caps_malloc(sizeof(wifi_ap_record_t) * RADAR_MAX_APS, MALLOC_CAP_SPIRAM);
    if (!recs) { wifi_mgr_release(); s_task = NULL; vTaskDelete(NULL); return; }
    wifi_scan_config_t cfg = {.show_hidden = true, .scan_type = WIFI_SCAN_TYPE_ACTIVE};

    while (s_run) {
        if (esp_wifi_scan_start(&cfg, true) == ESP_OK && s_run) {
            uint16_t n = RADAR_MAX_APS;
            esp_wifi_scan_get_ap_records(&n, recs);

            xSemaphoreTake(s_mtx, portMAX_DELAY);
            s_scans++; s_ap_cnt = (uint8_t)n;
            uint8_t aff = 0;
            for (int i = 0; i < RADAR_MAX_APS; i++) s_aps[i].alert = false;

            for (int i = 0; i < n; i++) {
                int idx = ap_find_or_add(recs[i].bssid);
                if (idx < 0) continue;
                radar_ap_t *a = &s_aps[idx];
                a->rssi = recs[i].rssi;
                if (a->samples == 0) a->baseline = (float)recs[i].rssi;
                else if (s_scans <= BASELINE_SCANS)
                    a->baseline += ((float)recs[i].rssi - a->baseline) / (float)(a->samples + 1);
                else {
                    if (fabsf((float)recs[i].rssi - a->baseline) > MOTION_DEV_DB) { a->alert = true; aff++; }
                    else a->baseline = a->baseline * 0.98f + (float)recs[i].rssi * 0.02f;
                }
                a->samples++;
            }
            s_aff_cnt = aff;
            if (s_scans > BASELINE_SCANS && aff >= MOTION_MIN_APS) {
                s_alerts++;
                if (audio_ctrl_spk_on()) voice_say(VOICE_OH);
            }
            xSemaphoreGive(s_mtx);
        }
        if (!s_run) break;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(power_mgr_is_eco() ? 3000 : 1500));
    }
    free(recs);
    wifi_mgr_release();
    s_task = NULL;
    vTaskDelete(NULL);
}

static void radar_tick(lv_timer_t *t)
{
    (void)t;
    s_angle += 0.08f;
    if (s_angle >= 6.283185f) s_angle -= 6.283185f;
    s_pts[0].x = CX; s_pts[0].y = CY;
    s_pts[1].x = CX + (lv_value_precise_t)(cosf(s_angle) * MAX_R);
    s_pts[1].y = CY + (lv_value_precise_t)(sinf(s_angle) * MAX_R);
    lv_line_set_points(s_sweep, s_pts, 2);

    if (xSemaphoreTake(s_mtx, 0) != pdTRUE) return;
    if (s_scans <= BASELINE_SCANS) {
        lv_label_set_text_fmt(s_hdr, "КАЛИБРОВКА %d%%", (int)(s_scans * 100 / BASELINE_SCANS));
        lv_obj_set_style_text_color(s_hdr, lv_color_hex(0xFF9F0A), 0);
    } else if (s_aff_cnt >= MOTION_MIN_APS) {
        lv_label_set_text_fmt(s_hdr, "ДВИЖЕНИЕ! (%u AP)", s_aff_cnt);
        lv_obj_set_style_text_color(s_hdr, lv_color_hex(0xFF453A), 0);
    } else {
        lv_label_set_text(s_hdr, "РАДАР: ЧИСТО");
        lv_obj_set_style_text_color(s_hdr, lv_color_hex(0x30D158), 0);
    }
    lv_label_set_text_fmt(s_stats, "AP:%u  СКАН:%lu  ТРЕВ:%lu", s_ap_cnt, (unsigned long)s_scans, (unsigned long)s_alerts);

    for (int i = 0; i < RADAR_MAX_APS; i++) {
        if (!s_aps[i].active) { lv_obj_add_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN); continue; }
        lv_obj_remove_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
        int rssi = s_aps[i].rssi;
        if (rssi > -30) rssi = -30;
        if (rssi < -90) rssi = -90;
        float r = 24.0f + (float)(-30 - rssi) / 60.0f * (MAX_R - 28.0f);
        int sz = s_aps[i].alert ? 15 : 9;
        lv_obj_set_size(s_dots[i], sz, sz);
        lv_obj_set_pos(s_dots[i], CX + (int)(s_aps[i].cos_a * r) - sz / 2, CY + (int)(s_aps[i].sin_a * r) - sz / 2);
        lv_obj_set_style_bg_color(s_dots[i], lv_color_hex(s_aps[i].alert ? 0xFF453A : 0x30D158), 0);
    }
    xSemaphoreGive(s_mtx);
}

static void on_reset_btn(lv_event_t *e) { (void)e; radar_reset(); }

void app_radar_open(lv_obj_t *scr)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    /* Предыдущая задача сканера могла ещё завершаться: ждём до 300 мс,
       чтобы не создать дублирующий "wifi_radar" и не перетереть TaskHandle. */
    for (int i = 0; i < 12 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(25));
    memset(s_aps, 0, sizeof s_aps);
    s_scans = s_alerts = s_aff_cnt = 0; s_run = true;

    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    const int diam[4] = {82, 162, 242, 324};
    for (int i = 0; i < 4; i++) {
        lv_obj_t *ring = lv_obj_create(scr);
        lv_obj_set_size(ring, diam[i], diam[i]); lv_obj_center(ring);
        lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_color(ring, lv_color_hex(0x103820), 0);
        lv_obj_set_style_border_width(ring, 1, 0);
        lv_obj_remove_flag(ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }

    static const lv_point_precise_t ch_h[2] = {{CX - MAX_R, CY}, {CX + MAX_R, CY}};
    static const lv_point_precise_t ch_v[2] = {{CX, CY - MAX_R}, {CX, CY + MAX_R}};
    for (int i = 0; i < 2; i++) {
        lv_obj_t *ln = lv_line_create(scr);
        lv_line_set_points(ln, i == 0 ? ch_h : ch_v, 2);
        lv_obj_set_style_line_color(ln, lv_color_hex(0x082818), 0);
        lv_obj_set_style_line_width(ln, 1, 0);
    }

    s_sweep = lv_line_create(scr);
    lv_obj_set_style_line_color(s_sweep, lv_color_hex(0x30D158), 0);
    lv_obj_set_style_line_width(s_sweep, 2, 0);

    for (int i = 0; i < RADAR_MAX_APS; i++) {
        s_dots[i] = lv_obj_create(scr);
        lv_obj_set_style_radius(s_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_dots[i], 0, 0);
        lv_obj_add_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_dots[i], LV_OBJ_FLAG_CLICKABLE);
    }

    s_hdr = lv_label_create(scr);
    lv_obj_set_style_text_font(s_hdr, &font_apple_20, 0);
    lv_obj_align(s_hdr, LV_ALIGN_TOP_MID, 0, 32);

    s_stats = lv_label_create(scr);
    lv_obj_set_style_text_font(s_stats, &font_apple_20, 0);
    lv_obj_set_style_text_color(s_stats, lv_color_hex(0x8E8E93), 0);
    lv_obj_align(s_stats, LV_ALIGN_BOTTOM_MID, 0, -80);

    lv_obj_t *btn = lv_button_create(scr);
    lv_obj_set_size(btn, 148, 36); lv_obj_set_style_radius(btn, 18, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x181818), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0x30D158), 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -36);
    lv_obj_add_event_cb(btn, on_reset_btn, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(btn);
    lv_obj_set_style_text_font(bl, &font_apple_20, 0);
    lv_label_set_text(bl, "СБРОС БАЗЫ");
    lv_obj_center(bl);

    s_tmr = lv_timer_create(radar_tick, 50, NULL);
    /* Повторно ждём выхода старой задачи непосредственно перед созданием: за время
       отрисовки экрана она могла завершиться — тогда создаём новую, иначе не дублируем. */
    for (int i = 0; i < 12 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(25));
    if (!s_task) {
        if (xTaskCreatePinnedToCore(radar_scan_task, "wifi_radar", 6144, NULL, 4, &s_task, 1) != pdPASS) s_task = NULL;
    }
}

void app_radar_close(void)
{
    s_run = false;
    if (s_tmr) lv_timer_delete(s_tmr), s_tmr = NULL;
    if (wifi_mgr_is_started()) esp_wifi_scan_stop();
    if (s_task) xTaskNotifyGive(s_task);
    for (int i = 0; i < 40 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(25));
}

bool app_radar_button(int id) { if (id == PIP_BTN_PWR) { radar_reset(); return true; } return false; }
