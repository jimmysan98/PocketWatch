/* ui/watch.h */
#pragma once
#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

enum { PIP_BTN_PWR, PIP_BTN_BOOT };

void watch_create(lv_obj_t *parent);
void watch_time(int64_t unix_s, int tz_min);
void watch_battery(int pct, bool charging);
void watch_imu(float ax, float ay, float az, float dt);
void watch_motion(float gx, float gy, float gz, float az);
void watch_wake(void);
void watch_seen(void);
void watch_hold_awake(bool on);
void watch_power(int seconds);
int  watch_power_after(void);
void watch_eco(bool on);
bool watch_eco_on(void);
bool watch_display_on(void);
int  watch_display_level(void);
int  watch_steps(void);
void watch_on_swipe(void (*cb)(int dir));
void watch_notify_android_link(bool connected);
