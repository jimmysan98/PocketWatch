/* ui/weather.h */
#pragma once
#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool valid, from_android;
    float temp_c, feels_c, wind_ms;
    int humidity, wmo_code;
    char city[32], desc[32];
    int64_t updated_s;
} weather_info_t;

void weather_set(float temp_c, float feels_c, int humidity, float wind_ms, int wmo_code,
                 const char *city, const char *desc_override, bool from_android);
void weather_get(weather_info_t *out);
const char *weather_code_desc(int wmo_code);
void weather_request_refresh(void);

void app_weather_open(lv_obj_t *scr);
void app_weather_close(void);
bool app_weather_button(int id);
