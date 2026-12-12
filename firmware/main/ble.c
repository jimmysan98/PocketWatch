/* Android BLE (NimBLE GATT Server + CTS Client + Gadgetbridge/NUS) for PocketWatch. */
#include "board.h"
#include "command_line.h"
#include "phone.h"
#include "shell.h"
#include "watch.h"
#include "weather.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "android_ble";
void ble_store_config_init(void);

static const ble_uuid128_t SVC_AND = BLE_UUID128_INIT(
    0x9e,0xca,0xdc,0x24,0x0e,0xe5,0xa9,0xe0,0x93,0xf3,0xa3,0xb5,0x01,0x00,0x40,0x6e);
static const ble_uuid128_t CHR_AND_RX = BLE_UUID128_INIT(
    0x9e,0xca,0xdc,0x24,0x0e,0xe5,0xa9,0xe0,0x93,0xf3,0xa3,0xb5,0x02,0x00,0x40,0x6e);
static const ble_uuid128_t CHR_AND_TX = BLE_UUID128_INIT(
    0x9e,0xca,0xdc,0x24,0x0e,0xe5,0xa9,0xe0,0x93,0xf3,0xa3,0xb5,0x03,0x00,0x40,0x6e);

static const ble_uuid128_t SVC_DBG = BLE_UUID128_INIT(
    0x01,0x00,0x00,0x00,0x54,0x45,0x50,0x59,0x45,0x4b,0x47,0x42,0x44,0x50,0x49,0x50);
static const ble_uuid128_t CHR_DBG_RX = BLE_UUID128_INIT(
    0x02,0x00,0x00,0x00,0x54,0x45,0x50,0x59,0x45,0x4b,0x47,0x42,0x44,0x50,0x49,0x50);
static const ble_uuid128_t CHR_DBG_TX = BLE_UUID128_INIT(
    0x03,0x00,0x00,0x00,0x54,0x45,0x50,0x59,0x45,0x4b,0x47,0x42,0x44,0x50,0x49,0x50);

static const ble_uuid16_t UUID_CTS      = BLE_UUID16_INIT(0x1805);
static const ble_uuid16_t UUID_CTS_TIME = BLE_UUID16_INIT(0x2A2B);
static const ble_uuid16_t UUID_CTS_LOC  = BLE_UUID16_INIT(0x2A0F);
static const ble_uuid16_t UUID_CCCD     = BLE_UUID16_INIT(0x2902);

static uint16_t s_phone_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_dbg_conn   = BLE_HS_CONN_HANDLE_NONE;
static command_line_t s_dbg_line;
static uint16_t h_and_tx, h_dbg_tx, h_bat, h_cts_ct;
static uint8_t  s_own_addr_type;
static bool     s_quiet = false, s_adv = false, s_synced = false;
static bool     s_and_sub = false, s_and_rx_seen = false;
static int64_t  s_conn_since = 0, s_dbg_since = 0;

/* Последовательный CTS GATT-клиент к телефону (0x1805 -> 0x2A0F / 0x2A2B) */
static struct {
    uint16_t conn, svc_s, svc_e, h_lt, h_ct, h_cccd;
    uint8_t  step, retries;
    bool     active, got_cts;
} s_cts = {.conn = BLE_HS_CONN_HANDLE_NONE};
static struct ble_npl_callout s_cts_timer;

/* Склейка фрагментов Android/Gadgetbridge-команд (BLE MTU 20..512 байт) */
static char s_and_rx[769];
static int  s_and_len = 0;
static int64_t s_and_last_us = 0;

/* Последнее локальное время из CTS (для пересчёта UTC при позднем обновлении tz) */
static int64_t s_last_cts_local = 0;
static int64_t s_last_cts_local_us = 0;

static void advertise(void);

static int64_t civil_to_unix(int y, int m, int d, int hh, int mm, int ss)
{
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return days * 86400LL + (int64_t)hh * 3600LL + (int64_t)mm * 60LL + ss;
}

