/* PocketWatch firmware for Waveshare ESP32-S3-Touch-AMOLED-1.75C. */
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "driver/spi_master.h"
#include "esp_lcd_co5300.h"
#include "esp_lcd_panel_ops.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "board.h"
#include "watch.h"
#include "weather.h"
#include "shell.h"
#include "theme.h"
#include "phone.h"
#include "profile.h"
#include "mic.h"
#include "voice.h"

static const char *TAG = "pocketwatch";

#define BOOT_GPIO GPIO_NUM_0
int tz_min = 300; /* UTC+5 по умолчанию до синхронизации с Android */

void tz_save(int minutes)
{
    tz_min = minutes;
    nvs_handle_t h;
    if (nvs_open("pocketwatch", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_i32(h, "tz", (int32_t)minutes) == ESP_OK) nvs_commit(h);
        nvs_close(h);
    }
}

void time_set_unix(int64_t unix_s)
{
    if (unix_s < 1735689600LL) return;
    struct timeval tv = {.tv_sec = (time_t)unix_s, .tv_usec = 0};
    settimeofday(&tv, NULL);
}

bool time_is_valid(void)
{
    return (int64_t)time(NULL) >= 1735689600LL;
}

static void tz_load(void)
{
    nvs_handle_t h;
    int32_t v = 300;
    if (nvs_open("pocketwatch", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_i32(h, "tz", &v) == ESP_OK) tz_min = (int)v;
        nvs_close(h);
    }
}

static int theme_saved = -1;
static void theme_load(void)
{
    nvs_handle_t h;
    int8_t v;
    if (nvs_open("pocketwatch", NVS_READONLY, &h) != ESP_OK) return;
    if (nvs_get_i8(h, "theme", &v) == ESP_OK && v >= 0 && v < TH_COUNT && !themes[v].hidden) {
        theme_select(v);
        theme_saved = v;
    }
    nvs_close(h);
}

