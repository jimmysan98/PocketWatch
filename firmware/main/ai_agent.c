#include "board.h"
#include "app_ai.h"
#include "voice.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "deepseek_ai";

#define DEEPSEEK_URL         "https://api.deepseek.com/chat/completions"
#define DEEPSEEK_MODEL       "deepseek-chat"
/* Ключ НЕ хранится в исходниках/прошивке: GitHub push protection блокирует публичные
   репозитории с секретами. Ключ задаётся один раз через NVS: веб-панель (Настройки →
   DeepSeek key) или консоль `aikey sk-...`; после этого он persists в NVS и имеет приоритет. */
#define DEEPSEEK_DEFAULT_KEY ""
#define HIST_TURNS           4

#define WIFI_WAIT_MS          8000                /* сколько ждём Wi-Fi перед HTTPS */
#define CONNECT_GRACE_US      2000000LL           /* первые 2 с не показываем старую ошибку Wi-Fi */
#define LISTEN_TIMEOUT_MS     10000u              /* 10 с: ответ Android после PTT */
#define WS_LISTEN_TIMEOUT_MS  15000u              /* 15 с: ответ WS-сервера после PTT */
#define WS_CONNECT_MAX_TICKS  100                 /* ~10 с на подъём WebSocket */

typedef struct { char role[12]; char content[256]; } chat_msg_t;

static char s_api_key[96] = DEEPSEEK_DEFAULT_KEY;
static char s_ws_url[160] = ""; /* опционально: ws://ip:8000/xiaozhi/v1/ для PCM 16 кГц */
static chat_msg_t s_hist[HIST_TURNS * 2];
static int s_hist_n = 0;

static volatile int  s_state = AI_ST_OFF;
static volatile bool s_open  = false;
static char s_text[384] = "Удерживайте ГОВОРИТЬ";
static SemaphoreHandle_t s_txt_mtx = NULL;

static QueueHandle_t s_q_ask = NULL;
static TaskHandle_t  s_worker = NULL;
static esp_websocket_client_handle_t s_ws = NULL;
/* Дедлайн ожидания ответа после PTT (Android ai_ask / WS): 0 = не активен.
   Храним 32-битные миллисекунды, а не 64-битные микросекунды: 64-битная запись/чтение
   между задачами на 32-битном Xtensa не атомарны (могла проскочить «оторванная» половина
   и дать ложный таймаут). */
static volatile uint32_t s_listen_deadline_ms = 0;
/* ERROR из-за Wi-Fi — не терминальный: когда связь восстановится, worker переподключится */
static volatile bool s_err_wifi = false;
/* Экран переоткрыли, пока worker ещё жив: сбросить таймеры/ошибки */
static volatile bool s_restart_req = false;