static bool apply_cts_payload(const uint8_t *v, uint16_t n, const char *src)
{
    if (!v || n < 7) return false;
    int yr = v[0] | (v[1] << 8);
    int mo = v[2], md = v[3], hh = v[4], mm = v[5], ss = v[6];
    if (yr < 2025 || yr > 2099 || mo < 1 || mo > 12 || md < 1 || md > 31 || hh > 23 || mm > 59 || ss > 59) return false;
    int64_t local_s = civil_to_unix(yr, mo, md, hh, mm, ss);
    s_last_cts_local = local_s;
    s_last_cts_local_us = esp_timer_get_time();
    int64_t utc = local_s - (int64_t)tz_min * 60LL;
    if (utc < 1735689600LL) return false;
    time_set_unix(utc);
    ui_lock(); shell_time(utc, tz_min); ui_unlock();
    s_cts.got_cts = true;
    ESP_LOGI(TAG, "Time synced via %s: %04d-%02d-%02d %02d:%02d:%02d (tz=%d)", src, yr, mo, md, hh, mm, ss, tz_min);
    return true;
}

bool ble_android_connected(void)  { return s_phone_conn != BLE_HS_CONN_HANDLE_NONE; }
bool ble_android_subscribed(void) { return s_phone_conn != BLE_HS_CONN_HANDLE_NONE && s_and_sub; }

void ble_android_send_json(const char *json)
{
    if (s_phone_conn == BLE_HS_CONN_HANDLE_NONE || !json) return;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(json, strlen(json));
    if (om) ble_gatts_notify_custom(s_phone_conn, h_and_tx, om);
}

void ble_request_phone_time(void)
{
    if (s_phone_conn != BLE_HS_CONN_HANDLE_NONE && s_and_sub) ble_android_send_json("{\"c\":\"sync_time\"}\n");
}

void ble_set_low_power(bool low_power)
{
    if (s_phone_conn == BLE_HS_CONN_HANDLE_NONE) return;
    /* Не дёргаем параметры соединения первые 5 с после коннекта: рвёт MTU/CTS-согласование */
    if (s_conn_since && esp_timer_get_time() - s_conn_since < 5000000LL) return;
    struct ble_gap_upd_params p = low_power
        ? (struct ble_gap_upd_params){.itvl_min = 80, .itvl_max = 160, .latency = 4, .supervision_timeout = 600}
        : (struct ble_gap_upd_params){.itvl_min = 12, .itvl_max = 24,  .latency = 0, .supervision_timeout = 400};
    ble_gap_update_params(s_phone_conn, &p);
}

/* ---------- CTS GATT client state machine ---------- */
static void cts_step(void);

static int on_cts_svc(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *arg)
{
    (void)conn; (void)arg;
    if (!err->status && svc) s_cts.svc_s = svc->start_handle, s_cts.svc_e = svc->end_handle;
    if (err->status) cts_step();
    return 0;
}

static int on_cts_chr(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *c, void *arg)
{
    (void)conn; (void)arg;
    if (!err->status && c) {
        if (!ble_uuid_cmp(&c->uuid.u, &UUID_CTS_TIME.u)) s_cts.h_ct = c->val_handle;
        else if (!ble_uuid_cmp(&c->uuid.u, &UUID_CTS_LOC.u)) s_cts.h_lt = c->val_handle;
    }
    if (err->status) cts_step();
    return 0;
}

static int on_cts_attr(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    (void)conn;
    uint8_t v[12] = {0};
    uint16_t n = 0;
    if (!err->status && attr && attr->om) ble_hs_mbuf_to_flat(attr->om, v, sizeof v, &n);
    if (!err->status && arg == &s_cts.h_lt && n >= 2) {
        int dst = (v[1] <= 8) ? v[1] : 0; /* 0xFF = unknown in Bluetooth CTS Local Time Info */
        tz_save(((int8_t)v[0] + dst) * 15);
    } else if (!err->status && arg == &s_cts.h_ct && n >= 7) {
        apply_cts_payload(v, n, "BLE CTS");
    }
    if (err->status != BLE_HS_EDONE) cts_step();
    return 0;
}

static int on_cts_dsc(uint16_t conn, const struct ble_gatt_error *err, uint16_t chr, const struct ble_gatt_dsc *d, void *arg)
{
    (void)conn; (void)chr; (void)arg;
    if (!err->status && d && !s_cts.h_cccd && !ble_uuid_cmp(&d->uuid.u, &UUID_CCCD.u)) s_cts.h_cccd = d->handle;
    if (err->status) cts_step();
    return 0;
}

static int on_cts_sub(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    (void)conn; (void)err; (void)attr; (void)arg;
    cts_step();
    return 0;
}