static void privacy_save(int mode)
{
    nvs_handle_t h;
    if (nvs_open("pocketwatch", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_i8(h, "privacy", (int8_t)mode) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

static void privacy_load(void)
{
    nvs_handle_t h;
    int8_t v;
    if (nvs_open("pocketwatch", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_i8(h, "privacy", &v) == ESP_OK) phone_set_privacy(v);
        nvs_close(h);
    }
    phone_on_privacy(privacy_save);
}

static int bright = 80;
static volatile bool bright_changed;
int settings_brightness(void) { return bright; }
void settings_bright(int pct) { bright = pct < 10 ? 10 : pct > 100 ? 100 : pct; bright_changed = true; }

void settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open("pocketwatch", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i16(h, "power", (int16_t)watch_power_after());
    nvs_set_u8(h, "bright", (uint8_t)bright);
    nvs_set_i8(h, "privacy", (int8_t)phone_privacy());
    nvs_commit(h);
    nvs_close(h);
}

static void profile_save(void)
{
    nvs_handle_t h;
    if (nvs_open("pocketwatch", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, "profile", &profile, sizeof profile) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

static void settings_load(void)
{
    nvs_handle_t h;
    if (nvs_open("pocketwatch", NVS_READONLY, &h) == ESP_OK) {
        int16_t power;
        uint8_t b;
        size_t n = sizeof profile;
        if (nvs_get_i16(h, "power", &power) == ESP_OK) watch_power(power);
        if (nvs_get_u8(h, "bright", &b) == ESP_OK) bright = b < 10 ? 10 : b > 100 ? 100 : b;
        if (nvs_get_blob(h, "profile", &profile, &n) != ESP_OK || n != sizeof profile) n = 0;
        nvs_close(h);
    }
    profile_on_change(profile_save);
}

static void theme_keep(void)
{
    int v = theme_index();
    if (v == theme_saved) return;
    nvs_handle_t h;
    if (nvs_open("pocketwatch", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_i8(h, "theme", (int8_t)v) == ESP_OK) nvs_commit(h), theme_saved = v;
    nvs_close(h);
}

/* QMI8658 accelerometer + gyroscope */
#define QMI_WHO_AM_I 0x00
#define QMI_CTRL1 0x02
#define QMI_CTRL2 0x03
#define QMI_CTRL3 0x04
#define QMI_CTRL7 0x08
#define QMI_AX_L 0x35
#define QMI_LSB_PER_G 8192.0f
#define QMI_LSB_PER_DPS 64.0f
static const struct { int src; float sign; } AXIS[3] = {{1, -1}, {0, 1}, {2, 1}};

static i2c_master_dev_handle_t qmi;
static float stream_rows_per_ms, te_wait_ms, stream_mb_s;
static volatile int frames_sent;
static int64_t render_start;
static float render_ms, refr_ms, refr_worst;
static const char *refr_worst_on = "";
static volatile int panel_want = 100, panel_lit = 100;

void panel_request_shutdown(void)
{
    /* Гашение панели можно запросить из любой задачи, но реальные QSPI-команды
       отправит только panel_task, владеющий lcd_io/CO5300. */
    panel_want = 0;
    bright_changed = true;
}

static esp_err_t qmi_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(qmi, buf, 2, 50);
}

static void i2c_scan(i2c_master_bus_handle_t bus)
{
    for (uint8_t a = 0x08; a < 0x78; a++)
        if (i2c_master_probe(bus, a, 20) == ESP_OK) ESP_LOGI(TAG, "i2c device at 0x%02X", a);
}

static bool qmi_init(i2c_master_bus_handle_t bus)
{
    for (uint8_t addr = 0x6B; addr >= 0x6A; addr--) {
        if (i2c_master_probe(bus, addr, 20) != ESP_OK) continue;
        i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addr, .scl_speed_hz = 400000};
        ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &cfg, &qmi));
        uint8_t reg = QMI_WHO_AM_I, id = 0;
        i2c_master_transmit_receive(qmi, &reg, 1, &id, 1, 50);
        ESP_LOGI(TAG, "QMI8658 at 0x%02X, WHO_AM_I=0x%02X (expect 0x05)", addr, id);
        return qmi_write(QMI_CTRL1, 0x40) == ESP_OK && qmi_write(QMI_CTRL2, 0x16) == ESP_OK &&
               qmi_write(QMI_CTRL3, 0x56) == ESP_OK && qmi_write(QMI_CTRL7, 0x03) == ESP_OK;
    }
    ESP_LOGW(TAG, "QMI8658 not found at 0x6A/0x6B, running without motion");
    return false;
}

static bool qmi_read(float a[3], float g[3])
{
    uint8_t reg = QMI_AX_L, raw[12];
    if (i2c_master_transmit_receive(qmi, &reg, 1, raw, 12, 50) != ESP_OK) return false;
    float v[6];
    for (int i = 0; i < 6; i++) v[i] = (int16_t)(raw[2 * i] | raw[2 * i + 1] << 8) / (i < 3 ? QMI_LSB_PER_G : QMI_LSB_PER_DPS);
    for (int i = 0; i < 3; i++) a[i] = AXIS[i].sign * v[AXIS[i].src], g[i] = AXIS[i].sign * v[3 + AXIS[i].src];
    return true;
}

/* ---------- AXP2101 power manager (0x34): battery gauge and the PWR key ---------- */
#define AXP_STATUS1 0x00
#define AXP_STATUS2 0x01
#define AXP_GAUGE_CTRL 0x18
#define AXP_ADC_CTRL 0x30
#define AXP_IRQ_EN2 0x41
#define AXP_IRQ_STATUS2 0x49
#define AXP_BAT_PERCENT 0xA4
#define AXP_VBAT_H 0x34
static i2c_master_dev_handle_t pmu;

static int pmu_get(uint8_t reg)
{
    uint8_t v;
    return i2c_master_transmit_receive(pmu, &reg, 1, &v, 1, 50) == ESP_OK ? v : -1;
}

static void pmu_set(uint8_t reg, uint8_t v)
{
    uint8_t buf[2] = {reg, v};
    i2c_master_transmit(pmu, buf, 2, 50);
}

static bool pmu_init(i2c_master_bus_handle_t bus)
{
    i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x34, .scl_speed_hz = 400000};
    if (i2c_master_bus_add_device(bus, &cfg, &pmu) != ESP_OK) return false;
    int g = pmu_get(AXP_GAUGE_CTRL), adc = pmu_get(AXP_ADC_CTRL), irq = pmu_get(AXP_IRQ_EN2);
    if (g < 0) return false;
    pmu_set(AXP_GAUGE_CTRL, (uint8_t)(g | 0x08));
    pmu_set(AXP_ADC_CTRL, (uint8_t)(adc | 0x01));
    pmu_set(AXP_IRQ_EN2, (uint8_t)(irq | 0x08));
    pmu_set(AXP_IRQ_STATUS2, 0xFF);
    return true;
}

static struct { int mv, pct; bool charging, usb; } bat = {.pct = -1};

static void pmu_battery(void)
{
    int s1 = pmu_get(AXP_STATUS1), s2 = pmu_get(AXP_STATUS2), pct = pmu_get(AXP_BAT_PERCENT);
    int vh = pmu_get(AXP_VBAT_H), vl = pmu_get(AXP_VBAT_H + 1);
    if (s1 < 0) return;
    bool present = s1 & 0x08, charging = s2 >= 0 && ((s2 >> 5) & 0x03) == 0x01;
    bat.pct = present && pct >= 0 && pct <= 100 ? pct : -1, bat.charging = charging, bat.usb = s1 & 0x20;
    bat.mv = present && vh >= 0 && vl >= 0 ? (vh & 0x3F) << 8 | vl : 0;
    shell_battery(bat.pct, charging);
}

/* ---------- battery log in flash ("storage" partition) ---------- */
#define BATLOG_AT (64 * 1024)
#define BATLOG_SECTORS 4
#define BATLOG_SLOTS (BATLOG_SECTORS * 4096 / 16)
typedef struct { uint32_t seq, up_s; uint16_t mv; uint8_t pct, flags, lit, tag[3]; } batrow_t;
_Static_assert(sizeof(batrow_t) == 16, "a flash slot");
#define BATROW_OK(r) ((r).tag[0] == 'P' && (r).tag[1] == 'W' && (r).tag[2] == '1')
static const esp_partition_t *batlog;
static int batlog_next;
static uint32_t batlog_seq;

static void batlog_load(void)
{
    batlog = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "storage");
    if (!batlog) return;
    batrow_t r;
    for (int i = 0; i < BATLOG_SLOTS; i++)
        if (esp_partition_read(batlog, BATLOG_AT + i * 16, &r, 16) == ESP_OK && BATROW_OK(r) && r.seq >= batlog_seq)
            batlog_seq = r.seq + 1, batlog_next = (i + 1) % BATLOG_SLOTS;
}

