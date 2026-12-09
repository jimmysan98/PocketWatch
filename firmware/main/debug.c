/* USB Serial JTAG + BLE debug console for PocketWatch. */
#include "board.h"
#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mic.h"
#include "phone.h"
#include "profile.h"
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
    fputs(s, stdout), fflush(stdout);
    if (ble_debug_on()) ble_debug_send(s, (int)strlen(s));
}

void debug_line(char *line)
{
    char l[160];
    snprintf(l, sizeof l, "%s", line);
    if (ble_lines) xQueueSend(ble_lines, l, 0);
}

static void json_str(char *b, size_t n, const char *s)
{
    size_t k = 0;
    if (k + 1 < n) b[k++] = '"';
    for (; *s && k + 3 < n; s++) {
        if (*s == '"' || *s == '\\') b[k++] = '\\';
        b[k++] = *s;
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
             "@S {\"scr\":\"%s\",\"t\":%lld,\"tz\":%d,\"ts_ok\":%d,\"st\":%d,\"bat\":%d,\"ch\":%d,"
             "\"pm\":%d,\"eco\":%d,\"mic\":%d,\"spk\":%d,\"vol\":%u,\"db\":%.0f,"
             "\"wifi\":%d,\"and\":%d,\"ai\":%d,\"ram\":%u,\"psram\":%u}\n",
             shell_where(), (long long)time(NULL), tz_min, time_is_valid() ? 1 : 0, watch_steps(), bat, ch ? 1 : 0,
             (int)power_mgr_mode(), power_mgr_is_eco() ? 1 : 0,
             audio_ctrl_mic_on() ? 1 : 0, audio_ctrl_spk_on() ? 1 : 0, (unsigned)audio_ctrl_vol(),
             mic_on() ? mic_db() : -1.0f,
             wifi_mgr_is_connected() ? 1 : 0, ble_android_connected() ? 1 : 0, ai_agent_state(),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    put(b);
}

static void config(void)
{
    static char b[1600], t[260];
    char ssid[33] = {0}, pass[65] = {0}, city[32] = {0};
    double lat = 0, lon = 0;
    wifi_mgr_get_creds(ssid, sizeof ssid, pass, sizeof pass);
    weather_net_get_loc(&lat, &lon, city, sizeof city);
    int n = snprintf(b, sizeof b,
                     "@C {\"ver\":\"%s\",\"power\":%d,\"bright\":%d,\"eco\":%d,\"theme\":%d,\"privacy\":%d,\"tz\":%d,"
                     "\"mic\":%d,\"spk\":%d,\"vol\":%u,\"lat\":%.4f,\"lon\":%.4f",
                     esp_app_get_description()->version, watch_power_after(), settings_brightness(),
                     watch_eco_on() ? 1 : 0, theme_index(), phone_privacy(), tz_min,
                     audio_ctrl_mic_on() ? 1 : 0, audio_ctrl_spk_on() ? 1 : 0, (unsigned)audio_ctrl_vol(), lat, lon);
    json_str(t, sizeof t, ssid), n += snprintf(b + n, sizeof b - n, ",\"ssid\":%s", t);
    json_str(t, sizeof t, city), n += snprintf(b + n, sizeof b - n, ",\"city\":%s", t);
    const char *names[3] = {profile.first, profile.last, profile.org};
    const char *keys[3]  = {"first", "last", "org"};
    for (int i = 0; i < 3; i++) json_str(t, sizeof t, names[i]), n += snprintf(b + n, sizeof b - n, ",\"%s\":%s", keys[i], t);
    n += snprintf(b + n, sizeof b - n, ",\"links\":[");
    for (int i = 0; i < PROFILE_LINKS; i++) {
        const profile_link_t *l = &profile.link[i];
        n += snprintf(b + n, sizeof b - n, "%s[", i ? "," : "");
        json_str(t, sizeof t, l->service), n += snprintf(b + n, sizeof b - n, "%s,", t);
        json_str(t, sizeof t, l->handle),  n += snprintf(b + n, sizeof b - n, "%s,", t);
        json_str(t, sizeof t, l->url),     n += snprintf(b + n, sizeof b - n, "%s]", t);
    }
    snprintf(b + n, sizeof b - n, "]}\n");
    put(b);
}

static void ai_report_if_changed(void)
{
    static int prev_st = -1;
    static char prev_txt[384] = "";
    char txt[384];
    ai_agent_copy_text(txt, sizeof txt); /* статус пишется под мьютексом — копируем, а не держим указатель */
    int st = ai_agent_state();
    if (st == prev_st && !strcmp(prev_txt, txt)) return;
    prev_st = st;
    snprintf(prev_txt, sizeof prev_txt, "%s", txt);
    static char b[560], jt[460];
    json_str(jt, sizeof jt, txt);
    snprintf(b, sizeof b, "@A {\"state\":%d,\"text\":%s}\n", st, jt);
    put(b);
}

static void field(char *dst, size_t n, char **s)
{
    char *e = strchr(*s, '|');
    if (e) *e = 0;
    snprintf(dst, n, "%s", *s);
    *s = e ? e + 1 : *s + strlen(*s);
}

static void command(char *line)
{
    size_t ln = strlen(line);
    while (ln > 0 && (line[ln - 1] == '\r' || line[ln - 1] == ' ' || line[ln - 1] == '\t')) line[--ln] = 0;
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
        char ssid[33] = {0}, pass[65] = {0};
        char *bar = strchr(s, '|');
        if (bar) {
            *bar = 0;
            snprintf(ssid, sizeof ssid, "%s", s);
            snprintf(pass, sizeof pass, "%s", bar + 1);
        } else {
            char *sp = strchr(s, ' ');
            if (sp) { *sp = 0; snprintf(pass, sizeof pass, "%s", sp + 1); }
            snprintf(ssid, sizeof ssid, "%s", s);
        }
        if (ssid[0]) wifi_mgr_user_connect(ssid, pass);
        put("@OK wifi\n");
        return;
    }

    if (!strncmp(line, "name ", 5) || !strncmp(line, "link ", 5)) {
        char *s = line + 5;
        ui_lock();
        if (line[0] == 'n') {
            field(profile.first, sizeof profile.first, &s);
            field(profile.last, sizeof profile.last, &s);
            field(profile.org, sizeof profile.org, &s);
        } else {
            int i = atoi(s);
            char *sp = strchr(s, ' ');
            if (i >= 0 && i < PROFILE_LINKS) {
                profile_link_t *l = &profile.link[i];
                s = sp ? sp + 1 : s + strlen(s);
                field(l->service, sizeof l->service, &s);
                field(l->handle, sizeof l->handle, &s);
                field(l->url, sizeof l->url, &s);
            }
        }
        profile_changed();
        ui_unlock();
        config();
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
    if (!strcmp(c, "bat")) { if (n > 1 && !strcmp(arg[1], "clear")) batlog_clear(); batlog_dump(put); return; }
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
    if (!strcmp(c, "aikey") && n > 1) { ai_agent_set_key(arg[1]); put("@OK aikey\n"); return; }
    if (!strcmp(c, "wsurl")) { ai_agent_set_ws_url(n > 1 ? arg[1] : ""); put("@OK wsurl\n"); return; }
    if (!strcmp(c, "loc") && n >= 4) {
        char city[32] = "";
        for (int i = 3; i < n; i++) {
            if (i > 3) strncat(city, " ", sizeof city - strlen(city) - 1);
            strncat(city, arg[i], sizeof city - strlen(city) - 1);
        }
        weather_net_set_loc(strtod(arg[1], NULL), strtod(arg[2], NULL), city);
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
    if (!strcmp(c, "eco") && n > 1) watch_eco(a1 != 0), settings_save();
    else if (!strcmp(c, "bright") && n > 1) settings_bright((int)a1), settings_save();
    else if (!strcmp(c, "power") && n > 1) watch_power((int)a1), settings_save();
    else if (!strcmp(c, "privacy") && n > 1) phone_set_privacy((int)a1), settings_save();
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
    ble_lines = xQueueCreateWithCaps(8, 160, MALLOC_CAP_SPIRAM);
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) vTaskDelete(NULL);
    static char line[280];
    int len = 0;
    int64_t next_status = 0;
    for (;;) {
        uint8_t buf[64];
        int r = usb_serial_jtag_read_bytes(buf, sizeof buf, pdMS_TO_TICKS(50));
        for (int i = 0; i < r; i++) {
            if (buf[i] == '\r') continue;
            if (buf[i] == '\n') line[len] = 0, command(line), len = 0;
            else if (len < (int)sizeof line - 1) line[len++] = (char)buf[i];
        }
        char bl[160];
        while (xQueueReceive(ble_lines, bl, 0)) command(bl);
        int64_t now = esp_timer_get_time();
        ai_report_if_changed();
        if (now >= next_status) next_status = now + 1000000, status();
    }
}

void debug_start(void) { xTaskCreate(debug_task, "debug", 4096, NULL, 3, NULL); }
