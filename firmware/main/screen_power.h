#pragma once
#include <stdbool.h>
#include <stdint.h>

static inline int screen_brightness(int user_pct, int level, bool eco)
{
    if (level <= 0) return 0;
    int cap = eco && user_pct > 55 ? 55 : user_pct;
    int value = cap * level / 100;
    return value < 8 ? 8 : value;
}

/* Weight by elapsed time. The sensor loop runs at 20–200 ms intervals. */
typedef struct {
    int64_t start_us, last_us, lit_us;
    bool lit;
} screen_usage_t;

static inline int screen_usage_sample(screen_usage_t *u, int64_t now_us, bool lit)
{
    if (u->lit) u->lit_us += now_us - u->last_us;
    u->last_us = now_us;
    u->lit = lit;
    int64_t elapsed = now_us - u->start_us;
    if (elapsed < 60000000) return -1;
    int pct = (int)((100 * u->lit_us + elapsed / 2) / elapsed);
    u->start_us = now_us;
    u->lit_us = 0;
    return pct;
}