static void batlog_put(int lit_pct)
{
    if (!batlog || bat.pct < 0) return;
    batrow_t r = {batlog_seq++, (uint32_t)(esp_timer_get_time() / 1000000), (uint16_t)bat.mv, (uint8_t)bat.pct,
                  (uint8_t)(bat.charging | bat.usb << 1 | power_mgr_is_eco() << 2), (uint8_t)lit_pct, {'P', 'W', '1'}};
    if (batlog_next % 256 == 0) esp_partition_erase_range(batlog, BATLOG_AT + batlog_next * 16, 4096);
    esp_partition_write(batlog, BATLOG_AT + batlog_next * 16, &r, 16);
    batlog_next = (batlog_next + 1) % BATLOG_SLOTS;
}

void batlog_dump(void (*out)(const char *))
{
    char b[64];
    batrow_t r;
    for (int k = 0; batlog && k < BATLOG_SLOTS; k++) {
        int i = (batlog_next + k) % BATLOG_SLOTS;
        if (esp_partition_read(batlog, BATLOG_AT + i * 16, &r, 16) != ESP_OK || !BATROW_OK(r)) continue;
        snprintf(b, sizeof b, "@B %lu %lu %u %u %u %u\n", (unsigned long)r.seq, (unsigned long)r.up_s, r.mv, r.pct, r.flags, r.lit);
        out(b);
        if (k % 32 == 31) vTaskDelay(1);
    }
    out("@B end\n");
}

void batlog_clear(void)
{
    if (batlog) esp_partition_erase_range(batlog, BATLOG_AT, BATLOG_SECTORS * 4096);
    batlog_next = 0;
}

static bool pmu_pwr_pressed(void)
{
    int st = pmu_get(AXP_IRQ_STATUS2);
    if (st < 0 || !(st & 0x08)) return false;
    pmu_set(AXP_IRQ_STATUS2, 0x08);
    return true;
}

/* Панель: lcd_io/lcd_panel трогает только panel_task (и display_start до его создания) */
static esp_lcd_panel_handle_t lcd_panel;