static void cts_step(void)
{
    if (!s_cts.active || s_cts.conn == BLE_HS_CONN_HANDLE_NONE) return;
    for (;;) {
        bool started = false;
        switch (s_cts.step++) {
        case 0:
            s_cts.svc_s = s_cts.svc_e = s_cts.h_lt = s_cts.h_ct = s_cts.h_cccd = 0;
            started = !ble_gattc_disc_svc_by_uuid(s_cts.conn, &UUID_CTS.u, on_cts_svc, NULL);
            break;
        case 1:
            started = s_cts.svc_s && !ble_gattc_disc_all_chrs(s_cts.conn, s_cts.svc_s, s_cts.svc_e, on_cts_chr, NULL);
            break;
        case 2:
            started = s_cts.h_lt && !ble_gattc_read(s_cts.conn, s_cts.h_lt, on_cts_attr, &s_cts.h_lt);
            break;
        case 3:
            started = s_cts.h_ct && !ble_gattc_read(s_cts.conn, s_cts.h_ct, on_cts_attr, &s_cts.h_ct);
            break;
        case 4:
            started = s_cts.h_ct && s_cts.svc_e >= s_cts.h_ct &&
                      !ble_gattc_disc_all_dscs(s_cts.conn, s_cts.h_ct, s_cts.svc_e, on_cts_dsc, NULL);
            break;
        case 5: {
            static const uint8_t on[2] = {1, 0};
            started = s_cts.h_cccd && !ble_gattc_write_flat(s_cts.conn, s_cts.h_cccd, on, 2, on_cts_sub, NULL);
            break;
        }
        case 6:
            s_cts.active = false;
            if (!s_cts.h_ct && s_cts.retries++ < 2) {
                ble_npl_callout_reset(&s_cts_timer, ble_npl_time_ms_to_ticks32(2000));
            }
            return;
        default:
            s_cts.active = false;
            return;
        }
        if (started) return;
    }
}

static void cts_start_discovery(uint16_t conn)
{
    if (conn == BLE_HS_CONN_HANDLE_NONE) return;
    if (s_cts.active && s_cts.conn == conn) return;
    s_cts.conn = conn;
    s_cts.step = 0;
    s_cts.active = true;
    cts_step();
}

static void on_cts_timer(struct ble_npl_event *ev)
{
    (void)ev;
    if (s_phone_conn != BLE_HS_CONN_HANDLE_NONE && !s_cts.active && !s_cts.got_cts) {
        cts_start_discovery(s_phone_conn);
    }
}

/* ---------- Android JSON & Gadgetbridge frame handling ---------- */
static void handle_android_json(const char *s, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(s, len);
    if (!root) return;
    const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(root, "t"));
    if (!t) { cJSON_Delete(root); return; }

    if (!strcmp(t, "time")) {
        int64_t ts = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItem(root, "ts"));
        cJSON *tz = cJSON_GetObjectItem(root, "tz");
        if (cJSON_IsNumber(tz)) tz_save(tz->valueint);
        if (ts > 1735689600LL) {
            time_set_unix(ts);
            ui_lock(); shell_time(ts, tz_min); ui_unlock();
            ESP_LOGI(TAG, "Phone time synced via JSON: ts=%lld tz=%d", (long long)ts, tz_min);
        }
    } else if (!strcmp(t, "weather")) {
        cJSON *tj  = cJSON_GetObjectItem(root, "temp");
        float temp = cJSON_IsNumber(tj) ? (float)tj->valuedouble : 0.0f;
        if (temp > 200.0f) temp -= 273.15f; /* Gadgetbridge sends Kelvin */
        cJSON *fj  = cJSON_GetObjectItem(root, "feel");
        float feel = cJSON_IsNumber(fj) ? (float)fj->valuedouble : temp;
        if (feel > 200.0f) feel -= 273.15f;
        int hum    = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(root, "hum"));
        float wind = (float)cJSON_GetNumberValue(cJSON_GetObjectItem(root, "wind"));
        int code   = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(root, "code"));
        const char *city = cJSON_GetStringValue(cJSON_GetObjectItem(root, "city"));
        if (!city) city = cJSON_GetStringValue(cJSON_GetObjectItem(root, "loc"));
        const char *desc = cJSON_GetStringValue(cJSON_GetObjectItem(root, "desc"));
        if (!desc) desc = cJSON_GetStringValue(cJSON_GetObjectItem(root, "txt"));
        ui_lock(); weather_set(temp, feel, hum, wind, code, city, desc, true); ui_unlock();
    } else if (!strcmp(t, "ai_ask")) {
        const char *txt = cJSON_GetStringValue(cJSON_GetObjectItem(root, "text"));
        if (txt && txt[0]) ai_agent_submit_text(txt);
    } else if (!strcmp(t, "wifi")) {
        const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItem(root, "ssid"));
        const char *pass = cJSON_GetStringValue(cJSON_GetObjectItem(root, "pass"));
        if (ssid && ssid[0]) wifi_mgr_set_creds(ssid, pass ? pass : "");
    } else if (!strcmp(t, "loc")) {
        double lat = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "lat"));
        double lon = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "lon"));
        const char *city = cJSON_GetStringValue(cJSON_GetObjectItem(root, "city"));
        weather_net_set_loc(lat, lon, city ? city : "");
    }
    cJSON_Delete(root);
}

