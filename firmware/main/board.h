#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void ui_lock(void);
void ui_unlock(void);
extern int tz_min; /* смещение времени Android в минутах от UTC; сохраняется в NVS */

/* Android-only BLE */
void ble_start(void);
void ble_quiet(bool quiet);
void ble_set_low_power(bool low_power);
bool ble_android_connected(void);
bool ble_android_subscribed(void); /* Android подписан на TX (принимает notify) */
void ble_android_send_json(const char *json);
void ble_request_phone_time(void);
bool ble_debug_on(void);
void ble_debug_send(const char *s, int n);

/* Лог батареи, настройки и консоль */
void batlog_dump(void (*out)(const char *));
bool batlog_clear(void);
void debug_start(void);
void debug_line(char *line);
void settings_save(void);
void settings_bright(int pct);
int  settings_brightness(void);
void tz_save(int minutes);
void time_set_unix(int64_t unix_s);
bool time_is_valid(void);

/* Энергосбережение (5 режимов + динамический 240 МГц boost только под нагрузку) */
typedef enum { PM_ACTIVE = 0, PM_DIMMED, PM_SLEEP, PM_ECO, PM_CRITICAL } pm_mode_t;
void      power_mgr_init(void);
void      power_mgr_keep_pins(void);
void      power_mgr_update(int display_level, int bat_pct, int bat_mv, bool charging, bool usb);
void      power_mgr_boost(uint32_t ms);
void      power_mgr_set_imu_fast(bool fast);
void      power_mgr_set_eco(bool on);
bool      power_mgr_is_eco(void);
bool      power_mgr_user_eco(void);
pm_mode_t power_mgr_mode(void);
int       power_mgr_effective_bright(int user_pct, int display_level);
uint32_t  power_mgr_imu_period_ms(void);
uint32_t  power_mgr_lvgl_cap_ms(void);
void      power_mgr_enter_deep_sleep(void);
void      panel_request_shutdown(void); /* потокобезопасно погасить CO5300 через panel_task */

/* On-demand Wi-Fi + SNTP + сканер сетей для вкладки Wi-Fi */
typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t authmode;
} wifi_scan_ap_t;

void wifi_mgr_init(void);
void wifi_mgr_acquire(bool need_sta_connect);
void wifi_mgr_release(void);
void wifi_mgr_force_sleep(void);
bool wifi_mgr_is_connected(void);
bool wifi_mgr_is_started(void);
void wifi_mgr_set_creds(const char *ssid, const char *pass);
void wifi_mgr_get_creds(char *ssid, size_t s_len, char *pass, size_t p_len);
void wifi_mgr_user_connect(const char *ssid, const char *pass);
void wifi_mgr_user_disconnect(void);
bool wifi_mgr_user_wants_on(void);
bool wifi_mgr_scan_async(void);
bool wifi_mgr_scan_busy(void);
uint32_t wifi_mgr_scan_seq(void);
int  wifi_mgr_scan_results(wifi_scan_ap_t *out, int max_n);
void wifi_mgr_get_ip(char *buf, size_t n);
const char *wifi_mgr_last_err(void);
void wifi_mgr_set_high_perf(bool on);

/* Потокобезопасное применение настроек кодека: I2C только под мьютексом и только когда
   esp_codec_dev_open() уже выполнен (устраняет гонку I2C между задачами audio/mic/AI). */
void    audio_hw_apply_mic(bool on);
void    audio_hw_apply_spk(bool on, uint8_t vol);

/* Глобальное вкл/выкл микрофона (ES7210) и звука (ES8311) */
void    audio_ctrl_init(void);
void    audio_ctrl_set_mic(bool on);
void    audio_ctrl_set_spk(bool on);
void    audio_ctrl_set_vol(uint8_t pct);
bool    audio_ctrl_mic_on(void);
bool    audio_ctrl_spk_on(void);
uint8_t audio_ctrl_vol(void);

/* Прямой PCM-доступ для голосового ввода AI-ассистента (без TTS/озвучки) */
void audio_set_ai_mode(bool active);
int  audio_mic_read(int16_t *pcm, size_t samples);
void audio_mic_close(void);

/* Погода (Open-Meteo HTTPS/HTTP + Android BLE) */
void weather_net_init(void);
bool weather_net_set_loc(double lat, double lon, const char *city);
void weather_net_get_loc(double *lat, double *lon, char *city, size_t c_len);
void weather_net_fetch_async(void);
bool weather_net_busy(void);
const char *weather_net_err(void);

/* DeepSeek AI (Chat/R1) + Deepgram Nova-3 / Groq STT (только текст на экране, без TTS) */
void        ai_agent_init(void);
void        ai_agent_open(void);
void        ai_agent_close(void);
void        ai_agent_ptt(bool pressed);
void        ai_agent_submit_text(const char *user_text);
bool        ai_agent_set_key(const char *api_key);
bool        ai_agent_set_stt_key(const char *api_key);
bool        ai_agent_set_stt_url(const char *url);
bool        ai_agent_set_stt_model(const char *model);
void        ai_agent_set_reasoner(bool on);
bool        ai_agent_is_reasoner(void);
void        ai_agent_clear_history(void);
bool        ai_agent_has_key(void);
bool        ai_agent_has_stt_key(void);
void        ai_agent_get_stt_url(char *buf, size_t n);
void        ai_agent_get_stt_model(char *buf, size_t n);
uint32_t    ai_agent_rec_ms(void);
int         ai_agent_state(void);
const char *ai_agent_text(void);                    /* оставлено для совместимости */
/* Каждый получатель начинает с revision = 0 и хранит свой последний снимок. */
bool        ai_agent_read_text(char *dst, size_t n, uint32_t *revision);
