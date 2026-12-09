#include "board.h"
#include "mic.h"
#include "voice.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_codec_dev.h"

static const char *TAG = "audio_ctrl";
static volatile bool s_mic_on = true;
static volatile bool s_spk_on = true;
static volatile uint8_t s_vol = 75;

extern esp_codec_dev_handle_t g_spk_dev;
extern esp_codec_dev_handle_t g_mic_dev;

static void save_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open("pw_audio", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "mic", s_mic_on ? 1 : 0);
        nvs_set_u8(h, "spk", s_spk_on ? 1 : 0);
        nvs_set_u8(h, "vol", s_vol);
        nvs_commit(h);
        nvs_close(h);
    }
}

void audio_ctrl_init(void)
{
    nvs_handle_t h;
    if (nvs_open("pw_audio", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nvs_get_u8(h, "mic", &v) == ESP_OK) s_mic_on = (v != 0);
        if (nvs_get_u8(h, "spk", &v) == ESP_OK) s_spk_on = (v != 0);
        if (nvs_get_u8(h, "vol", &v) == ESP_OK) s_vol = v <= 100 ? v : 75;
        nvs_close(h);
    }
    audio_ctrl_set_mic(s_mic_on);
    audio_ctrl_set_spk(s_spk_on);
    audio_ctrl_set_vol(s_vol);
}

void audio_ctrl_set_mic(bool on)
{
    s_mic_on = on;
    audio_hw_apply_mic(on); /* I2C ES7210 — только под мьютексом и при открытом кодеке */
    if (!on) mic_stop();
    save_nvs();
    ESP_LOGI(TAG, "MIC -> %s", on ? "ON" : "MUTED");
}

void audio_ctrl_set_spk(bool on)
{
    s_spk_on = on;
    audio_hw_apply_spk(on, s_vol); /* I2C ES8311 — только под мьютексом и при открытом кодеке */
    voice_set_volume(on ? (s_vol / 100.0f) : 0.0f);
    save_nvs();
    ESP_LOGI(TAG, "SPK -> %s", on ? "ON" : "MUTED");
}

void audio_ctrl_set_vol(uint8_t pct)
{
    if (pct > 100) pct = 100;
    s_vol = pct;
    audio_hw_apply_spk(s_spk_on, s_vol); /* громкость ES8311 — тоже под мьютексом */
    if (s_spk_on) voice_set_volume(pct / 100.0f);
    save_nvs();
}

bool    audio_ctrl_mic_on(void) { return s_mic_on; }
bool    audio_ctrl_spk_on(void) { return s_spk_on; }
uint8_t audio_ctrl_vol(void)    { return s_vol; }