static void handle_android_frame(const char *s, size_t len)
{
    while (len > 0 && (unsigned char)*s <= 0x20) s++, len--;
    while (len > 0 && ((unsigned char)s[len - 1] <= 0x20 || s[len - 1] == ';')) len--;
    if (!len) return;

    if (*s == '{') {
        handle_android_json(s, len);
        return;
    }

    /* Gadgetbridge: E.setTimeZone(<hours>), setTime(<unix_sec>), GB({"t":"weather",...}) */
    bool tz_updated = false, time_updated = false;
    const char *tzp = strstr(s, "E.setTimeZone(");
    if (tzp && (size_t)(tzp - s) < len) {
        char *end = NULL;
        double hrs = strtod(tzp + 14, &end);
        if (end && end != tzp + 14 && hrs >= -12.0 && hrs <= 14.0) {
            int mins = (int)(hrs * 60.0 + (hrs >= 0.0 ? 0.5 : -0.5));
            tz_save(mins);
            tz_updated = true;
            ESP_LOGI(TAG, "Timezone synced via Gadgetbridge: %.2fh (%d min)", hrs, mins);
        }
    }

    const char *tp = strstr(s, "setTime(");
    if (tp && (size_t)(tp - s) < len) {
        char *end = NULL;
        double ts_d = strtod(tp + 8, &end);
        if (end && end != tp + 8) {
            int64_t ts = (int64_t)ts_d;
            if (ts > 1735689600LL) {
                time_set_unix(ts);
                ui_lock(); shell_time(ts, tz_min); ui_unlock();
                time_updated = true;
                ESP_LOGI(TAG, "Time synced via Gadgetbridge: ts=%lld tz=%d", (long long)ts, tz_min);
            }
        }
    }

    if (tz_updated && !time_updated && time_is_valid()) {
        int64_t now_s = (int64_t)time(NULL);
        ui_lock(); shell_time(now_s, tz_min); ui_unlock();
    }

    const char *gb = strstr(s, "GB(");
    if (gb && (size_t)(gb - s) < len) {
        const char *js = strchr(gb + 3, '{');
        if (js && (size_t)(js - s) < len) {
            int depth = 0;
            bool in_str = false, esc = false;
            const char *je = NULL;
            for (const char *q = js; q < s + len; q++) {
                char c = *q;
                if (esc) { esc = false; continue; }
                if (c == '\\' && in_str) { esc = true; continue; }
                if (c == '"') { in_str = !in_str; continue; }
                if (!in_str) {
                    if (c == '{') depth++;
                    else if (c == '}') {
                        depth--;
                        if (depth == 0) { je = q + 1; break; }
                    }
                }
            }
            if (je) handle_android_json(js, (size_t)(je - js));
        }
    }
}

