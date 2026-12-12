/* firmware/main/ai_agent.c — Deepgram Nova-3 / Groq STT + DeepSeek Chat/R1 (математика и физика, только текст) */
#include "board.h"
#include "app_ai.h"
#include "cJSON.h"
#include "errno.h"
#include "esp_coexist.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "nvs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "deepseek_ai";

#define DEEPSEEK_URL         "https://api.deepseek.com/chat/completions"
#define DEEPSEEK_MODEL_CHAT  "deepseek-chat"
#define DEEPSEEK_MODEL_R1    "deepseek-reasoner"

/* Ключи НЕ хранятся в исходниках/прошивке: задаются через NVS (веб-панель или консоль). */
#define DEEPSEEK_DEFAULT_KEY ""
#define STT_DEFAULT_KEY      ""
#define STT_DEFAULT_MODEL    "nova-3"
#define STT_DEFAULT_URL      ""
#define HIST_TURNS           4

#define AI_TEXT_CAP          1536
#define AI_RESP_CAP          32768
#define STT_RESP_CAP         8192
#define AI_WORKER_STACK      12288

#define REC_SAMPLE_RATE      16000u
#define REC_MAX_SEC          10u
#define REC_MAX_BYTES        (REC_SAMPLE_RATE * 2u * REC_MAX_SEC) /* 320000 */
#define REC_MIN_BYTES        6400u                                /* 0.2 с */
#define WAV_HDR_SIZE         44u
#define REC_CHUNK_SMPS       640u                                 /* 40 мс @ 16 кГц */
#define SILENCE_THRESH       350
#define SILENCE_PAD_SMPS     2400u                                /* ±150 мс */

#define HTTP_TX_CHUNK        4096u
#define WIFI_WAIT_MS         8000
#define CONNECT_GRACE_US     2000000LL
#define LISTEN_TIMEOUT_MS    10000u

typedef struct {
    char role[12];
    char content[512];
} chat_msg_t;

static char s_api_key[128]  = DEEPSEEK_DEFAULT_KEY;
static char s_stt_key[128]  = STT_DEFAULT_KEY;
static char s_stt_url[192]  = STT_DEFAULT_URL;
static char s_stt_model[64] = STT_DEFAULT_MODEL;
static volatile bool s_reasoner = false;

static chat_msg_t s_hist[HIST_TURNS * 2];
static int s_hist_n = 0;

static volatile int      s_state = AI_ST_OFF;
static volatile bool     s_open  = false;
static char              s_text[AI_TEXT_CAP] = "Удерживайте ГОВОРИТЬ";
static uint32_t          s_text_revision = 1;
static SemaphoreHandle_t s_txt_mtx = NULL;

static QueueHandle_t     s_q_ask  = NULL;
static TaskHandle_t      s_worker = NULL;

static volatile uint32_t s_rec_bytes    = 0;
static volatile int64_t  s_rec_start_us = 0;
static volatile bool     s_rec_trigger  = false;
static volatile bool     s_rec_local    = false;

static volatile uint32_t s_listen_deadline_ms = 0;
static volatile bool     s_err_wifi           = false;
static volatile bool     s_restart_req        = false;

