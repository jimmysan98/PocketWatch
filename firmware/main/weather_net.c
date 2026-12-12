#include "board.h"
#include "shell.h"
#include "weather.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "weather_net";
static double s_lat = 41.3111, s_lon = 69.2797;
static char s_city[32] = "Ташкент";
static char s_err[36] = "";
static volatile bool s_busy = false;

static int64_t civil_to_unix_utc(int y, int m, int d, int hh, int mm, int ss)
{
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return days * 86400LL + (int64_t)hh * 3600LL + (int64_t)mm * 60LL + ss;
}

static void try_sync_time_iso_gmt(const char *iso)
{
    if (!iso || time_is_valid()) return;
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    if (sscanf(iso, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &hh, &mm, &ss) >= 5 && y >= 2025 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31) {
        int64_t u = civil_to_unix_utc(y, mo, d, hh, mm, ss);
        if (u >= 1735689600LL) {
            time_set_unix(u);
            ui_lock(); shell_time(u, tz_min); ui_unlock();
            ESP_LOGI(TAG, "Time synced from Open-Meteo GMT: %s", iso);
        }
    }
}

static bool valid_location(double lat, double lon)
{
    return lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180;
}

void weather_net_init(void)
{
    nvs_handle_t h;
    if (nvs_open("pw_loc", NVS_READONLY, &h) == ESP_OK) {
        double lat, lon;
        size_t a = sizeof lat, b = sizeof lon, n = sizeof s_city;
        if (nvs_get_blob(h, "lat", &lat, &a) == ESP_OK && a == sizeof lat &&
            nvs_get_blob(h, "lon", &lon, &b) == ESP_OK && b == sizeof lon && valid_location(lat, lon)) {
            s_lat = lat;
            s_lon = lon;
            nvs_get_str(h, "city", s_city, &n);
        }
        nvs_close(h);
    }
}

bool weather_net_set_loc(double lat, double lon, const char *city)
{
    if (!valid_location(lat, lon)) return false;
    if (!city || !*city) city = s_city;
    if (strlen(city) >= sizeof s_city) return false;
    if (lat == s_lat && lon == s_lon && !strcmp(s_city, city)) return true;
    nvs_handle_t h;
    if (nvs_open("pw_loc", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_blob(h, "lat", &lat, sizeof lat) == ESP_OK &&
              nvs_set_blob(h, "lon", &lon, sizeof lon) == ESP_OK &&
              nvs_set_str(h, "city", city) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (!ok) return false;
    s_lat = lat;
    s_lon = lon;
    if (city != s_city) strcpy(s_city, city);
    return true;
}

void weather_net_get_loc(double *lat, double *lon, char *city, size_t c_len)
{
    if (lat) *lat = s_lat;
    if (lon) *lon = s_lon;
    if (city && c_len) snprintf(city, c_len, "%s", s_city);
}

/* Короткая причина ошибки для экрана погоды (см. weather_net_err) */
static void note_fetch_error(esp_err_t err, bool use_crt)
{
    const char *name = esp_err_to_name(err);
    const char *short_err = use_crt ? "TLS err" : "HTTP err";
    /* Сначала DNS/hostname: ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME содержит «TLS»,
       поэтому проверка TLS идёт после RESOLVE/HOSTNAME. */
    if (strstr(name, "RESOLVE") || strstr(name, "resolve") || strstr(name, "HOSTNAME") ||
        strstr(name, "DNS") || strstr(name, "dns")) short_err = "DNS err";
    else if (strstr(name, "TIMEOUT") || strstr(name, "timeout")) short_err = "Timeout";
    else if (strstr(name, "TLS") || strstr(name, "tls") || strstr(name, "SSL") || strstr(name, "CERT")) short_err = "TLS err";
    snprintf(s_err, sizeof s_err, "%s", short_err);
}

static int http_fetch(const char *url, bool use_crt, char *resp, size_t rcap, int *out_code)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
        /* 2 КБ на приём: ответ Open-Meteo с current+hourly не влезал в 1 КБ */
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = use_crt ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return -1;
    esp_http_client_set_header(cli, "Accept-Encoding", "identity");
    int total = -1;
    *out_code = 0;
    esp_err_t err = esp_http_client_open(cli, 0);
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(cli);
        *out_code = esp_http_client_get_status_code(cli);
        total = 0;
        while (total < (int)rcap - 1) {
            int r = esp_http_client_read(cli, resp + total, (int)(rcap - 1 - (size_t)total));
            if (r <= 0) break;
            total += r;
        }
        resp[total] = 0;
        esp_http_client_close(cli);
    } else {
        note_fetch_error(err, use_crt);
        ESP_LOGW(TAG, "HTTP open failed (%s): %s", use_crt ? "HTTPS" : "HTTP", esp_err_to_name(err));
    }
    esp_http_client_cleanup(cli);
    return total;
}

