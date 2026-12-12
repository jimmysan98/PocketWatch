/* Bluetooth status screen and minimal shell stubs for PocketWatch. */
#include "phone.h"
#include "theme.h"
#include <stdio.h>
#include <string.h>

static struct {
    int link;
    void (*query)(phone_bt_t *);
    void (*act)(int);
    lv_obj_t *scr, *rows[2][3], *info, *forget;
    lv_timer_t *timer;
    uint32_t forget_at;
} bt;

static void bt_update(lv_timer_t *t);

void phone_link(int state, uint32_t code)
{
    (void)code;
    bt.link = state;
    if (bt.scr) bt_update(NULL);
}

bool phone_button(int id)
{
    (void)id;
    return false;
}

const char *phone_where(void)
{
    return NULL;
}

void phone_on_bt(void (*query)(phone_bt_t *), void (*act)(int))
{
    bt.query = query;
    bt.act = act;
}

static void bt_update(lv_timer_t *t)
{
    (void)t;
    if (!bt.scr) return;
    phone_bt_t s = {0};
    if (bt.query) bt.query(&s);
    static const char *const who[2] = {"android", "отладка"};
    static const int roles[2] = {PEER_PHONE, PEER_DEBUG};
    for (int r = 0; r < 2; r++) {
        const phone_peer_t *p = NULL;
        for (int i = 0; i < s.n; i++)
            if (s.peer[i].role == roles[r]) p = &s.peer[i];
        char a[64], d[128], d2[96] = "";
        bool good = p && (r != 0 || p->ready);
        snprintf(a, sizeof a, "%s%s", who[r], good ? "" : p ? ", подключается" : "");
        if (!p) snprintf(d, sizeof d, "%s", r == 1 ? "не подключена" : "не подключён");
        else {
            int k = snprintf(d, sizeof d, "%s", p->encrypted ? "шифр" : "без шифра");
            if (p->rssi) k += snprintf(d + k, sizeof d - k, ", %d дБм", p->rssi);
            snprintf(d + k, sizeof d - k, ", %d мин", p->secs / 60);
            if (r == 0 && !p->ready) snprintf(d2, sizeof d2, "ищу службы...");
            else if (r == 0) {
                snprintf(d2, sizeof d2, "%s%s%s",
                         p->bridge ? "данные/AI" : "",
                         (p->bridge && p->cts) ? ", " : "",
                         p->cts ? "время CTS" : "");
                if (!d2[0]) snprintf(d2, sizeof d2, "ожидание служб");
            }
        }
        lv_label_set_text(bt.rows[r][0], th_label(a));
        lv_obj_set_style_text_color(bt.rows[r][0], lv_color_hex(good ? th->text : p ? th->accent : th->dim), 0);
        lv_label_set_text(bt.rows[r][1], th_label(d));
        if (bt.rows[r][2]) lv_label_set_text(bt.rows[r][2], th_label(d2));
    }
    int unknown = 0;
    for (int i = 0; i < s.n; i++) unknown += s.peer[i].role == PEER_UNKNOWN;
    char info[96];
    snprintf(info, sizeof info, "виден новым: %s, сопряжено: %d%s", s.advertising ? "да" : "нет", s.bonds, unknown ? ", опознаётся" : "");
    lv_label_set_text(bt.info, th_label(info));
    if (bt.forget_at && lv_tick_elaps(bt.forget_at) > 3000) {
        bt.forget_at = 0;
        lv_label_set_text(lv_obj_get_child(bt.forget, 0), th_label("забыть всё"));
    }
}

static void bt_reconnect(lv_event_t *e) { (void)e; if (bt.act) bt.act(BT_RECONNECT_PHONE); }

static void bt_forget(lv_event_t *e)
{
    (void)e;
    if (!bt.forget_at) {
        bt.forget_at = lv_tick_get() | 1;
        lv_label_set_text(lv_obj_get_child(bt.forget, 0), th_label("точно?"));
        return;
    }
    bt.forget_at = 0;
    lv_label_set_text(lv_obj_get_child(bt.forget, 0), th_label("забыть всё"));
    if (bt.act) bt.act(BT_FORGET_ALL);
}

void phone_bt_open(lv_obj_t *scr)
{
    bt.scr = scr;
    bt.forget_at = 0;
    th_header(scr, "pw-01 // bluetooth", 40);
    static const int top[2] = {92, 194};
    for (int r = 0; r < 2; r++) {
        bt.rows[r][0] = th_text_at(scr, th->small, th->text, "", 66, top[r]);
        for (int k = 1; k < (r ? 2 : 3); k++) {
            lv_obj_t *l = bt.rows[r][k] = th_text_at(scr, th->tiny, th->dim, "", 66, top[r] + 2 + k * 24);
            lv_obj_set_size(l, 340, lv_font_get_line_height(th->tiny));
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        }
        if (r) bt.rows[r][2] = NULL;
    }
    bt.info = th_text_at(scr, th->tiny, th_mute(), "", -1, 272);
    th_button_at(scr, 58, 312, 176, "переподключить", true, bt_reconnect);
    bt.forget = th_button_at(scr, 244, 312, 162, "забыть всё", false, bt_forget);
    bt_update(NULL);
    bt.timer = lv_timer_create(bt_update, 1000, NULL);
}

void phone_bt_close(void)
{
    if (bt.timer) lv_timer_delete(bt.timer), bt.timer = NULL;
    bt.scr = NULL;
}
