#include "board.h"
#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "power_mgr";

#define BOOT_GPIO       GPIO_NUM_0
#define ECO_AUTO_PCT    15
#define CRIT_BAT_PCT    5
#define ECO_MAX_BRIGHT  55

static esp_pm_lock_handle_t s_lock_cpu = NULL;
static esp_pm_lock_handle_t s_lock_awake = NULL;
static SemaphoreHandle_t    s_pm_mtx = NULL;

static bool      s_cpu_held = false;
static bool      s_awake_held = false;
static bool      s_eco_user = false;
static bool      s_eco_auto = false;
static bool      s_imu_fast = false;
static bool      s_ble_quiet_state = false;
static bool      s_ble_lp_state = false;
static int64_t   s_boost_until_us = 0;
static pm_mode_t s_mode = PM_ACTIVE;

static void sync_locks_locked(bool lit)
{
    bool boosting = (esp_timer_get_time() < s_boost_until_us);
    bool want_awake = lit;
    /* 240 MHz форсируем только при касании/анимации или в активных играх с IMU.
       В остальное время экранного простоя DFS сам опускает CPU к 80 МГц, снижая нагрев. */
    bool want_cpu = lit && (boosting || s_imu_fast);

    if (want_cpu != s_cpu_held && s_lock_cpu) {
        if (want_cpu) esp_pm_lock_acquire(s_lock_cpu);
        else esp_pm_lock_release(s_lock_cpu);
        s_cpu_held = want_cpu;
    }
    if (want_awake != s_awake_held && s_lock_awake) {
        if (want_awake) esp_pm_lock_acquire(s_lock_awake);
        else esp_pm_lock_release(s_lock_awake);
        s_awake_held = want_awake;
        ESP_LOGI(TAG, "PM mode -> %d (awake=%d)", (int)s_mode, want_awake);
    }
}

void power_mgr_init(void)
{
    s_pm_mtx = xSemaphoreCreateMutex();
    esp_pm_config_t pm = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 80,
        .light_sleep_enable = true,
    };
    esp_err_t e = esp_pm_configure(&pm);
    if (e != ESP_OK) ESP_LOGW(TAG, "esp_pm_configure: %s", esp_err_to_name(e));

    esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "pw_cpu", &s_lock_cpu);
    esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "pw_awake", &s_lock_awake);
    s_boost_until_us = esp_timer_get_time() + 1500000LL;
    sync_locks_locked(true);

    nvs_handle_t h;
    if (nvs_open("pw_pm", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "eco", &v) == ESP_OK) s_eco_user = (v != 0);
        nvs_close(h);
    }
}

void power_mgr_keep_pins(void)
{
    const gpio_num_t keep[] = {
        BSP_LCD_RST, BSP_LCD_TOUCH_RST, BSP_LCD_CS,
        BSP_POWER_AMP_IO, BSP_I2C_SCL, BSP_I2C_SDA, BOOT_GPIO
    };
    for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
        gpio_sleep_sel_dis(keep[i]);
    }
}

void power_mgr_boost(uint32_t ms)
{
    int64_t until = esp_timer_get_time() + (int64_t)ms * 1000LL;
    if (!s_pm_mtx) { s_boost_until_us = until; return; }
    if (xSemaphoreTake(s_pm_mtx, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (until > s_boost_until_us) s_boost_until_us = until;
        if (s_mode != PM_SLEEP && s_mode != PM_CRITICAL) sync_locks_locked(true);
        xSemaphoreGive(s_pm_mtx);
    }
}

void power_mgr_set_imu_fast(bool fast) { s_imu_fast = fast; }

void power_mgr_set_eco(bool on)
{
    s_eco_user = on;
    nvs_handle_t h;
    if (nvs_open("pw_pm", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "eco", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "ECO user -> %s", on ? "ON" : "OFF");
}

bool      power_mgr_is_eco(void) { return s_eco_user || s_eco_auto; }
pm_mode_t power_mgr_mode(void)   { return s_mode; }

int power_mgr_effective_bright(int user_pct, int display_level)
{
    if (display_level <= 0) return 0;
    int cap = power_mgr_is_eco() ? ECO_MAX_BRIGHT : user_pct;
    int eff = cap * display_level / 100;
    return eff < 8 ? 8 : eff;
}

uint32_t power_mgr_imu_period_ms(void)
{
    if (s_mode == PM_SLEEP) return 200;
    if (s_imu_fast) return 20;
    if (power_mgr_is_eco()) return 80;
    return 50;
}

uint32_t power_mgr_lvgl_cap_ms(void)
{
    if (s_mode == PM_SLEEP) return 100;
    if (power_mgr_is_eco() || s_mode == PM_DIMMED) return 33;
    if (esp_timer_get_time() < s_boost_until_us || s_imu_fast) return 10;
    return 25;
}

void power_mgr_enter_deep_sleep(void)
{
    ESP_LOGW(TAG, "Critical battery -> Deep Sleep (wake on BOOT GPIO 0)");
    settings_save();
    wifi_mgr_force_sleep();
    ble_quiet(true);
    esp_sleep_enable_ext0_wakeup(BOOT_GPIO, 0);
    esp_deep_sleep_start();
}

void power_mgr_update(int display_level, int bat_pct, bool charging, bool usb)
{
    if (charging || usb) s_eco_auto = false;
    else if (bat_pct >= 0) {
        if (bat_pct <= ECO_AUTO_PCT) s_eco_auto = true;
        else if (bat_pct >= ECO_AUTO_PCT + 5) s_eco_auto = false;
    }

    if (bat_pct >= 0 && bat_pct <= CRIT_BAT_PCT && !charging && !usb) {
        s_mode = PM_CRITICAL;
        return;
    }

    bool lit = (display_level > 0);
    if (!lit) s_mode = PM_SLEEP;
    else if (display_level < 100) s_mode = PM_DIMMED;
    else s_mode = power_mgr_is_eco() ? PM_ECO : PM_ACTIVE;

    if (s_pm_mtx && xSemaphoreTake(s_pm_mtx, pdMS_TO_TICKS(10)) == pdTRUE) {
        sync_locks_locked(lit);
        xSemaphoreGive(s_pm_mtx);
    }

    if (!lit) wifi_mgr_force_sleep();

    bool want_quiet = (power_mgr_is_eco() && !lit);
    if (want_quiet != s_ble_quiet_state) { s_ble_quiet_state = want_quiet; ble_quiet(want_quiet); }

    bool want_lp = (!lit && !want_quiet);
    if (want_lp != s_ble_lp_state) { s_ble_lp_state = want_lp; ble_set_low_power(want_lp); }
}