static bool parse_open_meteo(const char *resp, int len)
{
    cJSON *j = cJSON_ParseWithLength(resp, (size_t)len);
    cJSON *cur = j ? cJSON_GetObjectItem(j, "current") : NULL;
    if (!cJSON_IsObject(cur) ||
        !cJSON_IsNumber(cJSON_GetObjectItem(cur, "temperature_2m")) ||
        !cJSON_IsNumber(cJSON_GetObjectItem(cur, "relative_humidity_2m")) ||
        !cJSON_IsNumber(cJSON_GetObjectItem(cur, "wind_speed_10m")) ||
        !cJSON_IsNumber(cJSON_GetObjectItem(cur, "weather_code"))) {
        cJSON_Delete(j);
        return false;
    }
    const char *iso = cJSON_GetStringValue(cJSON_GetObjectItem(cur, "time"));
    try_sync_time_iso_gmt(iso);

    float t = (float)cJSON_GetNumberValue(cJSON_GetObjectItem(cur, "temperature_2m"));
    cJSON *fj = cJSON_GetObjectItem(cur, "apparent_temperature");
    float f = cJSON_IsNumber(fj) ? (float)fj->valuedouble : t;
    int hum = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(cur, "relative_humidity_2m"));
    float w = (float)cJSON_GetNumberValue(cJSON_GetObjectItem(cur, "wind_speed_10m"));
    int cd  = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(cur, "weather_code"));
    ui_lock();
    weather_set(t, f, hum, w, cd, s_city, NULL, false);
    ui_unlock();
    ESP_LOGI(TAG, "Open-Meteo: %.1f C, feel=%.1f, hum=%d%%, wind=%.1f, code=%d", t, f, hum, w, cd);
    cJSON_Delete(j);
    return true;
}

static void fetch_task(void *arg)
{
    (void)arg;
    s_err[0] = 0;
    if (ble_android_connected()) ble_android_send_json("{\"c\":\"sync_weather\"}\n");

    char ssid[33] = {0};
    wifi_mgr_get_creds(ssid, sizeof ssid, NULL, 0);
    if (!ssid[0]) {
        snprintf(s_err, sizeof s_err, "Нет Wi-Fi");
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    wifi_mgr_acquire(true);
    /* До 12 с на подключение: Wi-Fi после включения может подниматься долго,
       а скан/connect в wifi_mgr разведены по времени. */
    for (int i = 0; i < 80 && !wifi_mgr_is_connected(); i++) vTaskDelay(pdMS_TO_TICKS(150));

    if (!wifi_mgr_is_connected()) {
        const char *we = wifi_mgr_last_err();
        snprintf(s_err, sizeof s_err, "%s", (we && we[0]) ? we : "Нет связи Wi-Fi");
        wifi_mgr_release();
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    char ip[20] = {0};
    wifi_mgr_get_ip(ip, sizeof ip);
    ESP_LOGI(TAG, "Wi-Fi ready: ip=%s", ip);

    /* Даём SNTP немного времени до завершения HTTP, чтобы время подтянулось перед сном Wi-Fi */
    for (int k = 0; k < 15 && !time_is_valid(); k++) vTaskDelay(pdMS_TO_TICKS(100));

    char *resp = heap_caps_calloc(1, 4096, MALLOC_CAP_SPIRAM);
    if (resp) {
        char url[288];
        int code = 0;
        /* Сначала лёгкий HTTP: не поднимаем mbedTLS + crt_bundle (~45 КБ внутренней SRAM,
           втрое дольше). HTTPS — резервный путь, только если HTTP недоступен. */
        snprintf(url, sizeof url,
            "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
            "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,wind_speed_10m"
            "&wind_speed_unit=ms&timezone=GMT", s_lat, s_lon);
        wifi_mgr_set_high_perf(true);
        int n = http_fetch(url, false, resp, 4096, &code);
        bool ok = (code == 200 && n > 0 && parse_open_meteo(resp, n));
        if (!ok) {
            snprintf(url, sizeof url,
                "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
                "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,wind_speed_10m"
                "&wind_speed_unit=ms&timezone=GMT", s_lat, s_lon);
            n = http_fetch(url, true, resp, 4096, &code);
            ok = (code == 200 && n > 0 && parse_open_meteo(resp, n));
        }
        if (!ok) {
            if (code > 0 && code != 200) snprintf(s_err, sizeof s_err, "HTTP %d", code);
            else if (!s_err[0]) snprintf(s_err, sizeof s_err, "Ошибка погоды");
            ESP_LOGW(TAG, "Weather fetch failed: http=%d bytes=%d wifi=%d ip=%s err=%s",
                     code, n, (int)wifi_mgr_is_connected(), ip, s_err);
        } else {
            s_err[0] = 0;
            ESP_LOGI(TAG, "Weather OK: http=%d bytes=%d wifi=%d ip=%s", code, n,
                     (int)wifi_mgr_is_connected(), ip);
        }
        free(resp);
    } else {
        snprintf(s_err, sizeof s_err, "Мало памяти");
    }

    /* Ждём ещё немного SNTP, если время всё ещё невалидно */
    for (int k = 0; k < 15 && !time_is_valid(); k++) vTaskDelay(pdMS_TO_TICKS(100));

    wifi_mgr_set_high_perf(false);
    wifi_mgr_release();
    s_busy = false;
    vTaskDelete(NULL);
}

void weather_net_fetch_async(void)
{
    if (s_busy) return;
    s_busy = true;
    /* 9216 байт: TLS handshake mbedTLS + esp_crt_bundle + cJSON не влезали в 6144 и роняли задачу */
    if (xTaskCreatePinnedToCore(fetch_task, "weather", 9216, NULL, 4, NULL, 1) != pdPASS) s_busy = false;
}

bool weather_net_busy(void) { return s_busy; }
const char *weather_net_err(void) { return s_err; }
void weather_request_refresh(void) { weather_net_fetch_async(); }