static void sensors_task(void *arg)
{
    (void)arg;
    bool imu = qmi_init(bsp_i2c_get_handle());
    bool power = pmu_init(bsp_i2c_get_handle());
    if (!power) ESP_LOGW(TAG, "AXP2101 not answering: no battery level, no PWR key");
    int64_t last_bat = 0, last_batlog = esp_timer_get_time(), last_tsync = 0;
    int lit = 0, ticks = 0;
    batlog_load();
    gpio_config_t io = {.pin_bit_mask = 1ULL << BOOT_GPIO, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&io);
    int64_t last = esp_timer_get_time(), last_log = last;
    int boot_prev = 1;
    float mic_peak = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(power_mgr_imu_period_ms()));
        int64_t now = esp_timer_get_time();
        float dt = (now - last) / 1e6f, a[3], g[3];
        last = now;
        int boot = gpio_get_level(BOOT_GPIO);
        bool have_a = imu && qmi_read(a, g), pwr = power && pmu_pwr_pressed();

        ui_lock();
        if (have_a) {
            shell_imu(a[0], a[1], a[2], dt);
            shell_gyro(g[0], g[1], g[2], dt);
            watch_motion(g[0], g[1], g[2], a[2]);
        }
        if (mic_db() > mic_peak) mic_peak = mic_db();
        shell_time((int64_t)time(NULL), tz_min);
        if (boot_prev && !boot) { power_mgr_boost(600); shell_button(PIP_BTN_BOOT); }
        if (!boot_prev && boot) shell_button_up(PIP_BTN_BOOT);
        if (pwr) { power_mgr_boost(600); shell_button(PIP_BTN_PWR); }
        if (power && now - last_bat > 2000000) last_bat = now, pmu_battery();
        theme_keep();
        panel_want = watch_display_level();
        int steps_now = watch_steps();
        const char *where = shell_where();
        bool fast_imu = !strcmp(where, "ball") || !strcmp(where, "maze") || !strcmp(where, "dice") ||
                        !strcmp(where, "coin") || !strcmp(where, "eight");
        power_mgr_set_imu_fast(fast_imu);
        ui_unlock();
        boot_prev = boot;

        power_mgr_update(panel_want, bat.pct, bat.mv, bat.charging, bat.usb);
        if (power_mgr_mode() == PM_CRITICAL) {
            /* QSPI/lcd_io принадлежат panel_task: сами панель не трогаем, только просим погасить
               и ждём, пока panel_task это сделает (его цикл просыпается не реже 50 мс). */
            panel_want = 0;
            vTaskDelay(pdMS_TO_TICKS(150));
            power_mgr_enter_deep_sleep();
        }

        if (ble_android_connected() && now - last_tsync > 600000000LL) {
            last_tsync = now;
            ble_request_phone_time();
        }

        lit += panel_want > 0;
        ticks++;
        if (now - last_batlog > 60000000) last_batlog = now, batlog_put(lit * 100 / ticks), lit = ticks = 0;

        if (now - last_log > 5000000) {
            last_log = now;
            ESP_LOGI(TAG, "screen=%s fps=%d render=%.1f ms refr=%.1f ms (worst=%.1f on %s) steps=%d",
                     shell_where(), frames_sent / 5, render_ms, refr_ms, refr_worst, refr_worst_on, steps_now);
            frames_sent = 0;
            refr_worst = 0;
            ESP_LOGI(TAG, "pm=%d eco=%d bat=%s (%d mV%s) psram=%u KB internal=%u KB wifi=%d ble=%d",
                     (int)power_mgr_mode(), power_mgr_is_eco(), shell_battery_text(), bat.mv, bat.usb ? " USB" : "",
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     wifi_mgr_is_connected(), ble_android_connected());
            ESP_LOGI(TAG, "panel: TE wait %.1f ms, stream %.0f rows/ms (%.1f MB/s)",
                     te_wait_ms, stream_rows_per_ms, stream_mb_s);
            if (mic_on()) ESP_LOGI(TAG, "mic: %.0f dB (peak %.0f dB)", mic_db(), mic_peak);
            mic_peak = 0;
        }
    }
}

/* ---------- ES8311 speaker + ES7210 mics (shared I2S, 16 kHz 16-bit mono) ---------- */
#define AUDIO_RATE 16000
#define MIC_GAIN_DB 24

esp_codec_dev_handle_t g_spk_dev = NULL;
esp_codec_dev_handle_t g_mic_dev = NULL;

static SemaphoreHandle_t s_mic_mtx = NULL;
static SemaphoreHandle_t s_spk_mtx = NULL;
static volatile bool s_ai_mode = false;
static bool s_mic_open = false;
static bool s_spk_open = false;
static const esp_codec_dev_sample_info_t s_audio_fs = {.sample_rate = AUDIO_RATE, .channel = 1, .bits_per_sample = 16};

static bool mic_ensure_open(void)
{
    if (!g_mic_dev) return false;
    if (!s_mic_open) {
        if (esp_codec_dev_open(g_mic_dev, (esp_codec_dev_sample_info_t *)&s_audio_fs) != ESP_CODEC_DEV_OK) return false;
        esp_codec_dev_set_in_gain(g_mic_dev, MIC_GAIN_DB);
        esp_codec_dev_set_in_mute(g_mic_dev, !audio_ctrl_mic_on());
        s_mic_open = true;
        ESP_LOGI(TAG, "microphone on");
    }
    return true;
}

static void mic_ensure_closed(void)
{
    if (g_mic_dev && s_mic_open) {
        esp_codec_dev_close(g_mic_dev);
        mic_stop();
        s_mic_open = false;
        ESP_LOGI(TAG, "microphone off");
    }
}

static bool spk_ensure_open(void)
{
    if (!g_spk_dev) return false;
    if (!s_spk_open) {
        if (esp_codec_dev_open(g_spk_dev, (esp_codec_dev_sample_info_t *)&s_audio_fs) != ESP_CODEC_DEV_OK) return false;
        esp_codec_dev_set_out_vol(g_spk_dev, audio_ctrl_vol());
        esp_codec_dev_set_out_mute(g_spk_dev, !audio_ctrl_spk_on());
        s_spk_open = true;
    }
    return true;
}