static int gatt_and_cb(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr; (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return 0;

    if (s_phone_conn != conn) {
        s_phone_conn = conn;
        s_conn_since = esp_timer_get_time();
        s_and_sub = false;
        s_cts.retries = 0;
        s_cts.got_cts = false;
        s_cts.active = false;
        ui_lock(); phone_link(PHONE_ON, 0); watch_notify_android_link(true); ui_unlock();
    }
    s_and_rx_seen = true;

    int64_t now = esp_timer_get_time();
    if (s_and_len > 0 && now - s_and_last_us > 1500000LL) s_and_len = 0; /* сброс битого хвоста 1.5 с */
    s_and_last_us = now;

    uint16_t len = (uint16_t)OS_MBUF_PKTLEN(ctxt->om);
    if (!len || len > 512) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint8_t tmp[512];
    uint16_t out = 0;
    ble_hs_mbuf_to_flat(ctxt->om, tmp, len, &out);

    /* 1) Склеиваем фрагменты до '\n' (Web Bluetooth / Gadgetbridge шлют чанками по MTU) */
    for (int i = 0; i < out; i++) {
        char c = (char)tmp[i];
        if (c == '\r') continue;
        if (c == '\n') {
            if (s_and_len > 0) {
                s_and_rx[s_and_len] = 0;
                handle_android_frame(s_and_rx, (size_t)s_and_len);
                s_and_len = 0;
            }
            continue;
        }
        if (s_and_len < (int)sizeof(s_and_rx) - 1) s_and_rx[s_and_len++] = c;
        else s_and_len = 0;
    }

    /* 2) Целый JSON или Gadgetbridge-вызов без завершающего '\n' разбираем сразу */
    if (s_and_len >= 2) {
        int start = 0;
        while (start < s_and_len && (unsigned char)s_and_rx[start] <= 0x20) start++;
        if (start < s_and_len) {
            if (s_and_rx[start] == '{') {
                int depth = 0;
                bool in_str = false, esc = false;
                for (int i = start; i < s_and_len; i++) {
                    char c = s_and_rx[i];
                    if (esc) { esc = false; continue; }
                    if (c == '\\' && in_str) { esc = true; continue; }
                    if (c == '"') { in_str = !in_str; continue; }
                    if (!in_str) {
                        if (c == '{') depth++;
                        else if (c == '}') depth--;
                    }
                }
                if (depth == 0 && !in_str) {
                    s_and_rx[s_and_len] = 0;
                    handle_android_frame(s_and_rx, (size_t)s_and_len);
                    s_and_len = 0;
                }
            } else if (s_and_rx[s_and_len - 1] == ')' || s_and_rx[s_and_len - 1] == ';') {
                int pdepth = 0, bdepth = 0;
                bool in_str = false, esc = false, saw_paren = false;
                for (int i = start; i < s_and_len; i++) {
                    char c = s_and_rx[i];
                    if (esc) { esc = false; continue; }
                    if (c == '\\' && in_str) { esc = true; continue; }
                    if (c == '"') { in_str = !in_str; continue; }
                    if (!in_str) {
                        if (c == '(') pdepth++, saw_paren = true;
                        else if (c == ')') pdepth--;
                        else if (c == '{') bdepth++;
                        else if (c == '}') bdepth--;
                    }
                }
                if (saw_paren && pdepth == 0 && bdepth == 0 && !in_str) {
                    s_and_rx[s_and_len] = 0;
                    handle_android_frame(s_and_rx, (size_t)s_and_len);
                    s_and_len = 0;
                }
            }
        }
    }
    return 0;
}

static int gatt_dbg_cb(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr; (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        if (s_dbg_conn != conn) {
            s_dbg_conn = conn;
            s_dbg_since = esp_timer_get_time();
            s_dbg_line.len = 0;
        }
        if (conn == s_phone_conn) {
            /* Подключилась веб-панель через debug GATT, а не Android-телефон */
            ble_npl_callout_stop(&s_cts_timer);
            s_cts.active = false;
            s_cts.conn = BLE_HS_CONN_HANDLE_NONE;
            s_cts.got_cts = false;
            s_phone_conn = BLE_HS_CONN_HANDLE_NONE;
            s_and_sub = false;
            s_and_rx_seen = false;
            ui_lock();
            phone_link(PHONE_OFF, 0);
            watch_notify_android_link(false);
            ui_unlock();
        }
        static int64_t dbg_last_us = 0;
        int64_t now = esp_timer_get_time();
        if (now - dbg_last_us > 1500000LL) s_dbg_line.len = 0;
        dbg_last_us = now;
        uint8_t d[512];
        uint16_t n = 0;
        if (ble_hs_mbuf_to_flat(ctxt->om, d, sizeof d, &n)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        for (int i = 0; i < n; i++) {
            char *line = command_feed(&s_dbg_line, d[i]);
            if (line) debug_line(line);
        }
    }
    return 0;
}

static int gatt_cts_srv_cb(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn; (void)attr; (void)arg;
    uint16_t u = ble_uuid_u16(ctxt->chr->uuid);
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint8_t v[10] = {0}; uint16_t n = 0;
        ble_hs_mbuf_to_flat(ctxt->om, v, sizeof v, &n);
        if (u == 0x2A2B && n >= 7) {
            apply_cts_payload(v, n, "CTS write");
        } else if (u == 0x2A0F && n >= 2) {
            int new_tz = ((int8_t)v[0] + (v[1] <= 8 ? v[1] : 0)) * 15;
            tz_save(new_tz);
            if (s_last_cts_local && esp_timer_get_time() - s_last_cts_local_us < 5000000LL) {
                int64_t utc = s_last_cts_local - (int64_t)tz_min * 60LL;
                if (utc >= 1735689600LL) {
                    time_set_unix(utc);
                    ui_lock(); shell_time(utc, tz_min); ui_unlock();
                    ESP_LOGI(TAG, "CTS local time re-applied with new tz=%d", tz_min);
                }
            }
        }
        return 0;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (u == 0x2A2B) {
            time_t lt = (time_t)shell_local_time();
            struct tm tm; gmtime_r(&lt, &tm);
            int yr = tm.tm_year + 1900;
            uint8_t cts[10] = {
                (uint8_t)(yr & 0xFF), (uint8_t)(yr >> 8),
                (uint8_t)(tm.tm_mon + 1), (uint8_t)tm.tm_mday,
                (uint8_t)tm.tm_hour, (uint8_t)tm.tm_min, (uint8_t)tm.tm_sec,
                (uint8_t)(tm.tm_wday == 0 ? 7 : tm.tm_wday), 0, 1
            };
            return os_mbuf_append(ctxt->om, cts, sizeof cts) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
        }
        if (u == 0x2A0F) {
            uint8_t loc[2] = {(uint8_t)(int8_t)(tz_min / 15), 0};
            return os_mbuf_append(ctxt->om, loc, sizeof loc) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
        }
    }
    return 0;
}

static int gatt_bat_cb(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn; (void)attr; (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        bool ch;
        int p = shell_battery_level(&ch);
        uint8_t v = p < 0 ? 100 : (p > 100 ? 100 : (uint8_t)p);
        return os_mbuf_append(ctxt->om, &v, 1) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    return 0;
}

static const struct ble_gatt_svc_def gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &SVC_AND.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = &CHR_AND_RX.u, .access_cb = gatt_and_cb, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
            {.uuid = &CHR_AND_TX.u, .access_cb = gatt_and_cb, .val_handle = &h_and_tx, .flags = BLE_GATT_CHR_F_NOTIFY},
            {0}
        }
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = BLE_UUID16_DECLARE(0x1805),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = BLE_UUID16_DECLARE(0x2A2B), .access_cb = gatt_cts_srv_cb, .val_handle = &h_cts_ct,
             .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY},
            {.uuid = BLE_UUID16_DECLARE(0x2A0F), .access_cb = gatt_cts_srv_cb,
             .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
            {0}
        }
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = BLE_UUID16_DECLARE(0x180F),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = BLE_UUID16_DECLARE(0x2A19), .access_cb = gatt_bat_cb, .val_handle = &h_bat, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY},
            {0}
        }
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &SVC_DBG.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {.uuid = &CHR_DBG_RX.u, .access_cb = gatt_dbg_cb, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
            {.uuid = &CHR_DBG_TX.u, .access_cb = gatt_dbg_cb, .val_handle = &h_dbg_tx, .flags = BLE_GATT_CHR_F_NOTIFY},
            {0}
        }
    },
    {0}
};

