/* Android Bluetooth link status UI for PocketWatch. */
#pragma once
#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

enum { PHONE_OFF, PHONE_ON };

/* ---------- host -> UI ---------- */
void phone_link(int state, uint32_t code);

/* ---------- shell hooks (no overlays) ---------- */
bool phone_button(int id);
const char *phone_where(void);

/* ---------- Bluetooth status screen ---------- */
enum { PEER_PHONE, PEER_DEBUG, PEER_UNKNOWN };
typedef struct {
    int role, rssi, secs;                      /* rssi in dBm (0: unknown), connected duration in seconds */
    bool encrypted, bonded, ready, cts, bridge; /* ready/cts/bridge: Android services status */
} phone_peer_t;
typedef struct { int n, bonds; bool advertising; phone_peer_t peer[5]; } phone_bt_t;
enum { BT_RECONNECT_PHONE, BT_FORGET_ALL };

void phone_on_bt(void (*query)(phone_bt_t *out), void (*act)(int what));
void phone_bt_open(lv_obj_t *scr);
void phone_bt_close(void);
