/* ui/app_ai.h */
#pragma once
#include "lvgl.h"
#include <stdbool.h>

enum { AI_ST_OFF, AI_ST_CONNECTING, AI_ST_READY, AI_ST_LISTENING, AI_ST_THINKING, AI_ST_SPEAKING, AI_ST_ERROR };

void app_ai_open(lv_obj_t *scr);
void app_ai_close(void);
bool app_ai_button(int id);