static int gap_event(struct ble_gap_event *e, void *arg)
{
    (void)arg;
    switch (e->type) {
    case BLE_GAP_EVENT_CONNECT:
        s_adv = false;
        if (e->connect.status == 0) {
            uint16_t c = e->connect.conn_handle;
            s_and_len = 0;
            if (s_phone_conn == BLE_HS_CONN_HANDLE_NONE) {
                s_phone_conn = c;
                s_conn_since = esp_timer_get_time();
                s_and_sub = false;
                s_and_rx_seen = false;
                s_cts.retries = 0;
                s_cts.got_cts = false;
                s_cts.active = false;
                ui_lock(); phone_link(PHONE_ON, 0); watch_notify_android_link(true); ui_unlock();
                ble_gattc_exchange_mtu(c, NULL, NULL);
                ble_npl_callout_reset(&s_cts_timer, ble_npl_time_ms_to_ticks32(1200));
            } else if (c != s_dbg_conn) {
                ESP_LOGI(TAG, "2nd peer conn=%u kept (phone slot busy)", (unsigned)c);
            }
            advertise();
        } else advertise();
        break;
    case BLE_GAP_EVENT_DISCONNECT: {
        uint16_t c = e->disconnect.conn.conn_handle;
        if (c == s_phone_conn || c == s_dbg_conn) s_and_len = 0;
        if (c == s_phone_conn) {
            ble_npl_callout_stop(&s_cts_timer);
            s_cts.active = false;
            s_cts.conn = BLE_HS_CONN_HANDLE_NONE;
            s_phone_conn = BLE_HS_CONN_HANDLE_NONE;
            s_and_sub = false;
            s_and_rx_seen = false;
            ui_lock(); phone_link(PHONE_OFF, 0); watch_notify_android_link(false); ui_unlock();
        }
        if (c == s_dbg_conn) {
            s_dbg_conn = BLE_HS_CONN_HANDLE_NONE;
            s_dbg_line.len = 0;
        }
        if (!s_quiet) advertise();
        break;
    }
    case BLE_GAP_EVENT_ENC_CHANGE:
        if (e->enc_change.status == 0 && e->enc_change.conn_handle == s_phone_conn) {
            ble_npl_callout_stop(&s_cts_timer);
            s_cts.retries = 0;
            cts_start_discovery(s_phone_conn);
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc d;
        if (!ble_gap_conn_find(e->repeat_pairing.conn_handle, &d)) ble_store_util_delete_peer(&d.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (e->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
            struct ble_sm_io io = {.action = BLE_SM_IOACT_NUMCMP, .numcmp_accept = 1};
            ble_sm_inject_io(e->passkey.conn_handle, &io);
        }
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (e->subscribe.attr_handle == h_and_tx) {
            if (e->subscribe.conn_handle != s_phone_conn) {
                s_phone_conn = e->subscribe.conn_handle;
                s_conn_since = esp_timer_get_time();
                s_and_rx_seen = false;
                s_cts.retries = 0;
                s_cts.got_cts = false;
                s_cts.active = false;
                ui_lock(); phone_link(PHONE_ON, 0); watch_notify_android_link(true); ui_unlock();
                ESP_LOGI(TAG, "phone role taken by conn=%u on subscribe", (unsigned)s_phone_conn);
            }
            s_and_sub = e->subscribe.cur_notify;
            if (s_and_sub) {
                ble_request_phone_time();
                ble_android_send_json("{\"c\":\"sync_weather\"}\n");
            }
        }
        break;
    case BLE_GAP_EVENT_NOTIFY_RX:
        if (e->notify_rx.conn_handle == s_phone_conn && e->notify_rx.attr_handle == s_cts.h_ct && e->notify_rx.om) {
            uint8_t v[12] = {0}; uint16_t n = 0;
            ble_hs_mbuf_to_flat(e->notify_rx.om, v, sizeof v, &n);
            apply_cts_payload(v, n, "CTS notify");
        }
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        s_adv = false;
        if (!s_quiet) advertise();
        break;
    default: break;
    }
    return 0;
}

static void advertise(void)
{
    if (s_quiet || !s_synced || ble_gap_adv_active()) return;

    /* Primary ADV <= 31 bytes: flags(3) + name(13) + appearance(4) + uuids16(6) = 26 bytes */
    struct ble_hs_adv_fields f = {0};
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    const char *name = ble_svc_gap_device_name();
    f.name = (uint8_t *)name; f.name_len = strlen(name); f.name_is_complete = 1;
    f.appearance = 0x00C1; f.appearance_is_present = 1;
    static const ble_uuid16_t adv_uuids[] = {
        BLE_UUID16_INIT(0x1805),
        BLE_UUID16_INIT(0x180F),
    };
    f.uuids16 = (ble_uuid16_t *)adv_uuids;
    f.num_uuids16 = 2;
    f.uuids16_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&f);
    if (rc) ESP_LOGW(TAG, "adv_set_fields rc=%d", rc);

    struct ble_hs_adv_fields rsp = {0};
    rsp.uuids128 = (ble_uuid128_t *)&SVC_AND;
    rsp.num_uuids128 = 1;
    rsp.uuids128_is_complete = 1;
    ble_gap_adv_rsp_set_fields(&rsp);

    struct ble_gap_adv_params p = {
        .conn_mode = BLE_GAP_CONN_MODE_UND, .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = 320, .itvl_max = 640
    };
    if (ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL) == 0) s_adv = true;
}

