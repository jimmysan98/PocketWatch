#include "board.h"
#include "weather.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "nvs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "wifi_mgr";

#define MAX_SCAN_APS 16
#define MAX_RETRIES  4

static esp_netif_t *s_netif = NULL;
static SemaphoreHandle_t s_mtx = NULL;

static bool s_inited = false;
static volatile bool s_started = false;
static volatile bool s_connected = false;
static volatile bool s_connecting = false;
static volatile bool s_user_hold = false;
static volatile bool s_manual_disc = false; /* наш собственный disconnect: событие DISCONNECT игнорируем */
static int s_refcount = 0;
static int s_retries = 0;

static char s_ssid[33] = "";
static char s_pass[65] = "";
static char s_ip[20] = "";
static char s_last_err[48] = "";

static wifi_scan_ap_t s_scan_aps[MAX_SCAN_APS];
static int s_scan_n = 0;
static volatile bool s_scan_busy = false;
static volatile uint32_t s_scan_seq = 0;
static bool s_sntp_started = false;

static void sntp_sync_cb(struct timeval *tv)
{
    if (tv && tv->tv_sec > 1735689600) {
        time_set_unix((int64_t)tv->tv_sec);
        ESP_LOGI(TAG, "SNTP synced time: %lld", (long long)tv->tv_sec);
    }
}

static void start_sntp(void)
{
    if (!s_sntp_started) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_setservername(1, "time.google.com");
        sntp_set_time_sync_notification_cb(sntp_sync_cb);
        esp_sntp_init();
        s_sntp_started = true;
    } else {
        esp_sntp_restart();
    }
}

/* Единая настройка STA: WPA2/WPA3-SAE + PMF (capable, но не required).
   Без PMF/sae_pwe_h2e часть точек доступа (в т.ч. телефонный хотспот и роутеры с WPA3)
   отказывает в подключении либо рвёт 4-way handshake. */
static void fill_sta_cfg(wifi_config_t *wc)
{
    memset(wc, 0, sizeof *wc);
    size_t slen = strnlen(s_ssid, sizeof(wc->sta.ssid));
    size_t plen = strnlen(s_pass, sizeof(wc->sta.password));
    memcpy(wc->sta.ssid, s_ssid, slen);
    memcpy(wc->sta.password, s_pass, plen);
    wc->sta.threshold.authmode = plen ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    wc->sta.pmf_cfg.capable = true;
    wc->sta.pmf_cfg.required = false;
    wc->sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wc->sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc->sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
}

static void wifi_ev(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        uint8_t rsn = d ? d->reason : 0;
        if (s_manual_disc) {
            /* Это наш esp_wifi_disconnect() перед переконфигурацией/остановкой:
               не трогаем новое подключение и не пишем ложную ошибку. */
            s_manual_disc = false;
            s_connecting = false;
            ESP_LOGI(TAG, "manual disconnect (reason %u) ignored", rsn);
            return;
        }
        s_connected = false;
        s_ip[0] = 0;
        bool auth_err = (rsn == WIFI_REASON_AUTH_EXPIRE || rsn == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                         rsn == WIFI_REASON_AUTH_FAIL || rsn == WIFI_REASON_HANDSHAKE_TIMEOUT);
        if (auth_err) snprintf(s_last_err, sizeof s_last_err, "Неверный пароль (%u)", rsn);
        else if (rsn == WIFI_REASON_NO_AP_FOUND) snprintf(s_last_err, sizeof s_last_err, "Сеть не найдена");
        else if (rsn == WIFI_REASON_ASSOC_LEAVE) s_last_err[0] = 0;
        else snprintf(s_last_err, sizeof s_last_err, "Разрыв связи (%u)", rsn);

        /* При ошибке авторизации даём 2 попытки: первый 4-way handshake на мобильном
           хотспоте часто рвётся из-за PMF/WPA3-согласования. */
        int limit = auth_err ? 2 : MAX_RETRIES;
        if (s_started && (s_refcount > 0 || s_user_hold) && s_ssid[0] && rsn != WIFI_REASON_ASSOC_LEAVE && s_retries < limit) {
            s_retries++;
            s_connecting = true;
            esp_err_t ce = esp_wifi_connect();
            if (ce != ESP_OK) {
                s_connecting = false;
                snprintf(s_last_err, sizeof s_last_err, "connect: %s", esp_err_to_name(ce));
            }
        } else {
            s_connecting = false;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        if (ev) snprintf(s_ip, sizeof s_ip, IPSTR, IP2STR(&ev->ip_info.ip));
        if (s_netif) {
            esp_netif_dns_info_t dns = {0};
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            IP4_ADDR(&dns.ip.u_addr.ip4, 1, 1, 1, 1);
            esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_BACKUP, &dns);
            IP4_ADDR(&dns.ip.u_addr.ip4, 8, 8, 8, 8);
            esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_FALLBACK, &dns);
        }
        s_connected = true;
        s_connecting = false;
        s_retries = 0;
        s_last_err[0] = 0;
        ESP_LOGI(TAG, "Wi-Fi connected (%s)", s_ip);
        start_sntp();
        weather_info_t wi;
        weather_get(&wi);
        if (!wi.valid) weather_net_fetch_async();
    }
}