static void spk_ensure_closed(void)
{
    if (g_spk_dev && s_spk_open) {
        esp_codec_dev_close(g_spk_dev);
        s_spk_open = false;
    }
}

void audio_set_ai_mode(bool active)
{
    s_ai_mode = active;
}

int audio_mic_read(int16_t *pcm, size_t samples)
{
    if (!pcm || !samples || !g_mic_dev || !audio_ctrl_mic_on()) return -1;
    if (!s_mic_mtx || xSemaphoreTake(s_mic_mtx, pdMS_TO_TICKS(50)) != pdTRUE) return -1;
    int rc = -1;
    if (mic_ensure_open()) {
        if (esp_codec_dev_read(g_mic_dev, pcm, (int)(samples * sizeof(int16_t))) == ESP_CODEC_DEV_OK)
            rc = (int)samples;
    }
    xSemaphoreGive(s_mic_mtx);
    return rc;
}

int audio_spk_write(const int16_t *pcm, size_t bytes)
{
    if (!pcm || !bytes || !g_spk_dev || !audio_ctrl_spk_on()) return -1;
    if (!s_spk_mtx || xSemaphoreTake(s_spk_mtx, pdMS_TO_TICKS(100)) != pdTRUE) return -1;
    int rc = -1;
    if (spk_ensure_open()) {
        if (esp_codec_dev_write(g_spk_dev, (void *)pcm, (int)bytes) == ESP_CODEC_DEV_OK)
            rc = (int)bytes;
    }
    xSemaphoreGive(s_spk_mtx);
    return rc;
}

/* Потокобезопасное управление кодеком для audio_ctrl.c: I2C ES7210/ES8311
   трогается только под соответствующим мьютексом и только когда кодек открыт. */