static void bt_query(phone_bt_t *out)
{
    memset(out, 0, sizeof *out);
    out->advertising = s_adv;
    ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &out->bonds);
    if (s_phone_conn != BLE_HS_CONN_HANDLE_NONE) {
        struct ble_gap_conn_desc d = {0};
        int8_t rssi = 0;
        ble_gap_conn_find(s_phone_conn, &d);
        ble_gap_conn_rssi(s_phone_conn, &rssi);
        out->peer[out->n++] = (phone_peer_t){
            .role = PEER_PHONE, .rssi = rssi,
            .secs = (int)((esp_timer_get_time() - s_conn_since) / 1000000),
            .encrypted = d.sec_state.encrypted, .bonded = d.sec_state.bonded,
            .ready = true, .cts = s_cts.got_cts, .bridge = s_and_sub || s_and_rx_seen
        };
    }
    if (s_dbg_conn != BLE_HS_CONN_HANDLE_NONE && s_dbg_conn != s_phone_conn) {
        struct ble_gap_conn_desc d = {0};
        int8_t rssi = 0;
        ble_gap_conn_find(s_dbg_conn, &d);
        ble_gap_conn_rssi(s_dbg_conn, &rssi);
        out->peer[out->n++] = (phone_peer_t){
            .role = PEER_DEBUG, .rssi = rssi,
            .secs = (int)((esp_timer_get_time() - s_dbg_since) / 1000000),
            .encrypted = d.sec_state.encrypted, .bonded = d.sec_state.bonded
        };
    }
}

