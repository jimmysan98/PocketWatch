/* USB Serial JTAG + BLE debug console for PocketWatch. */
#include "board.h"
#include "command_line.h"
#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "shell.h"
#include "theme.h"
#include "watch.h"
#include "weather.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static QueueHandle_t ble_lines;

static void put(const char *s)
{
    if (usb_serial_jtag_is_connected()) fputs(s, stdout), fflush(stdout);
    if (ble_debug_on()) ble_debug_send(s, (int)strlen(s));
}

void debug_line(char *line)
{
    if (ble_lines) xQueueSend(ble_lines, line, 0);
}

static void json_str(char *b, size_t n, const char *s)
{
    size_t k = 0;
    if (k + 1 < n) b[k++] = '"';
    for (; *s && k + 3 < n; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { b[k++] = '\\'; b[k++] = (char)ch; }
        else if (ch == '\n') { b[k++] = '\\'; b[k++] = 'n'; }
        else if (ch == '\r') { b[k++] = '\\'; b[k++] = 'r'; }
        else if (ch == '\t') { b[k++] = '\\'; b[k++] = 't'; }
        else if (ch >= 0x20) b[k++] = (char)ch;
    }
    if (k + 1 < n) b[k++] = '"';
    b[k] = 0;
}

static void status(void)
{
    bool ch = false;
    int bat = shell_battery_level(&ch);
    static char b[512];
    snprintf(b, sizeof b,
             "@S {\"scr\":\"%s\",\"t\":%lld,\"tz\":%d,\"ts_ok\":%d,\"bat\":%d,\"ch\":%d,"
             "\"pm\":%d,\"eco\":%d,\"mic\":%d,\"spk\":%d,\"vol\":%u,"
             "\"wifi\":%d,\"and\":%d,\"ai\":%d,\"ram\":%u,\"psram\":%u}\n",
             shell_where(), (long long)time(NULL), tz_min, time_is_valid() ? 1 : 0, bat, ch ? 1 : 0,
             (int)power_mgr_mode(), power_mgr_is_eco() ? 1 : 0,
             audio_ctrl_mic_on() ? 1 : 0, audio_ctrl_spk_on() ? 1 : 0, (unsigned)audio_ctrl_vol(),
             wifi_mgr_is_connected() ? 1 : 0, ble_android_connected() ? 1 : 0, ai_agent_state(),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    put(b);
}

static void config(void)
{
    static char b[1280], t[384];
    char ssid[33] = {0}, city[32] = {0}, stt_url[192] = {0}, stt_model[64] = {0};
    double lat = 0, lon = 0;
    wifi_mgr_get_creds(ssid, sizeof ssid, NULL, 0);
    weather_net_get_loc(&lat, &lon, city, sizeof city);
    ai_agent_get_stt_url(stt_url, sizeof stt_url);
    ai_agent_get_stt_model(stt_model, sizeof stt_model);
    int n = snprintf(b, sizeof b,
                     "@C {\"ver\":\"%s\",\"power\":%d,\"bright\":%d,\"eco\":%d,\"theme\":%d,\"tz\":%d,"
                     "\"mic\":%d,\"spk\":%d,\"vol\":%u,\"lat\":%.4f,\"lon\":%.4f,"
                     "\"has_key\":%d,\"has_stt\":%d,\"reasoner\":%d",
                     esp_app_get_description()->version, watch_power_after(), settings_brightness(),
                     watch_eco_on() ? 1 : 0, theme_index(), tz_min,
                     audio_ctrl_mic_on() ? 1 : 0, audio_ctrl_spk_on() ? 1 : 0, (unsigned)audio_ctrl_vol(),
                     lat, lon,
                     ai_agent_has_key() ? 1 : 0, ai_agent_has_stt_key() ? 1 : 0,
                     ai_agent_is_reasoner() ? 1 : 0);
    json_str(t, sizeof t, ssid),      n += snprintf(b + n, sizeof b - n, ",\"ssid\":%s", t);
    json_str(t, sizeof t, city),      n += snprintf(b + n, sizeof b - n, ",\"city\":%s", t);
    json_str(t, sizeof t, stt_url),   n += snprintf(b + n, sizeof b - n, ",\"stt_url\":%s", t);
    json_str(t, sizeof t, stt_model), n += snprintf(b + n, sizeof b - n, ",\"stt_model\":%s", t);
    snprintf(b + n, sizeof b - n, "}\n");
    put(b);
}

static void ai_report_if_changed(void)
{
    static int prev_st = -1;
    static uint32_t revision;
    static char txt[1536];
    bool changed = ai_agent_read_text(txt, sizeof txt, &revision);
    int st = ai_agent_state();
    if (!changed && st == prev_st) return;
    prev_st = st;
    static char b[2 * sizeof txt + 48];
    int n = snprintf(b, sizeof b, "@A {\"state\":%d,\"text\":", st);
    json_str(b + n, sizeof b - n - 2, txt);
    strcat(b + n, "}\n");
    put(b);
}

static void command(char *line)
{
    size_t ln = strlen(line);
    /* Spaces at the end of a Wi-Fi password are significant. */
    if (strncmp(line, "wifi ", 5) != 0) {
        while (ln > 0 && (line[ln - 1] == '\r' || line[ln - 1] == ' ' || line[ln - 1] == '\t')) line[--ln] = 0;
    }
    if (!ln) return;

    if (!strncmp(line, "aiask ", 6)) {
        const char *txt = line + 6;
        if (*txt) {
            ui_lock();
            watch_wake();
            if (strcmp(shell_where(), "ai") != 0) shell_open("ai");
            ui_unlock();
            ai_agent_submit_text(txt);
        }
        return;
    }

    if (!strncmp(line, "wifi ", 5)) {
        char *s = line + 5;
        if (!strcmp(s, "off")) { wifi_mgr_user_disconnect(); put("@OK wifi off\n"); return; }
        char *sep = strchr(s, '|');
        if (!sep) sep = strchr(s, ' ');
        if (sep) *sep++ = 0;
        const char *pass = sep ? sep : "";
        if (!*s || strlen(s) > 32 || strlen(pass) > 64) { put("@ERR wifi\n"); return; }
        wifi_mgr_user_connect(s, pass);
        put("@OK wifi\n");
        return;
    }

    char *arg[20];
    int n = 0;
    for (char *t = strtok(line, " \t\r"); t && n < 20; t = strtok(NULL, " \t\r")) arg[n++] = t;
    if (!n) return;
    const char *c = arg[0];
    float a1 = n > 1 ? strtof(arg[1], NULL) : 0;

    if (!strcmp(c, "config")) { config(); return; }
    if (!strcmp(c, "pm")) { esp_pm_dump_locks(stdout); return; }
    if (!strcmp(c, "bat")) {
        if (n > 1 && !strcmp(arg[1], "clear")) put(batlog_clear() ? "@B end\n" : "@B error\n");
        else batlog_dump(put);
        return;
    }
    if (!strcmp(c, "time") && n >= 2) {
        int64_t ts = strtoll(arg[1], NULL, 10);
        if (n >= 3) tz_save(atoi(arg[2]));
        time_set_unix(ts);
        ui_lock(); shell_time((int64_t)time(NULL), tz_min); ui_unlock();
        put("@OK time\n");
        return;
    }
    if (!strcmp(c, "tz") && n >= 2) {
        tz_save(atoi(arg[1]));
        ui_lock(); shell_time((int64_t)time(NULL), tz_min); ui_unlock();
        put("@OK tz\n");
        return;
    }
    bool (*save)(const char *) = NULL;
    if (!strcmp(c, "aikey")) save = ai_agent_set_key;
    else if (!strcmp(c, "sttkey")) save = ai_agent_set_stt_key;
    else if (!strcmp(c, "stturl")) save = ai_agent_set_stt_url;
    else if (!strcmp(c, "sttmodel")) save = ai_agent_set_stt_model;
    if (save) {
        bool optional = save == ai_agent_set_stt_key || save == ai_agent_set_stt_url;
        bool ok = (n == 2 || (n == 1 && optional)) && save(n == 2 ? arg[1] : "");
        char ack[24];
        snprintf(ack, sizeof ack, "@%s %s\n", ok ? "OK" : "ERR", c);
        put(ack);
        if (ok) config();
        return;
    }
    if (!strcmp(c, "aimode") && n > 1) {
        bool r1 = (!strcmp(arg[1], "reasoner") || !strcmp(arg[1], "r1") || !strcmp(arg[1], "1"));
        ai_agent_set_reasoner(r1);
        put("@OK aimode\n");
        config();
        return;
    }
    if (!strcmp(c, "aiclear")) { ai_agent_clear_history(); put("@OK aiclear\n"); return; }
    if (!strcmp(c, "loc") && n >= 4) {
        char city[32] = "";
        for (int i = 3; i < n; i++) {
            if (strlen(city) + (i > 3) + strlen(arg[i]) >= sizeof city) { put("@ERR loc\n"); return; }
            if (i > 3) strcat(city, " ");
            strcat(city, arg[i]);
        }
        char *end_lat, *end_lon;
        double lat = strtod(arg[1], &end_lat), lon = strtod(arg[2], &end_lon);
        if (*end_lat || *end_lon || !weather_net_set_loc(lat, lon, city)) { put("@ERR loc\n"); return; }
        weather_net_fetch_async();
        put("@OK loc\n");
        return;
    }
    if (!strcmp(c, "weather") && n >= 6) {
        float t = strtof(arg[1], NULL), f = strtof(arg[2], NULL);
        int hum = atoi(arg[3]), cd = atoi(arg[5]);
        float wv = strtof(arg[4], NULL);
        char city[32] = "";
        for (int i = 6; i < n; i++) {
            if (i > 6) strncat(city, " ", sizeof city - strlen(city) - 1);
            strncat(city, arg[i], sizeof city - strlen(city) - 1);
        }
        ui_lock();
        weather_set(t, f, hum, wv, cd, city[0] ? city : NULL, NULL, true);
        ui_unlock();
        put("@OK weather\n");
        return;
    }
    if (!strcmp(c, "mic") && n > 1) { audio_ctrl_set_mic(atoi(arg[1]) != 0); return; }
    if (!strcmp(c, "spk") && n > 1) { audio_ctrl_set_spk(atoi(arg[1]) != 0); return; }
    if (!strcmp(c, "vol") && n > 1) { audio_ctrl_set_vol((uint8_t)atoi(arg[1])); return; }

    ui_lock();
    if (!strcmp(c, "eco") && n > 1) watch_eco(a1 != 0);
    else if (!strcmp(c, "bright") && n > 1) settings_bright((int)a1), settings_save();
    else if (!strcmp(c, "power") && n > 1) watch_power((int)a1), settings_save();
    else if (!strcmp(c, "theme") && n > 1) shell_set_theme((int)a1);
    else if (!strcmp(c, "open") && n > 1) shell_open(arg[1]);
    else if (!strcmp(c, "home")) shell_home();
    else if (!strcmp(c, "btn") && n > 1) shell_button((int)a1), shell_button_up((int)a1);
    else if (!strcmp(c, "update")) shell_updating();
    ui_unlock();
}

static void debug_task(void *arg)
{
    (void)arg;
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 512;
    ble_lines = xQueueCreateWithCaps(8, COMMAND_CAP, MALLOC_CAP_SPIRAM);
    bool usb_ready = usb_serial_jtag_driver_install(&cfg) == ESP_OK;
    static command_line_t line;
    int64_t next_status = 0;
    for (;;) {
        uint8_t buf[64];
        bool usb = usb_ready && usb_serial_jtag_is_connected();
        int r = usb ? usb_serial_jtag_read_bytes(buf, sizeof buf, pdMS_TO_TICKS(50)) : 0;
        if (!usb) line.len = 0;
        for (int i = 0; i < r; i++) {
            char *cmd = command_feed(&line, buf[i]);
            if (cmd) command(cmd);
        }
        /* When on battery, a command wakes us via the BLE queue. */
        TickType_t wait = usb ? 0 : pdMS_TO_TICKS(ble_debug_on() ? 50 : 250);
        char bl[COMMAND_CAP];
        if (!ble_lines) vTaskDelay(wait);
        else while (xQueueReceive(ble_lines, bl, wait)) {
            command(bl);
            wait = 0;
        }
        if (!usb && !ble_debug_on()) continue;
        int64_t now = esp_timer_get_time();
        ai_report_if_changed();
        if (now >= next_status) next_status = now + 1000000, status();
    }
}

void debug_start(void) { xTaskCreate(debug_task, "debug", 4096, NULL, 3, NULL); }