void audio_hw_apply_mic(bool on)
{
    if (!g_mic_dev || !s_mic_mtx) return;
    if (xSemaphoreTake(s_mic_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (s_mic_open) esp_codec_dev_set_in_mute(g_mic_dev, !on);
        xSemaphoreGive(s_mic_mtx);
    }
}

void audio_hw_apply_spk(bool on, uint8_t vol)
{
    if (!g_spk_dev || !s_spk_mtx) return;
    if (xSemaphoreTake(s_spk_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (s_spk_open) {
            esp_codec_dev_set_out_mute(g_spk_dev, !on);
            if (on) esp_codec_dev_set_out_vol(g_spk_dev, vol);
        }
        xSemaphoreGive(s_spk_mtx);
    }
}

static void mic_task(void *arg)
{
    (void)arg;
    if (!g_mic_dev) {
        ESP_LOGW(TAG, "microphone init failed: no noise meter");
        vTaskDelete(NULL);
    }
    static int16_t buf[AUDIO_RATE / 50];
    for (;;) {
        ui_lock();
        bool in_noise = !strcmp(shell_where(), "noise");
        ui_unlock();
        bool want = (panel_want > 0) && audio_ctrl_mic_on() && (in_noise || s_ai_mode);
        if (!want) {
            if (xSemaphoreTake(s_mic_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
                mic_ensure_closed();
                xSemaphoreGive(s_mic_mtx);
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (s_ai_mode) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        bool ok = false;
        if (xSemaphoreTake(s_mic_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (mic_ensure_open()) ok = (esp_codec_dev_read(g_mic_dev, buf, sizeof buf) == ESP_CODEC_DEV_OK);
            xSemaphoreGive(s_mic_mtx);
        }
        if (ok) mic_feed(buf, AUDIO_RATE / 50, AUDIO_RATE);
        else vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void audio_task(void *arg)
{
    (void)arg;
    if (!g_spk_dev) {
        ESP_LOGW(TAG, "speaker init failed");
        vTaskDelete(NULL);
    }
    static int16_t buf[256];
    int idle_ticks = 0;
    for (;;) {
        if (!voice_busy() || !audio_ctrl_spk_on()) {
            if (s_spk_open && !s_ai_mode && !s_mic_open && (!panel_want || ++idle_ticks >= 20)) {
                if (xSemaphoreTake(s_spk_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
                    spk_ensure_closed();
                    xSemaphoreGive(s_spk_mtx);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        idle_ticks = 0;
        bool ok = false;
        if (xSemaphoreTake(s_spk_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (spk_ensure_open()) {
                voice_render(buf, 256);
                esp_codec_dev_write(g_spk_dev, buf, sizeof buf);
                ok = true;
            }
            xSemaphoreGive(s_spk_mtx);
        }
        if (!ok) vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ---------- Display: LVGL DIRECT mode into PSRAM, synced to TE on GPIO 13, 80 MHz QSPI ---------- */
#define LCD_TE_GPIO 13
#define LCD_QSPI_HZ (80 * 1000 * 1000)
#define LCD_W BSP_LCD_H_RES
#define LCD_H BSP_LCD_V_RES
#define LCD_CHUNK 8192
#define LCD_QUEUE 3
static esp_lcd_panel_io_handle_t lcd_io;
static esp_lcd_touch_handle_t lcd_touch;
static SemaphoreHandle_t te_sem, chunk_free, ui_mutex, stream_req, flushed;
static uint8_t *chunk_buf[2];
static lv_area_t box, dirty = {0, LCD_H, LCD_W - 1, -1};
static const uint16_t *frame;
static lv_display_t *disp_flushing;

void ui_lock(void) { xSemaphoreTakeRecursive(ui_mutex, portMAX_DELAY); }
void ui_unlock(void) { xSemaphoreGiveRecursive(ui_mutex); }

static void brightness(int percent)
{
    uint8_t v = (uint8_t)(percent * 255 / 100);
    esp_lcd_panel_io_tx_param(lcd_io, 0x02 << 24 | 0x51 << 8, &v, 1);
}

static void IRAM_ATTR te_isr(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(te_sem, &woken);
    if (woken) portYIELD_FROM_ISR();
}

static bool IRAM_ATTR chunk_sent(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *ev, void *ctx)
{
    (void)io; (void)ev; (void)ctx;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(chunk_free, &woken);
    return woken == pdTRUE;
}

static void flush_cb(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    if (a->y1 < dirty.y1) dirty.y1 = a->y1;
    if (a->y2 > dirty.y2) dirty.y2 = a->y2;
    if (!lv_display_flush_is_last(d)) { lv_display_flush_ready(d); return; }
    render_ms += ((esp_timer_get_time() - render_start) / 1000.0f - render_ms) * 0.1f;
    box = (lv_area_t){0, dirty.y1 & ~1, LCD_W - 1, dirty.y2 | 1};
    if (box.y2 >= LCD_H) box.y2 = LCD_H - 1;
    dirty = (lv_area_t){0, LCD_H, LCD_W - 1, -1};
    frame = (const uint16_t *)px, disp_flushing = d;
    xSemaphoreTake(flushed, 0);
    xSemaphoreGive(stream_req);
}

static void rows_out(int y1, int y2, const uint16_t *src)
{
    const int x1 = 6, x2 = LCD_W - 1 + 6;
    uint8_t ca[4] = {x1 >> 8, x1 & 0xFF, x2 >> 8, x2 & 0xFF}, ra[4] = {y1 >> 8, y1 & 0xFF, y2 >> 8, y2 & 0xFF};
    esp_lcd_panel_io_tx_param(lcd_io, 0x02 << 24 | 0x2A << 8, ca, 4);
    esp_lcd_panel_io_tx_param(lcd_io, 0x02 << 24 | 0x2B << 8, ra, 4);
    size_t total = (size_t)(y2 - y1 + 1) * LCD_W * 2, off = 0;
    for (int n = 0; off < total; n ^= 1) {
        size_t len = total - off < LCD_CHUNK ? total - off : LCD_CHUNK;
        if (xSemaphoreTake(chunk_free, pdMS_TO_TICKS(200)) != pdTRUE) break;
        memcpy(chunk_buf[n], (const uint8_t *)src + off, len);
        esp_lcd_panel_io_tx_color(lcd_io, 0x32 << 24 | (off ? 0x3C : 0x2C) << 8, chunk_buf[n], len);
        off += len;
    }
    for (int k = 0; k < 2; k++) xSemaphoreTake(chunk_free, pdMS_TO_TICKS(200));
    for (int k = 0; k < 2; k++) xSemaphoreGive(chunk_free);
}

static void panel_task(void *arg)
{
    (void)arg;
    int last_eff = -1;
    for (;;) {
        bool req = xSemaphoreTake(stream_req, pdMS_TO_TICKS(50)) == pdTRUE;
        int eff = power_mgr_effective_bright(bright, panel_want);
        if (panel_want != panel_lit || bright_changed || eff != last_eff) {
            bright_changed = false;
            int was = panel_lit;
            panel_lit = panel_want;
            last_eff = eff;
            if (!panel_lit) brightness(0), esp_lcd_panel_disp_on_off(lcd_panel, false);
            else {
                if (!was) esp_lcd_panel_disp_on_off(lcd_panel, true);
                brightness(eff);
            }
            ESP_LOGI(TAG, "screen %s (bright=%d%%)", !panel_lit ? "off" : panel_lit < 100 ? "dimmed" : "on", eff);
        }
        if (!req) continue;
        if (!panel_lit) {
            /* Панель погашена: нельзя слать rows_out() на выключенный CO5300 —
               QSPI-команды на тёмную панель дают сбой/артефакты. Кадр просто отпускаем. */
            lv_display_flush_ready(disp_flushing);
            xSemaphoreGive(flushed);
            continue;
        }
        int64_t t0 = esp_timer_get_time();
        xSemaphoreTake(te_sem, 0);
        xSemaphoreTake(te_sem, pdMS_TO_TICKS(25));
        int64_t t1 = esp_timer_get_time();
        lv_area_t r = box;
        frames_sent++;
        rows_out(r.y1, r.y2, frame + r.y1 * LCD_W);
        int64_t t2 = esp_timer_get_time();
        lv_display_flush_ready(disp_flushing);
        xSemaphoreGive(flushed);
        te_wait_ms += ((t1 - t0) / 1000.0f - te_wait_ms) * 0.1f;
        if (t2 > t1) stream_rows_per_ms += ((r.y2 - r.y1 + 1) * 1000.0f / (t2 - t1) - stream_rows_per_ms) * 0.1f;
        if (t2 > t1) stream_mb_s += ((float)LCD_W * (r.y2 - r.y1 + 1) * 2 / (t2 - t1) - stream_mb_s) * 0.1f;
    }
}

static void flush_wait(lv_display_t *d)
{
    (void)d;
    xSemaphoreTake(flushed, pdMS_TO_TICKS(500));
}

static void touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    if (!panel_lit) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    esp_lcd_touch_point_data_t p;
    uint8_t n = 0;
    esp_lcd_touch_read_data(lcd_touch);
    esp_lcd_touch_get_data(lcd_touch, &p, &n, 1);
    if (n) {
        data->point.x = p.x, data->point.y = p.y;
        watch_seen();
        power_mgr_boost(600);
    }
    data->state = n ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static uint32_t tick_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static void lvgl_task(void *arg)
{
    (void)arg;
    for (;;) {
        ui_lock();
        uint32_t wait = lv_timer_handler();
        ui_unlock();
        uint32_t cap = power_mgr_lvgl_cap_ms();
        if (!panel_lit) wait = cap;
        vTaskDelay(pdMS_TO_TICKS(wait < 1 ? 1 : wait > cap ? cap : wait));
    }
}

static lv_display_t *display_start(void)
{
    const co5300_lcd_init_cmd_t init[] = {
        {0xFE, (uint8_t[]){0x20}, 1, 0}, {0x19, (uint8_t[]){0x10}, 1, 0}, {0x1C, (uint8_t[]){0xA0}, 1, 0},
        {0xFE, (uint8_t[]){0x00}, 1, 0}, {0xC4, (uint8_t[]){0x80}, 1, 0}, {0x3A, (uint8_t[]){0x55}, 1, 0},
        {0x35, (uint8_t[]){0x00}, 1, 0},
        {0x53, (uint8_t[]){0x20}, 1, 0}, {0x51, (uint8_t[]){0xFF}, 1, 0}, {0x63, (uint8_t[]){0xFF}, 1, 0},
        {0x2A, (uint8_t[]){0x00, 0x06, 0x01, 0xD7}, 4, 0}, {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xD1}, 4, 600},
        {0x11, NULL, 0, 600}, {0x29, NULL, 0, 0},
    };
    const spi_bus_config_t bus = CO5300_PANEL_BUS_QSPI_CONFIG(BSP_LCD_PCLK, BSP_LCD_DATA0, BSP_LCD_DATA1, BSP_LCD_DATA2, BSP_LCD_DATA3,
                                                              LCD_CHUNK);
    ESP_ERROR_CHECK(spi_bus_initialize(BSP_LCD_SPI_NUM, &bus, SPI_DMA_CH_AUTO));
    esp_lcd_panel_io_spi_config_t io_cfg = CO5300_PANEL_IO_QSPI_CONFIG(BSP_LCD_CS, chunk_sent, NULL);
    io_cfg.pclk_hz = LCD_QSPI_HZ;
    io_cfg.trans_queue_depth = LCD_QUEUE;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_cfg, &lcd_io));
    co5300_vendor_config_t vendor = {.init_cmds = init, .init_cmds_size = sizeof init / sizeof init[0], .flags = {.use_qspi_interface = 1}};
    const esp_lcd_panel_dev_config_t pcfg = {.reset_gpio_num = BSP_LCD_RST, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
                                             .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL, .vendor_config = &vendor};
    ESP_ERROR_CHECK(esp_lcd_new_panel_co5300(lcd_io, &pcfg, &lcd_panel));
    esp_lcd_panel_set_gap(lcd_panel, 0x06, 0);
    esp_lcd_panel_reset(lcd_panel);
    esp_lcd_panel_init(lcd_panel);
    esp_lcd_panel_disp_on_off(lcd_panel, true);

    te_sem = xSemaphoreCreateBinary();
    chunk_free = xSemaphoreCreateCounting(2, 2);
    for (int k = 0; k < 2; k++) chunk_buf[k] = heap_caps_malloc(LCD_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    assert(chunk_buf[0] && chunk_buf[1]);
    stream_req = xSemaphoreCreateBinary();
    flushed = xSemaphoreCreateBinary();
    ui_mutex = xSemaphoreCreateRecursiveMutex();
    gpio_config_t te = {.pin_bit_mask = 1ULL << LCD_TE_GPIO, .mode = GPIO_MODE_INPUT, .intr_type = GPIO_INTR_POSEDGE};
    gpio_config(&te);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(LCD_TE_GPIO, te_isr, NULL);

    lv_init();
    lv_tick_set_cb(tick_ms);
    lv_display_t *disp = lv_display_create(LCD_W, LCD_H);
    size_t fb_size = LCD_W * LCD_H * 2;
    void *fb = heap_caps_aligned_alloc(64, fb_size, MALLOC_CAP_SPIRAM);
    assert(fb);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565_SWAPPED);
    lv_display_set_buffers(disp, fb, NULL, fb_size, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, flush_cb);
    lv_display_set_flush_wait_cb(disp, flush_wait);

    bsp_display_cfg_t tcfg = {.touch_flags = {.swap_xy = 0, .mirror_x = 1, .mirror_y = 1}};
    ESP_ERROR_CHECK(bsp_touch_new(&tcfg, &lcd_touch));
    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, touch_read);
    xTaskCreatePinnedToCore(panel_task, "panel", 4096, NULL, 7, NULL, 0);
    return disp;
}

static int64_t refr_start;
static void refr_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_RENDER_START) { render_start = esp_timer_get_time(); return; }
    if (lv_event_get_code(e) == LV_EVENT_REFR_START) refr_start = esp_timer_get_time();
    else {
        float ms = (esp_timer_get_time() - refr_start) / 1000.0f;
        refr_ms += (ms - refr_ms) * 0.1f;
        if (ms > refr_worst) refr_worst = ms, refr_worst_on = shell_where();
    }
}

/* Отложенный одноразовый запрос погоды: на 0-й секунде пики тока/памяти от Wi-Fi +
   экран + NimBLE недопустимы, поэтому уходим на 6 секунд вперёд. */
static void weather_boot_cb(void *arg)
{
    (void)arg;
    weather_net_fetch_async();
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    power_mgr_init();
    wifi_mgr_init();
    weather_net_init();
    ai_agent_init();

    lv_display_t *disp = display_start();
    /* Яркость применяет только panel_task (владелец lcd_io): просим обновить её там,
       не дёргая QSPI-команды панели прямо из app_main. */
    bright_changed = true;
    power_mgr_keep_pins();
    i2c_scan(bsp_i2c_get_handle());

    ui_lock();
    lv_rand_set_seed(esp_random());
    theme_select(TH_APPLE);
    theme_load();
    privacy_load();
    settings_load();
    tz_load();
    lv_display_add_event_cb(disp, refr_cb, LV_EVENT_REFR_START, NULL);
    lv_display_add_event_cb(disp, refr_cb, LV_EVENT_REFR_READY, NULL);
    lv_display_add_event_cb(disp, refr_cb, LV_EVENT_RENDER_START, NULL);
    shell_create();
    watch_wake();
    shell_time((int64_t)time(NULL), tz_min);
    ui_unlock();

    s_spk_mtx = xSemaphoreCreateMutex();
    s_mic_mtx = xSemaphoreCreateMutex();
    g_spk_dev = bsp_audio_codec_speaker_init();
    g_mic_dev = bsp_audio_codec_microphone_init();
    audio_ctrl_init();
    voice_init(AUDIO_RATE);

    /* LVGL на ядре 1, чтобы Wi-Fi/BLE на ядре 0 не тормозили интерфейс */
    xTaskCreatePinnedToCore(lvgl_task, "lvgl", 8192, NULL, 6, NULL, 1);
    xTaskCreate(sensors_task, "sensors", 4096, NULL, 5, NULL);
    xTaskCreate(audio_task, "audio", 4096, NULL, 6, NULL);
    xTaskCreate(mic_task, "mic", 3072, NULL, 4, NULL);
    ble_start();
    debug_start();

    char ssid[33] = {0}, pass[65] = {0};
    wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
    if (ssid[0]) {
        /* Одноразовый таймер на 6 с: экран, AXP2101 и NimBLE успевают стабилизироваться,
           и только потом поднимаем Wi-Fi + запрос погоды (затем радио гаснет). */
        const esp_timer_create_args_t targs = {.callback = weather_boot_cb, .name = "weather_boot"};
        esp_timer_handle_t t = NULL;
        if (esp_timer_create(&targs, &t) == ESP_OK) {
            if (esp_timer_start_once(t, 6000000LL) != ESP_OK) esp_timer_delete(t);
        }
    }
}