static void bt_act(int what)
{
    if (what == BT_RECONNECT_PHONE) {
        if (s_phone_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_phone_conn, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    if (what == BT_FORGET_ALL) {
        if (s_phone_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_phone_conn, BLE_ERR_REM_USER_CONN_TERM);
        if (s_dbg_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_dbg_conn, BLE_ERR_REM_USER_CONN_TERM);
        ble_store_clear();
    }
    if (!s_quiet && !s_adv) advertise();
}

bool ble_debug_on(void) { return s_dbg_conn != BLE_HS_CONN_HANDLE_NONE; }

void ble_debug_send(const char *s, int n)
{
    uint16_t c = s_dbg_conn;
    if (c == BLE_HS_CONN_HANDLE_NONE || !s || n <= 0) return;
    int mtu = ble_att_mtu(c) - 3;
    if (mtu < 20) mtu = 20;
    int tries = 0;
    for (int at = 0; at < n;) {
        int k = n - at < mtu ? n - at : mtu;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(s + at, (uint16_t)k);
        int rc = om ? ble_gatts_notify_custom(c, h_dbg_tx, om) : BLE_HS_ENOMEM;
        if (rc == BLE_HS_ENOMEM || rc == BLE_HS_EBUSY) {
            if (++tries >= 20) return;
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        if (rc) return;
        tries = 0;
        at += k;
    }
}

void ble_quiet(bool q)
{
    s_quiet = q;
    if (!s_synced) return;
    if (q) {
        ble_gap_adv_stop(); s_adv = false;
        if (s_phone_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_phone_conn, BLE_ERR_REM_USER_CONN_TERM);
    } else advertise();
}

static void on_sync(void) { ble_hs_id_infer_auto(0, &s_own_addr_type); s_synced = true; advertise(); }
static void host_task(void *arg) { (void)arg; nimble_port_run(); nimble_port_freertos_deinit(); }

void ble_start(void)
{
    nimble_port_init();
    ble_npl_callout_init(&s_cts_timer, nimble_port_get_dflt_eventq(), on_cts_timer, NULL);
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set("PocketWatch");
    ble_gatts_count_cfg(gatt_svcs);
    ble_gatts_add_svcs(gatt_svcs);
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_store_config_init();
    phone_on_bt(bt_query, bt_act);
    nimble_port_freertos_init(host_task);
}
