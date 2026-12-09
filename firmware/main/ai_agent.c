#include "board.h"
#include "app_ai.h"
#include "voice.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "deepseek_ai";

#define DEEPSEEK_URL         "https://api.deepseek.com/chat/completions"
#define DEEPSEEK_MODEL       "deepseek-chat"
#define DEEPSEEK_DEFAULT_KEY ""
#define HIST_TURNS           4

typedef struct { char role[12]; char content[256]; } chat_msg_t;

static char s_api_key[96] = DEEPSEEK_DEFAULT_KEY;
static char s_ws_url[160] = ""; /* опционально: ws://ip:8000/xiaozhi/v1/ для PCM 16 кГц */
static chat_msg_t s_hist[HIST_TURNS * 2];
static int s_hist_n = 0;

static volatile int  s_state = AI_ST_OFF;
static volatile bool s_open  = false;
static char s_text[384] = "Удерживайте ГОВОРИТЬ";

static QueueHandle_t s_q_ask = NULL;
static TaskHandle_t  s_worker = NULL;
static esp_websocket_client_handle_t s_ws = NULL;

void ai_agent_init(void)
{
    nvs_handle_t h;
    if (nvs_open("pw_ai", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof s_api_key; nvs_get_str(h, "key", s_api_key, &n);
        n = sizeof s_ws_url; nvs_get_str(h, "ws", s_ws_url, &n);
        nvs_close(h);
    }
    if (!s_q_ask) s_q_ask = xQueueCreate(3, 256);
}

void ai_agent_set_key(const char *key)
{
    if (!key || !key[0]) return;
    snprintf(s_api_key, sizeof s_api_key, "%s", key);
    nvs_handle_t h;
    if (nvs_open("pw_ai", NVS_READWRITE, &h) == ESP_OK) { nvs_set_str(h, "key", s_api_key); nvs_commit(h); nvs_close(h); }
}

void ai_agent_set_ws_url(const char *url)
{
    snprintf(s_ws_url, sizeof s_ws_url, "%s", url ? url : "");
    nvs_handle_t h;
    if (nvs_open("pw_ai", NVS_READWRITE, &h) == ESP_OK) { nvs_set_str(h, "ws", s_ws_url); nvs_commit(h); nvs_close(h); }
}

static void hist_push(const char *role, const char *content)
{
    if (s_hist_n >= HIST_TURNS * 2) {
        memmove(&s_hist[0], &s_hist[2], sizeof(chat_msg_t) * (HIST_TURNS * 2 - 2));
        s_hist_n -= 2;
    }
    snprintf(s_hist[s_hist_n].role, sizeof s_hist[s_hist_n].role, "%s", role);
    snprintf(s_hist[s_hist_n].content, sizeof s_hist[s_hist_n].content, "%s", content);
    s_hist_n++;
}

static bool call_deepseek_https(const char *prompt, char *reply, size_t rlen)
{
    if (!wifi_mgr_is_connected()) {
        snprintf(reply, rlen, "Нет Wi-Fi. Задайте:\nwifi <SSID> <PASS>");
        return false;
    }
    if (!s_api_key[0]) {
        snprintf(reply, rlen, "Задайте ключ DeepSeek:\naikey sk-...");
        return false;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", DEEPSEEK_MODEL);
    cJSON_AddNumberToObject(root, "max_tokens", 160);
    cJSON *msgs = cJSON_AddArrayToObject(root, "messages");

    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content",
        "Ты голосовой ИИ-помощник на умных часах. Отвечай по-русски, кратко и чётко (1-3 предложения, без markdown).");
    cJSON_AddItemToArray(msgs, sys);

    for (int i = 0; i < s_hist_n; i++) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "role", s_hist[i].role);
        cJSON_AddStringToObject(m, "content", s_hist[i].content);
        cJSON_AddItemToArray(msgs, m);
    }
    cJSON *u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content", prompt);
    cJSON_AddItemToArray(msgs, u);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return false;

    char auth[128]; snprintf(auth, sizeof auth, "Bearer %s", s_api_key);
    char *resp = heap_caps_calloc(1, 8192, MALLOC_CAP_SPIRAM);
    power_mgr_boost(4000);
    esp_http_client_config_t cfg = {
        .url = DEEPSEEK_URL, .method = HTTP_METHOD_POST, .timeout_ms = 20000, .crt_bundle_attach = esp_crt_bundle_attach
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    bool ok = false;
    if (cli && resp) {
        esp_http_client_set_header(cli, "Content-Type", "application/json");
        esp_http_client_set_header(cli, "Authorization", auth);
        if (esp_http_client_open(cli, (int)strlen(body)) == ESP_OK) {
            esp_http_client_write(cli, body, (int)strlen(body));
            esp_http_client_fetch_headers(cli);
            int code = esp_http_client_get_status_code(cli);
            int total = 0, r;
            while (total < 8191 && (r = esp_http_client_read(cli, resp + total, 8191 - total)) > 0) total += r;
            resp[total] = 0;
            if (code != 200) {
                /* HTTP-код виден прямо на экране часов: 401 — неверный ключ,
                   402 — нет баланса, 429 — лимит запросов. */
                ESP_LOGW(TAG, "DeepSeek HTTP %d: %.180s", code, resp);
                snprintf(reply, rlen, "DeepSeek HTTP %d", code);
            } else {
                cJSON *j  = cJSON_Parse(resp);
                cJSON *ch = j ? cJSON_GetObjectItem(j, "choices") : NULL;
                cJSON *c0 = cJSON_IsArray(ch) ? cJSON_GetArrayItem(ch, 0) : NULL;
                cJSON *mg = c0 ? cJSON_GetObjectItem(c0, "message") : NULL;
                const char *txt = mg ? cJSON_GetStringValue(cJSON_GetObjectItem(mg, "content")) : NULL;
                if (txt && txt[0]) {
                    snprintf(reply, rlen, "%s", txt);
                    hist_push("user", prompt);
                    hist_push("assistant", reply);
                    ok = true;
                } else {
                    ESP_LOGW(TAG, "DeepSeek raw: %.180s", resp);
                    snprintf(reply, rlen, "Ошибка ответа DeepSeek");
                }
                cJSON_Delete(j);
            }
            esp_http_client_close(cli);
        } else snprintf(reply, rlen, "Нет связи с DeepSeek");
    }
    if (cli) esp_http_client_cleanup(cli);
    free(resp); free(body);
    return ok;
}

