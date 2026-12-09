/* ui/app_wifi.h */
#pragma once
#include "lvgl.h"
#include <stdbool.h>

void app_wifi_open(lv_obj_t *scr);
void app_wifi_close(void);
bool app_wifi_button(int id);