/* Никаких ESP_ERROR_CHECK(): при ESP_ERR_NO_MEM на старте Wi-Fi нельзя уходить в abort()
   и перезагружать часы. Возвращаем false и оставляем понятную ошибку в s_last_err. */
static bool ensure_init_locked(void)
{
    if (s_inited) return true;

    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        snprintf(s_last_err, sizeof s_last_err, "netif: %s", esp_err_to_name(e));
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(e));
        return false;
    }
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        snprintf(s_last_err, sizeof s_last_err, "event loop: %s", esp_err_to_name(e));
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(e));
        return false;
    }
    if (!s_netif) {
        s_netif = esp_netif_create_default_wifi_sta();
        if (!s_netif) {
            snprintf(s_last_err, sizeof s_last_err, "Нет netif для Wi-Fi");
            ESP_LOGE(TAG, "esp_netif_create_default_wifi_sta failed");
            return false;
        }
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    e = esp_wifi_init(&cfg);
    if (e != ESP_OK) {
        snprintf(s_last_err, sizeof s_last_err, "wifi init: %s", esp_err_to_name(e));
        ESP_LOGE(TAG, "esp_wifi_init failed: %s (ESP_ERR_NO_MEM — не хватило внутренней RAM)", esp_err_to_name(e));
        return false;
    }
    e = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_ev, NULL);
    if (e != ESP_OK) {
        snprintf(s_last_err, sizeof s_last_err, "wifi events: %s", esp_err_to_name(e));
        ESP_LOGE(TAG, "wifi event handler register failed: %s", esp_err_to_name(e));
        return false;
    }
    e = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_ev, NULL);
    if (e != ESP_OK) {
        snprintf(s_last_err, sizeof s_last_err, "ip events: %s", esp_err_to_name(e));
        ESP_LOGE(TAG, "ip event handler register failed: %s", esp_err_to_name(e));
        return false;
    }
    s_inited = true;
    return true;
}

static void apply_config_and_start_locked(bool need_connect)
{
    if (!ensure_init_locked()) return; /* нет памяти — нет Wi-Fi, но и нет abort()/reboot */
    if (!s_started) {
        esp_err_t e = esp_wifi_set_mode(WIFI_MODE_STA);
        if (e != ESP_OK) {
            snprintf(s_last_err, sizeof s_last_err, "wifi mode: %s", esp_err_to_name(e));
            ESP_LOGE(TAG, "esp_wifi_set_mode failed: %s", esp_err_to_name(e));
            return;
        }
        wifi_config_t wc;
        fill_sta_cfg(&wc);
        e = esp_wifi_set_config(WIFI_IF_STA, &wc);
        if (e != ESP_OK) {
            snprintf(s_last_err, sizeof s_last_err, "wifi config: %s", esp_err_to_name(e));
            ESP_LOGE(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(e));
            return;
        }
        e = esp_wifi_start();
        if (e != ESP_OK) {
            snprintf(s_last_err, sizeof s_last_err, "wifi start: %s", esp_err_to_name(e));
            ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(e));
            return; /* s_started остаётся false, попытка повторится позже */
        }
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        s_started = true;
    }
    if (!need_connect) return;

    /* Не оставляем «глушилку» DISCONNECT от прошлой попытки: иначе первый реальный
       разрыв после неё будет проигнорирован и UI не увидит ошибку. */
    s_manual_disc = false;
    s_last_err[0] = 0;
    /* Скан и connect взаимоисключающи: esp_wifi_connect() во время скана падает
       с ESP_ERR_WIFI_STATE. Останавливаем скан и даём PHY успокоиться. */
    if (s_scan_busy) {
        esp_err_t sr = esp_wifi_scan_stop();
        ESP_LOGI(TAG, "scan_stop before connect: %s", esp_err_to_name(sr));
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!s_connected && !s_connecting) {
        wifi_config_t wc;
        fill_sta_cfg(&wc);
        esp_err_t ce = esp_wifi_set_config(WIFI_IF_STA, &wc);
        if (ce != ESP_OK) {
            snprintf(s_last_err, sizeof s_last_err, "config: %s", esp_err_to_name(ce));
            return;
        }
        s_retries = 0;
        s_connecting = true;
        ce = esp_wifi_connect();
        if (ce != ESP_OK) {
            /* Молчать нельзя: при ESP_ERR_WIFI_STATE пользователь должен видеть причину */
            snprintf(s_last_err, sizeof s_last_err, "connect: %s", esp_err_to_name(ce));
            ESP_LOGW(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(ce));
            s_connecting = false;
        }
    }
}