static void ws_ev(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    esp_websocket_event_data_t *ev = (esp_websocket_event_data_t *)data;
    if (id == WEBSOCKET_EVENT_CONNECTED) {
        s_state = AI_ST_READY;
        const char *hello = "{\"type\":\"hello\",\"version\":1,\"transport\":\"websocket\","
                            "\"audio_params\":{\"format\":\"pcm\",\"sample_rate\":16000,\"channels\":1,\"frame_duration\":40}}";
        esp_websocket_client_send_text(s_ws, hello, strlen(hello), pdMS_TO_TICKS(150));
    } else if (id == WEBSOCKET_EVENT_DATA) {
        if (ev->op_code == 0x02 && ev->data_len > 0) {
            s_state = AI_ST_SPEAKING;
            if (audio_ctrl_spk_on()) audio_spk_write((const int16_t *)ev->data_ptr, ev->data_len);
        } else if (ev->op_code == 0x01 && ev->data_len > 0) {
            cJSON *j = cJSON_ParseWithLength(ev->data_ptr, ev->data_len);
            const char *txt = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "text")) : NULL;
            const char *st  = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "state")) : NULL;
            if (txt) snprintf(s_text, sizeof s_text, "%s", txt);
            if (st && !strcmp(st, "stop")) s_state = AI_ST_READY;
            cJSON_Delete(j);
        }
    }
}