static uint32_t now_ms32(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool deadline_passed(void)
{
    uint32_t d = s_listen_deadline_ms;
    return d != 0 && (int32_t)(now_ms32() - d) > 0;
}

static void deadline_set(uint32_t ms)
{
    s_listen_deadline_ms = ms ? (now_ms32() + ms) : 0;
}

/* ---------- потокобезопасный доступ к тексту и настройкам ---------- */
static void txt_lock_init(void)
{
    if (!s_txt_mtx) s_txt_mtx = xSemaphoreCreateMutex();
}

static void set_status_text(const char *text)
{
    txt_lock_init();
    if (s_txt_mtx && xSemaphoreTake(s_txt_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(s_text, sizeof s_text, "%s", text ? text : "");
        ++s_text_revision;
        xSemaphoreGive(s_txt_mtx);
    }
}

bool ai_agent_read_text(char *dst, size_t n, uint32_t *revision)
{
    /* A busy worker must not stall LVGL. Retry on the next tick. */
    if (!dst || !n || !revision || !s_txt_mtx || xSemaphoreTake(s_txt_mtx, 0) != pdTRUE) return false;
    bool changed = *revision != s_text_revision;
    if (changed) {
        snprintf(dst, n, "%s", s_text);
        *revision = s_text_revision;
    }
    xSemaphoreGive(s_txt_mtx);
    return changed;
}

static void copy_cfg_str(const char *src, char *dst, size_t n)
{
    if (!dst || !n) return;
    dst[0] = 0;
    txt_lock_init();
    if (s_txt_mtx && xSemaphoreTake(s_txt_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(dst, n, "%s", src ? src : "");
        xSemaphoreGive(s_txt_mtx);
    }
}

/* ---------- NVS (pw_ai) — вызывается ТОЛЬКО вне ai_worker_task ---------- */
void ai_agent_init(void)
{
    txt_lock_init();
    nvs_handle_t h;
    if (nvs_open("pw_ai", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof s_api_key;
        if (nvs_get_str(h, "key", s_api_key, &n) != ESP_OK)
            snprintf(s_api_key, sizeof s_api_key, "%s", DEEPSEEK_DEFAULT_KEY);

        n = sizeof s_stt_key;
        if (nvs_get_str(h, "stt_key", s_stt_key, &n) != ESP_OK)
            snprintf(s_stt_key, sizeof s_stt_key, "%s", STT_DEFAULT_KEY);

        n = sizeof s_stt_url;
        if (nvs_get_str(h, "stt_url", s_stt_url, &n) != ESP_OK)
            snprintf(s_stt_url, sizeof s_stt_url, "%s", STT_DEFAULT_URL);

        n = sizeof s_stt_model;
        if (nvs_get_str(h, "stt_mod", s_stt_model, &n) != ESP_OK || !s_stt_model[0])
            snprintf(s_stt_model, sizeof s_stt_model, "%s", STT_DEFAULT_MODEL);

        uint8_t r1 = 0;
        if (nvs_get_u8(h, "r1", &r1) == ESP_OK) s_reasoner = (r1 != 0);

        nvs_close(h);
    }
    if (!s_q_ask) s_q_ask = xQueueCreate(3, 256);
}

static bool save_config_string(const char *key, char *dst, size_t size, const char *value)
{
    if (!value || strlen(value) >= size) return false;
    txt_lock_init();
    if (!s_txt_mtx || xSemaphoreTake(s_txt_mtx, pdMS_TO_TICKS(100)) != pdTRUE) return false;
    esp_err_t err = ESP_OK;
    if (strcmp(dst, value) != 0) {
        nvs_handle_t h;
        err = nvs_open("pw_ai", NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_str(h, key, value);
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err == ESP_OK) memcpy(dst, value, strlen(value) + 1);
    }
    xSemaphoreGive(s_txt_mtx);
    return err == ESP_OK;
}

bool ai_agent_set_key(const char *key)
{
    return save_config_string("key", s_api_key, sizeof s_api_key, key);
}

bool ai_agent_set_stt_key(const char *key)
{
    return save_config_string("stt_key", s_stt_key, sizeof s_stt_key, key);
}

bool ai_agent_set_stt_url(const char *url)
{
    return save_config_string("stt_url", s_stt_url, sizeof s_stt_url, url ? url : "");
}

bool ai_agent_set_stt_model(const char *model)
{
    return save_config_string("stt_mod", s_stt_model, sizeof s_stt_model,
                              model && *model ? model : STT_DEFAULT_MODEL);
}

void ai_agent_set_reasoner(bool on)
{
    s_reasoner = on;
    nvs_handle_t h;
    if (nvs_open("pw_ai", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "r1", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "DeepSeek mode -> %s", on ? "reasoner (R1)" : "chat");
}

bool ai_agent_is_reasoner(void)
{
    return s_reasoner;
}

void ai_agent_clear_history(void)
{
    txt_lock_init();
    if (s_txt_mtx && xSemaphoreTake(s_txt_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_hist_n = 0;
        snprintf(s_text, sizeof s_text, "Новая задача.\nГоворите или пишите");
        ++s_text_revision;
        xSemaphoreGive(s_txt_mtx);
    } else {
        s_hist_n = 0;
    }
    if (s_open && s_state == AI_ST_ERROR && wifi_mgr_is_connected()) {
        s_state = AI_ST_READY;
        s_err_wifi = false;
    }
}

bool ai_agent_has_key(void)
{
    return s_api_key[0] != 0;
}

bool ai_agent_has_stt_key(void)
{
    return s_stt_key[0] != 0;
}

void ai_agent_get_stt_url(char *buf, size_t n)
{
    copy_cfg_str(s_stt_url, buf, n);
}

void ai_agent_get_stt_model(char *buf, size_t n)
{
    copy_cfg_str(s_stt_model, buf, n);
}

uint32_t ai_agent_rec_ms(void)
{
    if (s_state != AI_ST_LISTENING) return 0;
    if (s_rec_local) return s_rec_bytes / 32u;
    int64_t dt = (esp_timer_get_time() - s_rec_start_us) / 1000;
    return dt > 0 ? (uint32_t)dt : 0;
}

/* ---------- история, WAV и обрезка тишины ---------- */
static void hist_push(const char *role, const char *content)
{
    txt_lock_init();
    if (s_txt_mtx && xSemaphoreTake(s_txt_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (s_hist_n >= HIST_TURNS * 2) {
            memmove(&s_hist[0], &s_hist[2], sizeof(chat_msg_t) * (HIST_TURNS * 2 - 2));
            s_hist_n -= 2;
        }
        snprintf(s_hist[s_hist_n].role, sizeof s_hist[s_hist_n].role, "%s", role);
        size_t len = strnlen(content, sizeof s_hist[s_hist_n].content - 1);
        while (len && ((unsigned char)content[len] & 0xc0) == 0x80) --len;
        memcpy(s_hist[s_hist_n].content, content, len);
        s_hist[s_hist_n].content[len] = 0;
        s_hist_n++;
        xSemaphoreGive(s_txt_mtx);
    }
}

static void trim_copy(const char *src, char *dst, size_t dst_cap)
{
    if (!dst || !dst_cap) return;
    dst[0] = 0;
    if (!src) return;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    size_t len = strlen(src);
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t' ||
                       src[len - 1] == '\r' || src[len - 1] == '\n')) {
        len--;
    }
    if (len >= dst_cap) {
        len = dst_cap - 1;
        while (len && ((unsigned char)src[len] & 0xc0) == 0x80) --len;
    }
    memcpy(dst, src, len);
    dst[len] = 0;
}

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void write_wav_header(uint8_t *hdr, uint32_t pcm_bytes)
{
    memcpy(hdr + 0, "RIFF", 4);
    wr_le32(hdr + 4, 36u + pcm_bytes);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    wr_le32(hdr + 16, 16u);                  /* PCM fmt chunk size */
    wr_le16(hdr + 20, 1u);                   /* PCM format */
    wr_le16(hdr + 22, 1u);                   /* 1 channel (mono) */
    wr_le32(hdr + 24, REC_SAMPLE_RATE);      /* 16000 Hz */
    wr_le32(hdr + 28, REC_SAMPLE_RATE * 2u); /* byte rate: 32000 B/s */
    wr_le16(hdr + 32, 2u);                   /* block align: 2 B */
    wr_le16(hdr + 34, 16u);                  /* 16 bits/sample */
    memcpy(hdr + 36, "data", 4);
    wr_le32(hdr + 40, pcm_bytes);
}

/* Обрезка тишины по краям (порог > 350, запас ±150 мс = 2400 сэмплов) */
static void trim_pcm_silence(const int16_t *pcm, size_t n_samples, size_t *out_start, size_t *out_len)
{
    size_t first = n_samples, last = 0;
    for (size_t i = 0; i < n_samples; i++) {
        int v = pcm[i];
        if (v < 0) v = -v;
        if (v > SILENCE_THRESH) {
            if (first == n_samples) first = i;
            last = i;
        }
    }
    if (first >= n_samples) {
        *out_start = 0;
        *out_len = n_samples;
        return;
    }
    size_t s = (first > SILENCE_PAD_SMPS) ? (first - SILENCE_PAD_SMPS) : 0;
    size_t e = (last + 1 + SILENCE_PAD_SMPS < n_samples) ? (last + 1 + SILENCE_PAD_SMPS) : n_samples;
    *out_start = s;
    *out_len = (e > s) ? (e - s) : n_samples;
}

/* ---------- санитайзер ответов под font_apple_20 + font_math_20 (ноль квадратов □) ---------- */
static bool is_supported_cp(uint32_t cp)
{
    /* font_apple_20: ASCII + спецсимволы + кириллица */
    if (cp >= 0x20 && cp <= 0x7E) return true;
    if (cp == 0x00B0 || cp == 0x00AB || cp == 0x00BB || cp == 0x2014 || cp == 0x2026) return true;
    if (cp == 0x0401 || cp == 0x0451 || (cp >= 0x0410 && cp <= 0x044F)) return true;

    /* font_math_20: греческие строчные и прописные */
    if ((cp >= 0x03B1 && cp <= 0x03C9) || cp == 0x00B5 || cp == 0x03D5) return true;
    if (cp == 0x0393 || cp == 0x0394 || cp == 0x0398 || cp == 0x039B || cp == 0x039E ||
        cp == 0x03A0 || cp == 0x03A3 || cp == 0x03A6 || cp == 0x03A8 || cp == 0x03A9 || cp == 0x2126) return true;

    /* font_math_20: степени и индексы */
    if (cp == 0x00B9 || cp == 0x00B2 || cp == 0x00B3 || cp == 0x2070 ||
        (cp >= 0x2074 && cp <= 0x207B) || (cp >= 0x2080 && cp <= 0x2089)) return true;

    /* font_math_20: операторы и геометрия */
    switch (cp) {
    case 0x00D7: case 0x00B7: case 0x22C5: case 0x00F7: case 0x00B1:
    case 0x2212: case 0x2013: case 0x2248: case 0x2260: case 0x2264: case 0x2265:
    case 0x221A: case 0x221E: case 0x222B: case 0x2211: case 0x2202:
    case 0x2192: case 0x2190: case 0x21D2: case 0x2208: case 0x2209: case 0x2282:
    case 0x222A: case 0x2229: case 0x2220: case 0x22A5: case 0x2225:
    case 0x00BD: case 0x00BC: case 0x00BE:
        return true;
    default:
        return false;
    }
}

static bool is_ascii_alpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static size_t append_str(char *dst, size_t cap, size_t out, const char *s)
{
    while (*s && out + 1 < cap) dst[out++] = *s++;
    return out;
}

static size_t utf8_decode(const char *s, uint32_t *cp)
{
    unsigned char b0 = (unsigned char)s[0];
    if (b0 < 0x80) { *cp = b0; return 1; }
    if ((b0 & 0xE0) == 0xC0 && s[1]) {
        *cp = ((uint32_t)(b0 & 0x1F) << 6) | ((unsigned char)s[1] & 0x3F);
        return 2;
    }
    if ((b0 & 0xF0) == 0xE0 && s[1] && s[2]) {
        *cp = ((uint32_t)(b0 & 0x0F) << 12) | (((uint32_t)((unsigned char)s[1] & 0x3F)) << 6) | ((unsigned char)s[2] & 0x3F);
        return 3;
    }
    if ((b0 & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        *cp = ((uint32_t)(b0 & 0x07) << 18) | (((uint32_t)((unsigned char)s[1] & 0x3F)) << 12) |
              (((uint32_t)((unsigned char)s[2] & 0x3F)) << 6) | ((unsigned char)s[3] & 0x3F);
        return 4;
    }
    *cp = 0;
    return 1;
}

static void sanitize_ai_reply(const char *src, char *dst, size_t cap)
{
    if (!dst || !cap) return;
    dst[0] = 0;
    if (!src) return;

    static const struct { const char *cmd; const char *uni; } LATEX[] = {
        {"rightarrow", "→"}, {"Rightarrow", "⇒"}, {"leftarrow", "←"}, {"varepsilon", "ε"},
        {"parallel", "∥"},   {"partial", "∂"},    {"approx", "≈"},    {"varphi", "φ"},
        {"lambda", "λ"},     {"Lambda", "Λ"},     {"subset", "⊂"},    {"times", "×"},
        {"alpha", "α"},      {"gamma", "γ"},      {"Gamma", "Γ"},     {"delta", "δ"},
        {"Delta", "Δ"},      {"theta", "θ"},      {"Theta", "Θ"},     {"sigma", "σ"},
        {"Sigma", "Σ"},      {"omega", "ω"},      {"Omega", "Ω"},     {"infty", "∞"},
        {"notin", "∉"},      {"angle", "∠"},      {"cdot", "·"},      {"sqrt", "√"},
        {"beta", "β"},       {"perp", "⊥"},       {"leq", "≤"},       {"geq", "≥"},
        {"neq", "≠"},        {"rho", "ρ"},        {"phi", "φ"},       {"Phi", "Φ"},
        {"psi", "ψ"},        {"Psi", "Ψ"},        {"tau", "τ"},       {"chi", "χ"},
        {"div", "÷"},        {"sum", "∑"},        {"int", "∫"},       {"cup", "∪"},
        {"cap", "∩"},        {"mu", "μ"},         {"nu", "ν"},        {"pi", "π"},
        {"Pi", "Π"},         {"xi", "ξ"},         {"Xi", "Ξ"},        {"pm", "±"},
        {"le", "≤"},         {"ge", "≥"},         {"ne", "≠"},        {"to", "→"},
        {"in", "∈"},
    };

    size_t out = 0;
    const char *p = src;
    int nl_run = 0;

    while (*p && out + 1 < cap) {
        if (*p == '\r') { p++; continue; }

        /* Убираем markdown: **, ###, `, $ */
        if (p[0] == '*' && p[1] == '*') { p += 2; continue; }
        if (p[0] == '`') { p++; continue; }
        if (p[0] == '$') { p++; continue; }
        if (p[0] == '#' && (out == 0 || dst[out - 1] == '\n')) {
            while (*p == '#') p++;
            while (*p == ' ') p++;
            continue;
        }

        /* LaTeX-команды и скобки \[, \], \(, \) */
        if (p[0] == '\\') {
            if (p[1] == '[' || p[1] == ']' || p[1] == '(' || p[1] == ')') {
                p += 2;
                continue;
            }
            if (p[1] == ',' || p[1] == ';' || p[1] == ' ' || p[1] == '!') {
                if (out > 0 && dst[out - 1] != ' ') dst[out++] = ' ';
                p += 2;
                continue;
            }
            bool matched = false;
            for (size_t i = 0; i < sizeof(LATEX) / sizeof(LATEX[0]); i++) {
                size_t clen = strlen(LATEX[i].cmd);
                if (!strncmp(p + 1, LATEX[i].cmd, clen) && !is_ascii_alpha(p[1 + clen])) {
                    out = append_str(dst, cap, out, LATEX[i].uni);
                    p += 1 + clen;
                    if (*p == ' ' && is_ascii_alpha(p[1])) p++;
                    matched = true;
                    nl_run = 0;
                    break;
                }
            }
            if (matched) continue;
            /* Прочие служебные команды вроде \text{...} / \mathrm{...}: убираем имя команды */
            if (is_ascii_alpha(p[1])) {
                p++;
                while (is_ascii_alpha(*p)) p++;
                continue;
            }
            p++;
            continue;
        }

        if (*p == '\n') {
            while (out > 0 && dst[out - 1] == ' ') out--;
            if (out > 0 && nl_run < 2) {
                dst[out++] = '\n';
                nl_run++;
            }
            p++;
            continue;
        }
        if (*p == '\t') {
            if (out > 0 && dst[out - 1] != ' ' && dst[out - 1] != '\n') dst[out++] = ' ';
            p++;
            continue;
        }

        uint32_t cp = 0;
        size_t adv = utf8_decode(p, &cp);

        /* Нормализация частых неотображаемых символов к поддерживаемым */
        if (cp == 0x00A0) {
            if (out > 0 && dst[out - 1] != ' ') dst[out++] = ' ';
            p += adv;
            continue;
        }
        if (cp == 0x2018 || cp == 0x2019) { dst[out++] = '\''; nl_run = 0; p += adv; continue; }
        if (cp == 0x201C || cp == 0x201D) { dst[out++] = '"';  nl_run = 0; p += adv; continue; }
        if (cp == 0x2022) { dst[out++] = '-'; nl_run = 0; p += adv; continue; }
        if (cp == 0x2217) { out = append_str(dst, cap, out, "·"); nl_run = 0; p += adv; continue; }

        if (is_supported_cp(cp)) {
            if (out + adv < cap) {
                memcpy(dst + out, p, adv);
                out += adv;
                nl_run = 0;
            }
        }
        p += adv;
    }

    while (out > 0 && (dst[out - 1] == ' ' || dst[out - 1] == '\n')) out--;
    dst[out] = 0;
}

/* ---------- устойчивый чанковый HTTPS POST (без ESP_ERR_HTTP_EAGAIN) ---------- */
static bool extract_host_port(const char *url, char *host, size_t hcap, char *port, size_t pcap, bool *is_https)
{
    if (!url || !host || !hcap || !port || !pcap) return false;
    const char *p = NULL;
    if (!strncmp(url, "https://", 8)) {
        p = url + 8;
        snprintf(port, pcap, "443");
        if (is_https) *is_https = true;
    } else if (!strncmp(url, "http://", 7)) {
        p = url + 7;
        snprintf(port, pcap, "80");
        if (is_https) *is_https = false;
    } else {
        return false;
    }
    size_t i = 0;
    while (*p && *p != '/' && *p != ':' && *p != '?' && *p != '#') {
        if (i + 1 < hcap) host[i++] = *p;
        p++;
    }
    host[i] = 0;
    if (!host[0]) return false;
    if (*p == ':') {
        p++;
        size_t j = 0;
        while (*p && *p != '/' && *p != '?' && *p != '#') {
            if (j + 1 < pcap) port[j++] = *p;
            p++;
        }
        if (j > 0) port[j] = 0;
    }
    return true;
}

static bool https_post_raw(const char *url,
                           const char *content_type,
                           const char *auth_hdr, const char *auth_val,
                           const uint8_t *body, size_t body_len,
                           int timeout_ms,
                           char *resp_buf, size_t resp_cap,
                           int *out_http_code,
                           char *err_buf, size_t err_cap)
{
    if (out_http_code) *out_http_code = 0;
    if (err_buf && err_cap) err_buf[0] = 0;
    if (resp_buf && resp_cap) resp_buf[0] = 0;

    char host[128] = {0};
    char port[12]  = {0};
    bool is_https  = true;
    if (!extract_host_port(url, host, sizeof host, port, sizeof port, &is_https)) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "Неверный URL");
        return false;
    }

    if (timeout_ms < 10000) timeout_ms = 10000;
    power_mgr_boost((uint32_t)timeout_ms + 5000u);
    wifi_mgr_set_high_perf(true);
    esp_coex_preference_set(ESP_COEX_PREFER_WIFI);

    /* Явная проверка IPv4 DNS до старта TLS */
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    int dns_rc = getaddrinfo(host, port, &hints, &res);
    if (dns_rc != 0 || !res) {
        ESP_LOGW(TAG, "DNS failed for %s:%s rc=%d", host, port, dns_rc);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "DNS ошибка (%s)", host);
        esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
        wifi_mgr_set_high_perf(false);
        return false;
    }
    freeaddrinfo(res);

    esp_err_t last_err = ESP_FAIL;
    int last_tls_code = 0, last_tls_flags = 0, last_errno = 0;
    bool ok = false;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (resp_buf && resp_cap) resp_buf[0] = 0;
        last_err = ESP_FAIL;
        last_tls_code = 0;
        last_tls_flags = 0;
        last_errno = 0;

        esp_http_client_config_t cfg = {
            .url = url,
            .method = HTTP_METHOD_POST,
            .timeout_ms = timeout_ms,
            .buffer_size = 4096,
            .buffer_size_tx = 4096,
            .keep_alive_enable = false,
            .addr_type = HTTP_ADDR_TYPE_INET,
            .crt_bundle_attach = is_https ? esp_crt_bundle_attach : NULL,
        };
        esp_http_client_handle_t cli = esp_http_client_init(&cfg);
        if (!cli) {
            if (err_buf && err_cap) snprintf(err_buf, err_cap, "Нет памяти под HTTP");
            break;
        }

        esp_http_client_set_header(cli, "Content-Type", content_type ? content_type : "application/json");
        esp_http_client_set_header(cli, "Accept-Encoding", "identity");
        esp_http_client_set_header(cli, "Connection", "close");
        if (auth_hdr && auth_hdr[0] && auth_val && auth_val[0]) {
            esp_http_client_set_header(cli, auth_hdr, auth_val);
        }

        esp_err_t oerr = esp_http_client_open(cli, (int)body_len);
        if (oerr != ESP_OK) {
            last_err = oerr;
            esp_http_client_get_and_clear_last_tls_error(cli, &last_tls_code, &last_tls_flags);
            last_errno = esp_http_client_get_errno(cli);
            ESP_LOGW(TAG, "HTTPS open attempt %d (%s) failed: %s tls=-0x%04X errno=%d",
                     attempt + 1, host, esp_err_to_name(oerr),
                     (unsigned)(last_tls_code < 0 ? -last_tls_code : last_tls_code), last_errno);
            esp_http_client_cleanup(cli);
            if (attempt == 0 && s_open) vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        /* Чанковая отправка тела по 4096 байт с уступкой планировщику и повторами при EAGAIN */
        bool tx_ok = true;
        size_t sent = 0;
        int tx_retries = 0;
        while (sent < body_len) {
            if (!s_open) { tx_ok = false; last_err = ESP_ERR_INVALID_STATE; break; }
            size_t chunk = body_len - sent;
            if (chunk > HTTP_TX_CHUNK) chunk = HTTP_TX_CHUNK;
            int w = esp_http_client_write(cli, (const char *)(body + sent), (int)chunk);
            if (w > 0) {
                sent += (size_t)w;
                tx_retries = 0;
                if (sent < body_len) vTaskDelay(1);
            } else {
                int se = esp_http_client_get_errno(cli);
                bool is_again = (w == 0 || w == -ESP_ERR_HTTP_EAGAIN || se == EAGAIN || se == EWOULDBLOCK);
                if (is_again && ++tx_retries <= 20) {
                    power_mgr_boost(10000);
                    vTaskDelay(pdMS_TO_TICKS(50));
                    continue;
                }
                last_err = (w == -ESP_ERR_HTTP_EAGAIN) ? ESP_ERR_HTTP_EAGAIN : ESP_FAIL;
                esp_http_client_get_and_clear_last_tls_error(cli, &last_tls_code, &last_tls_flags);
                last_errno = se;
                tx_ok = false;
                break;
            }
        }

        /* Чтение заголовков с повтором при -ESP_ERR_HTTP_EAGAIN */
        int64_t hdr_len = -1;
        if (tx_ok) {
            for (int hr = 0; hr < 5; hr++) {
                if (!s_open) { hdr_len = -1; last_err = ESP_ERR_INVALID_STATE; break; }
                power_mgr_boost((uint32_t)timeout_ms);
                hdr_len = esp_http_client_fetch_headers(cli);
                if (hdr_len >= 0) break;
                if (hdr_len == -ESP_ERR_HTTP_EAGAIN && hr < 4) {
                    vTaskDelay(pdMS_TO_TICKS(50));
                    continue;
                }
                last_err = (hdr_len == -ESP_ERR_HTTP_EAGAIN) ? ESP_ERR_HTTP_EAGAIN : ESP_FAIL;
                esp_http_client_get_and_clear_last_tls_error(cli, &last_tls_code, &last_tls_flags);
                last_errno = esp_http_client_get_errno(cli);
                break;
            }
        }

        /* Чтение тела ответа с обработкой EAGAIN и проверкой завершения */
        bool rx_ok = false;
        if (tx_ok && hdr_len >= 0) {
            size_t total = 0;
            int rx_retries = 0;
            char sink[256];
            rx_ok = true;
            for (;;) {
                if (!s_open) { rx_ok = false; last_err = ESP_ERR_INVALID_STATE; break; }
                int r;
                if (resp_buf && resp_cap > 1 && total < resp_cap - 1) {
                    size_t avail = resp_cap - 1 - total;
                    if (avail > 4096) avail = 4096;
                    r = esp_http_client_read(cli, resp_buf + total, (int)avail);
                } else {
                    r = esp_http_client_read(cli, sink, sizeof sink);
                }
                if (r > 0) {
                    if (resp_buf && resp_cap > 1 && total < resp_cap - 1) {
                        total += (size_t)r;
                        resp_buf[total] = 0;
                    }
                    rx_retries = 0;
                    continue;
                }
                if (r == 0) {
                    if (total > 0 || esp_http_client_is_complete_data_received(cli)) break;
                    int se = esp_http_client_get_errno(cli);
                    if ((se == EAGAIN || se == EWOULDBLOCK) && ++rx_retries <= 6) {
                        vTaskDelay(pdMS_TO_TICKS(50));
                        continue;
                    }
                    break;
                }
                if (r == -ESP_ERR_HTTP_EAGAIN) {
                    if (esp_http_client_is_complete_data_received(cli)) break;
                    if (++rx_retries <= 6) {
                        vTaskDelay(pdMS_TO_TICKS(50));
                        continue;
                    }
                    if (total > 0) break;
                    last_err = ESP_ERR_HTTP_EAGAIN;
                    rx_ok = false;
                    break;
                }
                last_err = ESP_FAIL;
                esp_http_client_get_and_clear_last_tls_error(cli, &last_tls_code, &last_tls_flags);
                last_errno = esp_http_client_get_errno(cli);
                rx_ok = false;
                break;
            }
        }

        if (tx_ok && hdr_len >= 0 && rx_ok) {
            if (out_http_code) *out_http_code = esp_http_client_get_status_code(cli);
            esp_http_client_close(cli);
            esp_http_client_cleanup(cli);
            ok = true;
            break;
        }

        ESP_LOGW(TAG, "HTTPS attempt %d (%s) failed: err=%s tls=-0x%04X flags=0x%x errno=%d",
                 attempt + 1, host, esp_err_to_name(last_err),
                 (unsigned)(last_tls_code < 0 ? -last_tls_code : last_tls_code),
                 (unsigned)last_tls_flags, last_errno);

        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        if (attempt == 0 && s_open) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }

    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
    wifi_mgr_set_high_perf(false);

    if (!ok && err_buf && err_cap) {
        if (last_tls_code != 0) {
            unsigned code = (unsigned)(last_tls_code < 0 ? -last_tls_code : last_tls_code);
            snprintf(err_buf, err_cap, "TLS -0x%04X", code);
        } else if (last_errno > 0) {
            snprintf(err_buf, err_cap, "TCP errno=%d", last_errno);
        } else if (last_err == ESP_ERR_HTTP_EAGAIN) {
            snprintf(err_buf, err_cap, "Таймаут сети (EAGAIN)");
        } else if (last_err == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME) {
            snprintf(err_buf, err_cap, "DNS ошибка");
        } else {
            snprintf(err_buf, err_cap, "Сеть: %s", esp_err_to_name(last_err));
        }
    }
    return ok;
}

static bool wait_for_wifi(char *err, size_t elen)
{
    if (!wifi_mgr_is_connected()) {
        for (int i = 0; i < WIFI_WAIT_MS / 100 && !wifi_mgr_is_connected() && s_open; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    if (!wifi_mgr_is_connected()) {
        const char *we = wifi_mgr_last_err();
        if (we && we[0]) snprintf(err, elen, "Нет Wi-Fi: %s", we);
        else snprintf(err, elen, "Нет Wi-Fi.\nЗадайте: wifi <SSID> <PASS>");
        return false;
    }
    return true;
}

/* ---------- STT: Deepgram Nova-3 (сырой WAV) + автодетект Groq (gsk_...) ---------- */
static bool call_stt_groq(const uint8_t *wav, size_t wav_len,
                          const char *stt_key, const char *stt_url, const char *stt_model,
                          char *out, size_t out_len)
{
    static const char BOUNDARY[] = "----PWBoundary7e31";
    const char *model = (stt_model[0] && strncmp(stt_model, "nova", 4) != 0 && strncmp(stt_model, "gemini", 6) != 0)
                        ? stt_model : "whisper-large-v3-turbo";
    const char *url = stt_url[0] ? stt_url : "https://api.groq.com/openai/v1/audio/transcriptions";

    char part_head[256];
    int head_len = snprintf(part_head, sizeof part_head,
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n", BOUNDARY);

    char part_tail[384];
    int tail_len = snprintf(part_tail, sizeof part_tail,
        "\r\n--%s\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n%s"
        "\r\n--%s\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\nru"
        "\r\n--%s\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\njson"
        "\r\n--%s--\r\n",
        BOUNDARY, model, BOUNDARY, BOUNDARY, BOUNDARY);

    if (head_len <= 0 || tail_len <= 0) {
        snprintf(out, out_len, "Ошибка формы STT");
        return false;
    }

    size_t body_len = (size_t)head_len + wav_len + (size_t)tail_len;
    uint8_t *body = heap_caps_malloc(body_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char    *resp = heap_caps_calloc(1, STT_RESP_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body || !resp) {
        free(body);
        free(resp);
        snprintf(out, out_len, "Нет памяти под STT");
        return false;
    }

    memcpy(body, part_head, (size_t)head_len);
    memcpy(body + head_len, wav, wav_len);
    memcpy(body + head_len + wav_len, part_tail, (size_t)tail_len);

    char ct[96], auth[160], err_msg[96] = {0};
    snprintf(ct, sizeof ct, "multipart/form-data; boundary=%s", BOUNDARY);
    snprintf(auth, sizeof auth, "Bearer %s", stt_key);

    int http_code = 0;
    bool net_ok = https_post_raw(url, ct, "Authorization", auth,
                                 body, body_len, 25000,
                                 resp, STT_RESP_CAP,
                                 &http_code, err_msg, sizeof err_msg);
    free(body);

    if (!net_ok) {
        snprintf(out, out_len, "%s", err_msg[0] ? err_msg : "Ошибка Groq STT");
        free(resp);
        return false;
    }
    if (http_code != 200) {
        ESP_LOGW(TAG, "Groq STT HTTP %d: %.200s", http_code, resp);
        snprintf(out, out_len, "Groq STT HTTP %d", http_code);
        free(resp);
        return false;
    }

    cJSON *j = cJSON_Parse(resp);
    if (!j) {
        snprintf(out, out_len, "Ошибка JSON Groq STT");
        free(resp);
        return false;
    }
    const char *txt = cJSON_GetStringValue(cJSON_GetObjectItem(j, "text"));
    if (txt) trim_copy(txt, out, out_len);
    else out[0] = 0;

    cJSON_Delete(j);
    free(resp);
    return true;
}

static bool call_stt_deepgram(const uint8_t *wav, size_t wav_len,
                              const char *stt_key, const char *stt_url, const char *stt_model,
                              char *out, size_t out_len)
{
    const char *model = (stt_model[0] && strncmp(stt_model, "whisper", 7) != 0 && strncmp(stt_model, "gemini", 6) != 0)
                        ? stt_model : "nova-3";
    char url[256];
    if (stt_url[0]) {
        snprintf(url, sizeof url, "%s", stt_url);
    } else {
        snprintf(url, sizeof url,
                 "https://api.deepgram.com/v1/listen?model=%s&language=ru&smart_format=true",
                 model);
    }

    char *resp = heap_caps_calloc(1, STT_RESP_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp) {
        snprintf(out, out_len, "Нет памяти под STT");
        return false;
    }

    char auth[160], err_msg[96] = {0};
    snprintf(auth, sizeof auth, "Token %s", stt_key);

    int http_code = 0;
    bool net_ok = https_post_raw(url, "audio/wav", "Authorization", auth,
                                 wav, wav_len, 25000,
                                 resp, STT_RESP_CAP,
                                 &http_code, err_msg, sizeof err_msg);
    if (!net_ok) {
        snprintf(out, out_len, "%s", err_msg[0] ? err_msg : "Ошибка Deepgram STT");
        free(resp);
        return false;
    }
    if (http_code != 200) {
        ESP_LOGW(TAG, "Deepgram HTTP %d: %.200s", http_code, resp);
        snprintf(out, out_len, "Deepgram HTTP %d", http_code);
        free(resp);
        return false;
    }

    cJSON *j = cJSON_Parse(resp);
    if (!j) {
        ESP_LOGW(TAG, "Deepgram bad JSON: %.180s", resp);
        snprintf(out, out_len, "Ошибка JSON Deepgram");
        free(resp);
        return false;
    }

    cJSON *results  = cJSON_GetObjectItem(j, "results");
    cJSON *channels = results ? cJSON_GetObjectItem(results, "channels") : NULL;
    cJSON *ch0      = cJSON_IsArray(channels) ? cJSON_GetArrayItem(channels, 0) : NULL;
    cJSON *alts     = ch0 ? cJSON_GetObjectItem(ch0, "alternatives") : NULL;
    cJSON *a0       = cJSON_IsArray(alts) ? cJSON_GetArrayItem(alts, 0) : NULL;
    const char *txt = a0 ? cJSON_GetStringValue(cJSON_GetObjectItem(a0, "transcript")) : NULL;

    if (txt) trim_copy(txt, out, out_len);
    else out[0] = 0;

    cJSON_Delete(j);
    free(resp);
    return true;
}

static bool call_stt_auto(const uint8_t *wav, size_t wav_len, char *out, size_t out_len)
{
    if (!wav || wav_len <= WAV_HDR_SIZE || !out || !out_len) return false;
    out[0] = 0;

    if (!wait_for_wifi(out, out_len)) return false;

    char stt_key[128], stt_url[192], stt_model[64];
    copy_cfg_str(s_stt_key, stt_key, sizeof stt_key);
    copy_cfg_str(s_stt_url, stt_url, sizeof stt_url);
    copy_cfg_str(s_stt_model, stt_model, sizeof stt_model);

    if (!stt_key[0]) {
        snprintf(out, out_len, "Задайте STT ключ\nили нажмите «ТЕКСТ»");
        return false;
    }

    if (strncmp(stt_key, "gsk_", 4) == 0) {
        return call_stt_groq(wav, wav_len, stt_key, stt_url, stt_model, out, out_len);
    }
    return call_stt_deepgram(wav, wav_len, stt_key, stt_url, stt_model, out, out_len);
}

/* ---------- DeepSeek HTTPS: режим «Математика и Физика» (Chat / R1, только текст) ---------- */
static const char SYSTEM_PROMPT_MATH[] =
    "Ты помощник по математике и физике на умных часах. Отвечай по-русски предельно чётко и компактно, "
    "без markdown (**, ###) и без LaTeX (\\frac, $, \\).\n"
    "Используй обычные Unicode-символы: μ, π, α, β, γ, Δ, λ, ρ, ω, Ω, ², ³, √, ·, ±, ≈, ≤, ≥, ≠, ∞, ∫, ∑, →.\n"
    "Формат:\n"
    "- Если просят формулу/закон: сначала сама формула отдельной строкой, ниже кратко расшифровка величин и единицы СИ.\n"
    "- Если задача: кратко Дано (в СИ), 1-4 шага решения и финальная строка «Ответ: ...».\n"
    "Учитывай, что запрос может прийти после голосового распознавания (STT) — молча исправляй искажения терминов "
    "(«мю», «ню», «ро», «дельта», «синус альфа», «в квадрате»).";

static bool call_deepseek_https(const char *prompt, char *reply, size_t rlen)
{
    if (!prompt || !reply || !rlen) return false;
    reply[0] = 0;

    if (!wait_for_wifi(reply, rlen)) return false;

    char api_key[128];
    copy_cfg_str(s_api_key, api_key, sizeof api_key);
    if (!api_key[0]) {
        snprintf(reply, rlen, "Нет ключа DeepSeek.\nЗадайте: aikey sk-...");
        return false;
    }

    bool use_r1 = s_reasoner;
    int timeout_ms = use_r1 ? 65000 : 30000;

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        snprintf(reply, rlen, "Нет памяти");
        return false;
    }
    cJSON_AddStringToObject(root, "model", use_r1 ? DEEPSEEK_MODEL_R1 : DEEPSEEK_MODEL_CHAT);
    if (!use_r1) {
        cJSON_AddNumberToObject(root, "temperature", 0.1);
        cJSON_AddNumberToObject(root, "max_tokens", 350);
    } else {
        cJSON_AddNumberToObject(root, "max_tokens", 2500);
    }

    cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", SYSTEM_PROMPT_MATH);
    cJSON_AddItemToArray(msgs, sys);

    if (s_txt_mtx && xSemaphoreTake(s_txt_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        for (int i = 0; i < s_hist_n; i++) {
            cJSON *m = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "role", s_hist[i].role);
            cJSON_AddStringToObject(m, "content", s_hist[i].content);
            cJSON_AddItemToArray(msgs, m);
        }
        xSemaphoreGive(s_txt_mtx);
    }
    cJSON *u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content", prompt);
    cJSON_AddItemToArray(msgs, u);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        snprintf(reply, rlen, "Нет памяти");
        return false;
    }

    char *resp = heap_caps_calloc(1, AI_RESP_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp) {
        free(body);
        snprintf(reply, rlen, "Нет памяти под ответ");
        return false;
    }

    char auth[160], err_msg[96] = {0};
    snprintf(auth, sizeof auth, "Bearer %s", api_key);

    int http_code = 0;
    bool net_ok = https_post_raw(DEEPSEEK_URL, "application/json", "Authorization", auth,
                                 (const uint8_t *)body, strlen(body), timeout_ms,
                                 resp, AI_RESP_CAP,
                                 &http_code, err_msg, sizeof err_msg);
    free(body);

    bool ok = false;
    if (!net_ok) {
        snprintf(reply, rlen, "%s", err_msg[0] ? err_msg : "Ошибка сети DeepSeek");
    } else if (http_code != 200) {
        ESP_LOGW(TAG, "DeepSeek HTTP %d: %.200s", http_code, resp);
        snprintf(reply, rlen, "DeepSeek HTTP %d", http_code);
    } else {
        cJSON *j  = cJSON_Parse(resp);
        cJSON *ch = j ? cJSON_GetObjectItem(j, "choices") : NULL;
        cJSON *c0 = cJSON_IsArray(ch) ? cJSON_GetArrayItem(ch, 0) : NULL;
        cJSON *mg = c0 ? cJSON_GetObjectItem(c0, "message") : NULL;
        const char *txt = mg ? cJSON_GetStringValue(cJSON_GetObjectItem(mg, "content")) : NULL;
        if (txt && txt[0]) {
            sanitize_ai_reply(txt, reply, rlen);
            if (reply[0]) {
                hist_push("user", prompt);
                hist_push("assistant", reply);
                ok = true;
            } else {
                snprintf(reply, rlen, "Пустой ответ DeepSeek");
            }
        } else {
            ESP_LOGW(TAG, "DeepSeek raw: %.200s", resp);
            snprintf(reply, rlen, "Ошибка ответа DeepSeek");
        }
        cJSON_Delete(j);
    }

    free(resp);
    return ok;
}

static void handle_deepseek_query(const char *prompt, char *reply_buf, size_t reply_cap)
{
    s_err_wifi = false;
    bool ok = call_deepseek_https(prompt, reply_buf, reply_cap);
    set_status_text(reply_buf[0] ? reply_buf : (ok ? "Пустой ответ" : "Ошибка DeepSeek"));
    if (s_open) {
        s_state = ok ? AI_ST_READY : AI_ST_ERROR;
        if (!ok && !wifi_mgr_is_connected()) s_err_wifi = true;
    }
}

/* ---------- рабочий поток (стек 12 КБ в PSRAM, БЕЗ записей в NVS/Flash!) ---------- */
static void ai_worker_task(void *arg)
{
    (void)arg;
    uint8_t *wav_buf = heap_caps_malloc(WAV_HDR_SIZE + REC_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char    *reply   = heap_caps_malloc(AI_TEXT_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char     qtxt[256];
    int      wait_wifi_ticks = 0;
    int64_t  t_start = esp_timer_get_time();

    for (;;) {
        while (s_open) {
            int64_t now = esp_timer_get_time();

            if (deadline_passed()) {
                deadline_set(0);
                if (s_state == AI_ST_THINKING || s_state == AI_ST_LISTENING) {
                    s_state = AI_ST_READY;
                    set_status_text("Нет ответа от Android.\nНажмите «ТЕКСТ»");
                }
            }

            if (s_state == AI_ST_ERROR && s_err_wifi && wifi_mgr_is_connected()) {
                s_err_wifi = false;
                t_start = now;
                wait_wifi_ticks = 0;
                s_state = AI_ST_CONNECTING;
            }

            if (s_restart_req) {
                s_restart_req = false;
                t_start = now;
                wait_wifi_ticks = 0;
                s_err_wifi = false;
                if (s_state != AI_ST_LISTENING && s_state != AI_ST_THINKING) {
                    s_state = AI_ST_CONNECTING;
                }
            }

            if (s_state == AI_ST_CONNECTING) {
                char ssid[33] = {0}, pass[65] = {0};
                wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
                if (!ssid[0]) {
                    s_state = AI_ST_ERROR;
                    s_err_wifi = true;
                    set_status_text("Wi-Fi не настроен.\nНажмите Wi-Fi ниже");
                } else if (wifi_mgr_is_connected()) {
                    s_state = AI_ST_READY;
                    if (!s_api_key[0]) {
                        set_status_text("Нет ключа DeepSeek.\nЗадайте: aikey sk-...");
                    } else if (s_stt_key[0]) {
                        set_status_text("Готов (математика/физика).\nУдерживайте ГОВОРИТЬ\nили нажмите ТЕКСТ");
                    } else {
                        set_status_text("DeepSeek готов.\nНажмите ТЕКСТ или\nзадайте ключ STT");
                    }
                } else {
                    wait_wifi_ticks++;
                    const char *err = wifi_mgr_last_err();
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

            /* Локальная запись PCM с ES7210 в PSRAM WAV-буфер (до 10 с) */
            if (s_state == AI_ST_LISTENING && s_rec_local && s_stt_key[0]) {
                if (!wav_buf) {
                    s_rec_local = false;
                    s_state = AI_ST_ERROR;
                    set_status_text("Нет PSRAM под запись");
                    continue;
                }
                if (!audio_ctrl_mic_on()) {
                    s_rec_trigger = true;
                    s_state = AI_ST_THINKING;
                    continue;
                }
                uint32_t cur = s_rec_bytes;
                if (cur < REC_MAX_BYTES) {
                    size_t rem_smps = (REC_MAX_BYTES - cur) / sizeof(int16_t);
                    size_t want = rem_smps < REC_CHUNK_SMPS ? rem_smps : REC_CHUNK_SMPS;
                    int16_t *pcm_dst = (int16_t *)(wav_buf + WAV_HDR_SIZE + cur);
                    int got = audio_mic_read(pcm_dst, want);
                    if (got > 0) {
                        uint32_t next = cur + (uint32_t)got * (uint32_t)sizeof(int16_t);
                        if (next > REC_MAX_BYTES) next = REC_MAX_BYTES;
                        s_rec_bytes = next;
                        if (next >= REC_MAX_BYTES) {
                            s_rec_trigger = true;
                            s_state = AI_ST_THINKING;
                        }
                    } else {
                        vTaskDelay(pdMS_TO_TICKS(15));
                    }
                } else {
                    s_rec_trigger = true;
                    s_state = AI_ST_THINKING;
                }
                continue;
            }

            /* Обработка завершённой локальной записи -> обрезка тишины -> Deepgram/Groq STT -> DeepSeek */
            if (s_rec_trigger) {
                s_rec_trigger = false;
                s_rec_local = false;
                audio_mic_close();
                uint32_t rec_bytes = s_rec_bytes;
                s_rec_bytes = 0;

                if (!s_open) break;

                if (rec_bytes < REC_MIN_BYTES) {
                    s_state = AI_ST_READY;
                    set_status_text("Слишком коротко.\nУдерживайте и говорите");
                    continue;
                }
                if (!wav_buf || !reply) {
                    s_state = AI_ST_ERROR;
                    set_status_text("Нет памяти под обработку");
                    continue;
                }

                size_t trim_start = 0, trim_smps = rec_bytes / 2u;
                trim_pcm_silence((const int16_t *)(wav_buf + WAV_HDR_SIZE),
                                 rec_bytes / 2u, &trim_start, &trim_smps);
                uint32_t pcm_len = (uint32_t)(trim_smps * 2u);
                uint8_t *wav_ptr = wav_buf + trim_start * 2u;
                write_wav_header(wav_ptr, pcm_len);

                s_state = AI_ST_THINKING;
                set_status_text("Распознаю речь...");

                char transcript[256] = {0};
                bool stt_ok = call_stt_auto(wav_ptr, WAV_HDR_SIZE + pcm_len,
                                            transcript, sizeof transcript);
                if (!s_open) break;

                if (!stt_ok) {
                    set_status_text(transcript[0] ? transcript : "Ошибка распознавания");
                    s_state = AI_ST_ERROR;
                    if (!wifi_mgr_is_connected()) s_err_wifi = true;
                    continue;
                }
                if (!transcript[0]) {
                    set_status_text("Речь не распознана.\nПопробуйте ещё раз");
                    s_state = AI_ST_READY;
                    continue;
                }

                char status_buf[320];
                snprintf(status_buf, sizeof status_buf, "Вы: %s\n%s",
                         transcript, s_reasoner ? "Решаю задачу (R1)..." : "Думаю...");
                set_status_text(status_buf);

                handle_deepseek_query(transcript, reply, AI_TEXT_CAP);
                continue;
            }

            /* Текстовые запросы (экранная клавиатура, пресеты, BLE Android, консоль) */
            if (xQueueReceive(s_q_ask, qtxt, pdMS_TO_TICKS(20)) == pdTRUE) {
                deadline_set(0);
                if (!reply) {
                    s_state = AI_ST_ERROR;
                    set_status_text("Нет памяти");
                    continue;
                }
                s_state = AI_ST_THINKING;
                char status_buf[320];
                snprintf(status_buf, sizeof status_buf, "Вы: %s\n%s",
                         qtxt, s_reasoner ? "Решаю задачу (R1)..." : "Думаю...");
                set_status_text(status_buf);

                handle_deepseek_query(qtxt, reply, AI_TEXT_CAP);
            }
        }

        audio_mic_close();
        if (!s_open) break;

        s_state = AI_ST_CONNECTING;
        s_err_wifi = false;
        s_rec_trigger = false;
        s_rec_local = false;
        s_rec_bytes = 0;
        deadline_set(0);
    }

    free(reply);
    free(wav_buf);
    wifi_mgr_release();
    s_worker = NULL;
    vTaskDeleteWithCaps(NULL);
}

void ai_agent_open(void)
{
    txt_lock_init();
    if (!s_q_ask) ai_agent_init();
    if (!s_q_ask) {
        s_state = AI_ST_ERROR;
        set_status_text("Нет памяти под очередь AI");
        return;
    }
    deadline_set(0);
    if (s_worker) {
        s_open = true;
        audio_set_ai_mode(true);
        s_restart_req = true;
        if (s_state == AI_ST_OFF) s_state = AI_ST_CONNECTING;
        return;
    }
    char ssid[33] = {0}, pass[65] = {0};
    wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
    wifi_mgr_acquire(ssid[0] != 0);
    audio_set_ai_mode(true);
    s_open = true;
    s_rec_bytes = 0;
    s_rec_trigger = false;
    s_rec_local = false;
    s_err_wifi = false;
    s_state = AI_ST_CONNECTING;
    set_status_text(ssid[0] ? "Подключение..." : "Wi-Fi не настроен.\nНажмите Wi-Fi ниже");

    if (xTaskCreatePinnedToCoreWithCaps(ai_worker_task, "ai_worker", AI_WORKER_STACK,
                                        NULL, 5, &s_worker, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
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
    s_rec_trigger = false;
    s_rec_local = false;
    s_rec_bytes = 0;
    s_state = AI_ST_OFF;
    deadline_set(0);
    audio_set_ai_mode(false);
    audio_mic_close();
    for (int i = 0; i < 40 && s_worker; i++) vTaskDelay(pdMS_TO_TICKS(25));
}

void ai_agent_ptt(bool pressed)
{
    if (pressed) {
        if (!s_open || s_state == AI_ST_THINKING || s_state == AI_ST_LISTENING) return;
        if (!audio_ctrl_mic_on()) {
            s_state = AI_ST_READY;
            set_status_text("Микрофон выключен!\nВключите МИКР");
            return;
        }
        if (s_stt_key[0]) {
            s_rec_bytes = 0;
            s_rec_start_us = esp_timer_get_time();
            s_rec_trigger = false;
            s_rec_local = true;
            deadline_set(0);
            s_state = AI_ST_LISTENING;
            set_status_text("Слушаю...");
        } else if (ble_android_subscribed()) {
            s_rec_bytes = 0;
            s_rec_start_us = esp_timer_get_time();
            s_rec_trigger = false;
            s_rec_local = false;
            s_state = AI_ST_LISTENING;
            set_status_text("Слушаю (Android)...");
            ble_android_send_json("{\"c\":\"ai_listen_start\"}\n");
            deadline_set(LISTEN_TIMEOUT_MS);
        } else {
            s_state = AI_ST_READY;
            set_status_text("Задайте ключ STT\nили нажмите «ТЕКСТ»");
        }
    } else if (s_state == AI_ST_LISTENING) {
        if (s_rec_local) {
            s_rec_trigger = true;
            s_state = AI_ST_THINKING;
        } else {
            s_state = AI_ST_THINKING;
            set_status_text("Обработка речи...");
            deadline_set(LISTEN_TIMEOUT_MS);
            if (ble_android_connected()) {
                ble_android_send_json("{\"c\":\"ai_listen_stop\"}\n");
            }
        }
    }
}

void ai_agent_submit_text(const char *user_text)
{
    if (!user_text || !user_text[0]) return;
    if (!s_q_ask) ai_agent_init();
    deadline_set(0);
    char buf[256];
    if (strlen(user_text) >= sizeof buf) {
        set_status_text("Сократите вопрос до 255 байт");
        return;
    }
    strcpy(buf, user_text);
    if (!s_q_ask || xQueueSend(s_q_ask, buf, 0) != pdTRUE) {
        set_status_text("Очередь занята.\nПопробуйте ещё раз");
    }
}

int ai_agent_state(void)
{
    return s_state;
}

/* Совместимость: для UI используйте ai_agent_read_text() */
const char *ai_agent_text(void)
{
    return s_text;
}