static uint32_t now_ms32(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static bool deadline_passed(void)
{
    uint32_t d = s_listen_deadline_ms;
    return d != 0 && (int32_t)(now_ms32() - d) > 0;
}

static void deadline_set(uint32_t ms)
{
    s_listen_deadline_ms = ms ? (now_ms32() + ms) : 0;
}

/* ---------- потокобезопасный статус (раньше s_text гонялся между задачами) ---------- */
static void txt_lock_init(void)
{
    if (!s_txt_mtx) s_txt_mtx = xSemaphoreCreateMutex();
}

static void set_status_text(const char *text)
{
    txt_lock_init();
    if (s_txt_mtx && xSemaphoreTake(s_txt_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(s_text, sizeof s_text, "%s", text ? text : "");
        xSemaphoreGive(s_txt_mtx);
    }
}

void ai_agent_copy_text(char *dst, size_t n)
{
    if (!dst || !n) return;
    dst[0] = 0;
    txt_lock_init();
    if (s_txt_mtx && xSemaphoreTake(s_txt_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(dst, n, "%s", s_text);
        xSemaphoreGive(s_txt_mtx);
    }
}

void ai_agent_init(void)
{
    txt_lock_init();
    nvs_handle_t h;
    if (nvs_open("pw_ai", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof s_api_key;
        if (nvs_get_str(h, "key", s_api_key, &n) != ESP_OK)
            snprintf(s_api_key, sizeof s_api_key, "%s", DEEPSEEK_DEFAULT_KEY);
        n = sizeof s_ws_url;
        nvs_get_str(h, "ws", s_ws_url, &n);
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
    ESP_LOGI(TAG, "DeepSeek key updated (%u chars)", (unsigned)strlen(s_api_key));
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
        /* Wi-Fi держится через wifi_mgr_acquire(true) из ai_agent_open — даём ему до 8 с */
        for (int i = 0; i < WIFI_WAIT_MS / 100 && !wifi_mgr_is_connected() && s_open; i++)
            vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!wifi_mgr_is_connected()) {
        const char *we = wifi_mgr_last_err();
        if (we && we[0]) snprintf(reply, rlen, "Нет Wi-Fi: %s", we);
        else snprintf(reply, rlen, "Нет Wi-Fi.\nЗадайте: wifi <SSID> <PASS>");
        return false;
    }
    if (!s_api_key[0]) {
        snprintf(reply, rlen, "Нет ключа.\nЗадайте: aikey sk-...");
        return false;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) { snprintf(reply, rlen, "Нет памяти"); return false; }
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
    if (!body) { snprintf(reply, rlen, "Нет памяти"); return false; }

    char auth[128];
    snprintf(auth, sizeof auth, "Bearer %s", s_api_key);
    char *resp = heap_caps_calloc(1, 8192, MALLOC_CAP_SPIRAM);
    power_mgr_boost(4000);
    esp_http_client_config_t cfg = {
        .url = DEEPSEEK_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 25000,
        /* 2 КБ TX: тело запроса с историей не влезало в дефолтный буфер */
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    bool ok = false;
    if (cli && resp) {
        esp_http_client_set_header(cli, "Content-Type", "application/json");
        esp_http_client_set_header(cli, "Authorization", auth);
        esp_err_t oe = esp_http_client_open(cli, (int)strlen(body));
        if (oe == ESP_OK) {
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
        } else {
            /* Точная причина на экране: TLS/DNS/сеть */
            ESP_LOGW(TAG, "DeepSeek open failed: %s", esp_err_to_name(oe));
            snprintf(reply, rlen, "TLS/Сеть: %s", esp_err_to_name(oe));
        }
    } else {
        snprintf(reply, rlen, "Нет памяти под запрос");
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
        set_status_text("WS готов.\nГоворите или пишите");
        const char *hello = "{\"type\":\"hello\",\"version\":1,\"transport\":\"websocket\","
                            "\"audio_params\":{\"format\":\"pcm\",\"sample_rate\":16000,\"channels\":1,\"frame_duration\":40}}";
        esp_websocket_client_send_text(s_ws, hello, strlen(hello), pdMS_TO_TICKS(150));
    } else if (id == WEBSOCKET_EVENT_DISCONNECTED) {
        if (s_state != AI_ST_OFF) s_state = AI_ST_CONNECTING;
    } else if (id == WEBSOCKET_EVENT_DATA) {
        if (ev->op_code == 0x02 && ev->data_len > 0) {
            s_state = AI_ST_SPEAKING;
            deadline_set(0);
            if (audio_ctrl_spk_on()) audio_spk_write((const int16_t *)ev->data_ptr, ev->data_len);
        } else if (ev->op_code == 0x01 && ev->data_len > 0) {
            cJSON *j = cJSON_ParseWithLength(ev->data_ptr, ev->data_len);
            const char *txt = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "text")) : NULL;
            const char *st  = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "state")) : NULL;
            if (txt) set_status_text(txt);
            if (st && !strcmp(st, "stop")) { s_state = AI_ST_READY; deadline_set(0); }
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
    int ws_wait_ticks = 0;
    int64_t t_start = esp_timer_get_time();

    for (;;) {
    while (s_open) {
        int64_t now = esp_timer_get_time();

        /* Дедлайн после PTT: не зависаем в "Обработка речи..." навсегда */
        if (deadline_passed()) {
            deadline_set(0);
            if (s_state == AI_ST_THINKING || s_state == AI_ST_LISTENING) {
                /* По требованию: возвращаемся в READY с подсказкой, а не в терминальный ERROR */
                s_state = AI_ST_READY;
                set_status_text(s_ws ? "Нет ответа от WS-сервера.\nНажмите «Текст»"
                                     : "Нет ответа от Android.\nНажмите «Текст»");
            }
        }

        /* ERROR из-за Wi-Fi не терминальный: связь восстановилась — переподключаемся */
        if (s_state == AI_ST_ERROR && s_err_wifi && wifi_mgr_is_connected()) {
            s_err_wifi = false;
            t_start = now;
            wait_wifi_ticks = 0;
            ws_wait_ticks = 0;
            s_state = AI_ST_CONNECTING;
        }

        /* Экран переоткрыли, пока worker ещё работал: сбрасываем таймеры и старые ошибки */
        if (s_restart_req) {
            s_restart_req = false;
            t_start = now;
            wait_wifi_ticks = 0;
            ws_wait_ticks = 0;
            s_err_wifi = false;
            if (s_state != AI_ST_LISTENING && s_state != AI_ST_THINKING) s_state = AI_ST_CONNECTING;
        }

        if (s_state == AI_ST_CONNECTING) {
            char ssid[33] = {0}, pass[65] = {0};
            wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
            if (!ssid[0]) {
                s_state = AI_ST_ERROR;
                s_err_wifi = true;
                set_status_text("Wi-Fi не настроен.\nНажмите Wi-Fi ниже");
            } else if (wifi_mgr_is_connected()) {
                if (s_ws_url[0]) {
                    if (!s_ws) {
                        esp_websocket_client_config_t wcfg = {
                            .uri = s_ws_url, .buffer_size = 4096, .network_timeout_ms = 10000
                        };
                        s_ws = esp_websocket_client_init(&wcfg);
                        if (s_ws) {
                            esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_ev, NULL);
                            if (esp_websocket_client_start(s_ws) != ESP_OK) {
                                esp_websocket_client_destroy(s_ws);
                                s_ws = NULL;
                            } else {
                                set_status_text("Подключение WS...");
                            }
                        }
                        /* ws_wait_ticks НЕ сбрасываем: иначе при стабильном сбое init/start
                           счётчик не дойдёт до лимита и воркер застрянет в CONNECTING. */
                    }
                    if (s_ws && esp_websocket_client_is_connected(s_ws)) {
                        ws_wait_ticks = 0;
                        s_state = AI_ST_READY;
                        set_status_text("WS готов.\nГоворите или пишите");
                    } else if (++ws_wait_ticks > WS_CONNECT_MAX_TICKS) {
                        /* WS не поднялся за ~10 с — остаёмся в текстовом режиме DeepSeek */
                        if (s_ws) { esp_websocket_client_stop(s_ws); esp_websocket_client_destroy(s_ws); s_ws = NULL; }
                        s_state = AI_ST_READY;
                        set_status_text("WS недоступен.\nПишите текстом");
                    } else {
                        vTaskDelay(pdMS_TO_TICKS(100));
                        continue;
                    }
                } else {
                    s_state = AI_ST_READY;
                    set_status_text("DeepSeek готов.\nГоворите или пишите");
                }
            } else {
                wait_wifi_ticks++;
                const char *err = wifi_mgr_last_err();
                /* Первые 2 с не верим старой ошибке: Wi-Fi ещё реально пытается подключиться */
                if (err && err[0] && now - t_start > CONNECT_GRACE_US) {
                    char b[96];
                    snprintf(b, sizeof b, "Wi-Fi: %s", err);
                    s_state = AI_ST_ERROR;
                    s_err_wifi = true;
                    set_status_text(b);
                } else if (wait_wifi_ticks >= 80) {
                    s_state = AI_ST_ERROR;
                    s_err_wifi = true;
                    set_status_text("Нет связи с Wi-Fi.\nПроверьте вкладку Wi-Fi");
                } else {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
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
            deadline_set(0);
            s_err_wifi = false;
            s_state = AI_ST_THINKING;
            char b[300];
            snprintf(b, sizeof b, "Запрос: %s", qtxt);
            set_status_text(b);
            char reply[384] = {0};
            bool ok = call_deepseek_https(qtxt, reply, sizeof reply);
            set_status_text(reply[0] ? reply : (ok ? "Пустой ответ" : "Ошибка"));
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
    if (!s_open) break;
    /* Экран переоткрыли, пока останавливали WS: продолжаем работу в этом же worker'е,
       иначе новый ai_agent_open() не создаст задачу и UI останется без чата. */
    s_state = AI_ST_CONNECTING;
    s_err_wifi = false;
    deadline_set(0);
    }
    free(pcm);
    wifi_mgr_release();
    s_worker = NULL;
    vTaskDelete(NULL);
}

void ai_agent_open(void)
{
    txt_lock_init();
    if (!s_q_ask) ai_agent_init();
    deadline_set(0);
    if (s_worker) {
        s_open = true;
        audio_set_ai_mode(true);
        s_restart_req = true; /* worker сбросит таймеры и старые ошибки */
        if (s_state == AI_ST_OFF) s_state = AI_ST_CONNECTING;
        return;
    }
    char ssid[33] = {0}, pass[65] = {0};
    wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
    wifi_mgr_acquire(ssid[0] != 0);
    audio_set_ai_mode(true);
    s_open = true;
    /* ВСЕГДА стартуем с CONNECTING: worker сам поднимет WebSocket, даже если Wi-Fi уже подключён */
    s_state = AI_ST_CONNECTING;
    set_status_text(ssid[0] ? "Подключение..." : "Wi-Fi не настроен.\nНажмите Wi-Fi ниже");
    /* 10240 байт: DeepSeek HTTPS (mbedTLS + crt bundle + cJSON) требует больше 8 КБ стека */
    if (xTaskCreatePinnedToCore(ai_worker_task, "ai_worker", 10240, NULL, 5, &s_worker, 1) != pdPASS) {
        s_open = false;
        s_state = AI_ST_ERROR;
        set_status_text("Не хватило памяти под AI");
        audio_set_ai_mode(false);
        wifi_mgr_release();
    }
}

void ai_agent_close(void)
{
    s_open = false;
    s_state = AI_ST_OFF;
    deadline_set(0);
    audio_set_ai_mode(false);
    for (int i = 0; i < 40 && s_worker; i++) vTaskDelay(pdMS_TO_TICKS(25));
}

void ai_agent_ptt(bool pressed)
{
    if (pressed) {
        if (!audio_ctrl_mic_on()) {
            s_state = AI_ST_READY;
            set_status_text("Микрофон выключен!\nВключите МИКР");
            return;
        }
        bool ws_ok = s_ws && esp_websocket_client_is_connected(s_ws);
        if (!ws_ok && !ble_android_subscribed()) {
            /* Голосу некуда идти: НИКОГДА не зависаем в "Обработка речи..." */
            s_state = AI_ST_READY;
            set_status_text("Для голоса нужен WS/Android.\nНажмите «Текст» для чата");
            return;
        }
        s_state = AI_ST_LISTENING;
        deadline_set(0);
        set_status_text(ws_ok ? "Слушаю..." : "Слушаю (Android)...");
        if (ws_ok) {
            static const char start_msg[] = "{\"type\":\"listen\",\"state\":\"start\",\"mode\":\"manual\"}";
            esp_websocket_client_send_text(s_ws, start_msg, sizeof(start_msg) - 1, pdMS_TO_TICKS(80));
        } else {
            ble_android_send_json("{\"c\":\"ai_listen_start\"}\n");
        }
    } else if (s_state == AI_ST_LISTENING) {
        s_state = AI_ST_THINKING;
        set_status_text("Обработка речи...");
        /* Дедлайн ставим ВСЕГДА: если к моменту отпускания связь пропала (WS отвалился,
           Android отключился) — UI не должен вечно висеть в "Обработка речи...". */
        deadline_set(LISTEN_TIMEOUT_MS);
        if (s_ws && esp_websocket_client_is_connected(s_ws)) {
            static const char stop_msg[] = "{\"type\":\"listen\",\"state\":\"stop\"}";
            esp_websocket_client_send_text(s_ws, stop_msg, sizeof(stop_msg) - 1, pdMS_TO_TICKS(80));
            deadline_set(WS_LISTEN_TIMEOUT_MS);
        } else if (ble_android_connected()) {
            ble_android_send_json("{\"c\":\"ai_listen_stop\"}\n");
            deadline_set(LISTEN_TIMEOUT_MS);
        }
    }
}

void ai_agent_submit_text(const char *user_text)
{
    if (!user_text || !user_text[0]) return;
    if (!s_q_ask) ai_agent_init();
    deadline_set(0); /* осознанный текстовый запрос отменяет PTT-дедлайн */
    char buf[256];
    snprintf(buf, sizeof buf, "%s", user_text);
    if (xQueueSend(s_q_ask, buf, 0) != pdTRUE) {
        set_status_text("Очередь занята.\nПопробуйте ещё раз");
    }
}

int ai_agent_state(void) { return s_state; }
/* Совместимость: для UI используйте ai_agent_copy_text() */
const char *ai_agent_text(void) { return s_text; }