static void stop_wifi_locked(void)
{
    if (!s_started) return;
    bool was_conn = (s_connected || s_connecting);
    s_connected = false;
    s_connecting = false;
    s_started = false;
    s_ip[0] = 0;
    if (was_conn) s_manual_disc = true;
    if (esp_wifi_disconnect() != ESP_OK) s_manual_disc = false;
    esp_wifi_stop();
    s_manual_disc = false; /* остановка завершена: флаг больше не нужен */
}

void wifi_mgr_init(void)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    nvs_handle_t h;
    if (nvs_open("pw_wifi", NVS_READONLY, &h) == ESP_OK) {
        size_t sl = sizeof s_ssid, pl = sizeof s_pass;
        nvs_get_str(h, "ssid", s_ssid, &sl);
        nvs_get_str(h, "pass", s_pass, &pl);
        nvs_close(h);
    }
}

void wifi_mgr_set_creds(const char *ssid, const char *pass)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    snprintf(s_ssid, sizeof s_ssid, "%s", ssid ? ssid : "");
    snprintf(s_pass, sizeof s_pass, "%s", pass ? pass : "");
    s_last_err[0] = 0;
    s_retries = 0;
    nvs_handle_t h;
    if (nvs_open("pw_wifi", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "ssid", s_ssid);
        nvs_set_str(h, "pass", s_pass);
        nvs_commit(h);
        nvs_close(h);
    }
    if (s_started && !s_connected && !s_connecting && s_ssid[0]) {
        wifi_config_t wc;
        fill_sta_cfg(&wc);
        esp_wifi_set_config(WIFI_IF_STA, &wc);
    }
    xSemaphoreGive(s_mtx);
}

void wifi_mgr_get_creds(char *ssid, size_t s_len, char *pass, size_t p_len)
{
    if (ssid && s_len) snprintf(ssid, s_len, "%s", s_ssid);
    if (pass && p_len) snprintf(pass, p_len, "%s", s_pass);
}

void wifi_mgr_acquire(bool need_sta_connect)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_refcount++;
    apply_config_and_start_locked(need_sta_connect);
    xSemaphoreGive(s_mtx);
}

void wifi_mgr_release(void)
{
    if (!s_mtx) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_refcount > 0) s_refcount--;
    if (s_refcount == 0 && !s_user_hold) stop_wifi_locked();
    xSemaphoreGive(s_mtx);
}

void wifi_mgr_user_connect(const char *ssid, const char *pass)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_scan_busy) esp_wifi_scan_stop(); /* скан мешает set_config/connect */
    if (s_started && (s_connected || s_connecting)) {
        s_manual_disc = true;
        if (esp_wifi_disconnect() != ESP_OK) s_manual_disc = false;
        s_connected = false;
        s_connecting = false;
        s_ip[0] = 0;
        /* Даём событию DISCONNECT доехать, чтобы новый connect не ловил ASSOC_LEAVE */
        vTaskDelay(pdMS_TO_TICKS(80));
    }
    xSemaphoreGive(s_mtx);
    if (ssid && ssid[0]) wifi_mgr_set_creds(ssid, pass);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (!s_ssid[0]) {
        snprintf(s_last_err, sizeof s_last_err, "Сеть не выбрана");
        xSemaphoreGive(s_mtx);
        return;
    }
    s_user_hold = true;
    s_last_err[0] = 0;
    s_retries = 0;
    if (s_started) {
        wifi_config_t wc;
        fill_sta_cfg(&wc);
        esp_wifi_set_config(WIFI_IF_STA, &wc);
    }
    apply_config_and_start_locked(true);
    xSemaphoreGive(s_mtx);
}

void wifi_mgr_user_disconnect(void)
{
    if (!s_mtx) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_user_hold = false;
    s_last_err[0] = 0;
    if (s_refcount == 0) stop_wifi_locked();
    else {
        s_connected = false;
        s_connecting = false;
        s_ip[0] = 0;
        esp_wifi_disconnect();
    }
    xSemaphoreGive(s_mtx);
}

bool wifi_mgr_user_wants_on(void) { return s_user_hold; }

