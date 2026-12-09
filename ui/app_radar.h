/* ui/app_radar.h */
#pragma once
#include "lvgl.h"
#include <stdbool.h>
void app_radar_open(lv_obj_t *scr);
void app_radar_close(void);
bool app_radar_button(int id);