static void ai_worker_task(void *arg)
{
    (void)arg;
    enum { CHUNK = 640 };
    int16_t *pcm = heap_caps_malloc(CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    char qtxt[256];
    int wait_wifi_ticks = 0;

    while (s_open) {
        if (s_state == AI_ST_CONNECTING) {
            char ssid[33] = {0}, pass[65] = {0};
            wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
            if (!ssid[0]) {
                s_state = AI_ST_ERROR;
                snprintf(s_text, sizeof s_text, "Wi-Fi не настроен.\nНажмите Wi-Fi ниже");
            } else if (wifi_mgr_is_connected()) {
                if (s_ws_url[0] && !s_ws) {
                    esp_websocket_client_config_t cfg = {.uri = s_ws_url, .buffer_size = 4096};
                    s_ws = esp_websocket_client_init(&cfg);
                    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_ev, NULL);
                    esp_websocket_client_start(s_ws);
                } else {
                    s_state = AI_ST_READY;
                    snprintf(s_text, sizeof s_text, "DeepSeek готов.\nУдерживайте ГОВОРИТЬ");
                }
            } else {
                const char *err = wifi_mgr_last_err();
                if (err && err[0]) {
                    s_state = AI_ST_ERROR;
                    snprintf(s_text, sizeof s_text, "Wi-Fi: %s", err);
                } else {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    if (++wait_wifi_ticks < 80) continue; /* ждём до 8 с подключения Wi-Fi */
                    s_state = AI_ST_ERROR;
                    snprintf(s_text, sizeof s_text, "Нет связи с Wi-Fi.\nПроверьте вкладку Wi-Fi");
                }
            }
        }
        if (pcm && s_state == AI_ST_LISTENING && s_ws && esp_websocket_client_is_connected(s_ws) && audio_ctrl_mic_on()) {
            if (audio_mic_read(pcm, CHUNK) > 0) {
                esp_websocket_client_send_bin(s_ws, (const char *)pcm, CHUNK * 2, pdMS_TO_TICKS(100));
            } else {
                /* Не крутимся в tight-loop при неудачном чтении PCM (кодек ещё не открыт,
                   таймаут I2C): иначе Task WDT перезагрузит часы. */
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            continue;
        }
        if (xQueueReceive(s_q_ask, qtxt, pdMS_TO_TICKS(40)) == pdTRUE) {
            s_state = AI_ST_THINKING;
            snprintf(s_text, sizeof s_text, "Запрос: %s", qtxt);
            char reply[384] = {0};
            bool ok = call_deepseek_https(qtxt, reply, sizeof reply);
            snprintf(s_text, sizeof s_text, "%s", reply);
            s_state = ok ? AI_ST_SPEAKING : AI_ST_ERROR;
            if (ok && audio_ctrl_spk_on()) {
                voice_say(VOICE_HAPPY);
                if (ble_android_connected()) {
                    cJSON *tts = cJSON_CreateObject();
                    cJSON_AddStringToObject(tts, "c", "tts");
                    cJSON_AddStringToObject(tts, "text", reply);
                    char *js = cJSON_PrintUnformatted(tts);
                    if (js) { ble_android_send_json(js); free(js); }
                    cJSON_Delete(tts);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(600));
            if (s_open) s_state = AI_ST_READY;
        }
    }
    if (s_ws) { esp_websocket_client_stop(s_ws); esp_websocket_client_destroy(s_ws); s_ws = NULL; }
    free(pcm);
    wifi_mgr_release();
    s_worker = NULL;
    vTaskDelete(NULL);
}

void ai_agent_open(void)
{
    if (!s_q_ask) ai_agent_init();
    if (s_worker) {
        s_open = true;
        audio_set_ai_mode(true);
        return;
    }
    char ssid[33] = {0}, pass[65] = {0};
    wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
    wifi_mgr_acquire(ssid[0] != 0);
    audio_set_ai_mode(true);
    s_open = true;
    if (!ssid[0]) {
        s_state = AI_ST_ERROR;
        snprintf(s_text, sizeof s_text, "Wi-Fi не настроен.\nНажмите Wi-Fi ниже");
    } else if (wifi_mgr_is_connected()) {
        s_state = AI_ST_READY;
        snprintf(s_text, sizeof s_text, "DeepSeek готов.\nУдерживайте ГОВОРИТЬ");
    } else {
        s_state = AI_ST_CONNECTING;
        snprintf(s_text, sizeof s_text, "Подключение к\n%s...", ssid);
    }
    /* 10240 байт: DeepSeek HTTPS (mbedTLS + crt bundle + cJSON) требует больше 8 КБ стека */
    if (xTaskCreatePinnedToCore(ai_worker_task, "ai_worker", 10240, NULL, 5, &s_worker, 1) != pdPASS) {
        s_open = false;
        s_state = AI_ST_ERROR;
        audio_set_ai_mode(false);
        wifi_mgr_release();
    }
}

void ai_agent_close(void)
{
    s_open = false; s_state = AI_ST_OFF;
    audio_set_ai_mode(false);
    for (int i = 0; i < 40 && s_worker; i++) vTaskDelay(pdMS_TO_TICKS(25));
}

void ai_agent_ptt(bool pressed)
{
    if (pressed) {
        if (!audio_ctrl_mic_on()) { snprintf(s_text, sizeof s_text, "Микрофон выключен!\nВключите МИКР"); return; }
        s_state = AI_ST_LISTENING;
        snprintf(s_text, sizeof s_text, "Слушаю...");
        if (s_ws && esp_websocket_client_is_connected(s_ws)) {
            static const char start_msg[] = "{\"type\":\"listen\",\"state\":\"start\",\"mode\":\"manual\"}";
            esp_websocket_client_send_text(s_ws, start_msg, sizeof(start_msg) - 1, pdMS_TO_TICKS(80));
        } else if (ble_android_connected())
            ble_android_send_json("{\"c\":\"ai_listen_start\"}\n");
    } else if (s_state == AI_ST_LISTENING) {
        s_state = AI_ST_THINKING;
        snprintf(s_text, sizeof s_text, "Обработка речи...");
        if (s_ws && esp_websocket_client_is_connected(s_ws)) {
            static const char stop_msg[] = "{\"type\":\"listen\",\"state\":\"stop\"}";
            esp_websocket_client_send_text(s_ws, stop_msg, sizeof(stop_msg) - 1, pdMS_TO_TICKS(80));
        } else if (ble_android_connected())
            ble_android_send_json("{\"c\":\"ai_listen_stop\"}\n");
    }
}

void ai_agent_submit_text(const char *user_text)
{
    if (!user_text || !user_text[0]) return;
    if (!s_q_ask) ai_agent_init();
    char buf[256]; snprintf(buf, sizeof buf, "%s", user_text);
    xQueueSend(s_q_ask, buf, 0);
}

int ai_agent_state(void) { return s_state; }
const char *ai_agent_text(void) { return s_text; }