void wifi_mgr_force_sleep(void)
{
    if (!s_mtx) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_user_hold = false;
    if (s_started && s_refcount == 0) stop_wifi_locked();
    xSemaphoreGive(s_mtx);
}

bool wifi_mgr_is_connected(void) { return s_connected; }
bool wifi_mgr_is_started(void)   { return s_started; }

void wifi_mgr_get_ip(char *buf, size_t n)
{
    if (buf && n) snprintf(buf, n, "%s", s_ip);
}

const char *wifi_mgr_last_err(void) { return s_last_err; }

void wifi_mgr_set_high_perf(bool on)
{
    if (!s_mtx) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_started) esp_wifi_set_ps(on ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
    xSemaphoreGive(s_mtx);
}

static void scan_task(void *arg)
{
    (void)arg;
    wifi_mgr_acquire(false);
    /* Не сканируем во время попытки подключения: scan_start/connect конфликтуют
       (ESP_ERR_WIFI_STATE) и рвут assoc. */
    for (int i = 0; i < 15 && s_connecting; i++) vTaskDelay(pdMS_TO_TICKS(100));
    if (s_connecting || (s_user_hold && !s_connected)) {
        ESP_LOGI(TAG, "scan skipped: connect in progress");
        wifi_mgr_release();
        s_scan_seq++;
        s_scan_busy = false;
        vTaskDelete(NULL);
        return;
    }

    wifi_ap_record_t *recs = heap_caps_malloc(sizeof(wifi_ap_record_t) * 24, MALLOC_CAP_SPIRAM);
    if (recs) {
        wifi_scan_config_t cfg = {.show_hidden = false, .scan_type = WIFI_SCAN_TYPE_ACTIVE};
        esp_err_t sr = esp_wifi_scan_start(&cfg, true);
        if (sr != ESP_OK) {
            /* Принудительная остановка скана ради подключения — не ошибка для UI.
               Проверяем s_connecting ещё раз уже под мутексом (гонка с connect). */
            ESP_LOGW(TAG, "scan_start failed: %s", esp_err_to_name(sr));
            if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (!s_connecting) snprintf(s_last_err, sizeof s_last_err, "scan: %s", esp_err_to_name(sr));
                xSemaphoreGive(s_mtx);
            }
        }
        if (sr == ESP_OK) {
            uint16_t n = 24;
            esp_wifi_scan_get_ap_records(&n, recs);
            /* Сортируем по RSSI убыванию, убираем дубликаты SSID */
            for (int i = 0; i < n; i++) {
                for (int j = i + 1; j < n; j++) {
                    if (recs[j].rssi > recs[i].rssi) {
                        wifi_ap_record_t tmp = recs[i]; recs[i] = recs[j]; recs[j] = tmp;
                    }
                }
            }
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            s_scan_n = 0;
            for (int i = 0; i < n && s_scan_n < MAX_SCAN_APS; i++) {
                const char *id = (const char *)recs[i].ssid;
                if (!id[0]) continue;
                bool dup = false;
                for (int k = 0; k < s_scan_n; k++)
                    if (!strcmp(s_scan_aps[k].ssid, id)) { dup = true; break; }
                if (dup) continue;
                snprintf(s_scan_aps[s_scan_n].ssid, sizeof s_scan_aps[s_scan_n].ssid, "%s", id);
                s_scan_aps[s_scan_n].rssi = recs[i].rssi;
                s_scan_aps[s_scan_n].authmode = (uint8_t)(recs[i].authmode != WIFI_AUTH_OPEN);
                s_scan_n++;
            }
            xSemaphoreGive(s_mtx);
        }
        free(recs);
    }
    wifi_mgr_release();
    s_scan_seq++;
    s_scan_busy = false;
    vTaskDelete(NULL);
}

bool wifi_mgr_scan_async(void)
{
    if (s_scan_busy) return true;
    s_scan_busy = true;
    if (xTaskCreatePinnedToCore(scan_task, "wifi_scan", 6144, NULL, 4, NULL, 1) != pdPASS) {
        s_scan_busy = false;
        return false;
    }
    return true;
}

bool     wifi_mgr_scan_busy(void) { return s_scan_busy; }
uint32_t wifi_mgr_scan_seq(void)  { return s_scan_seq; }

int wifi_mgr_scan_results(wifi_scan_ap_t *out, int max_n)
{
    if (!out || max_n <= 0 || !s_mtx) return 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    int c = s_scan_n < max_n ? s_scan_n : max_n;
    if (c > 0) memcpy(out, s_scan_aps, (size_t)c * sizeof(wifi_scan_ap_t));
    xSemaphoreGive(s_mtx);
    return c;
}
