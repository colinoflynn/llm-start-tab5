/*
 * tab5_wifi_picker_create(): an on-screen Wi-Fi chooser, so nobody has to edit
 * files to get the Tab5 online. Everything runs in the LVGL task: the scan and
 * the connection are started without blocking and an lv_timer polls them.
 */
#include <string.h>
#include <stdlib.h>
#include "tab5.h"
#include "tab5_wifi.h"

#define MAX_APS 20

typedef struct {
    lv_obj_t *root, *status, *list, *scan_btn;
    lv_obj_t *pw_panel, *pw_title, *pw_ta, *kb;
    lv_timer_t *timer;
    bool scanning;
    char chosen[33];
    tab5_wifi_ap_t aps[MAX_APS];
} picker_t;

static void ap_clicked(lv_event_t *e);

static void set_status(picker_t *p)
{
    char ssid[33], ip[16];
    tab5_wifi_ssid(ssid, sizeof(ssid));
    tab5_wifi_ip(ip, sizeof(ip));
    switch (tab5_wifi_state()) {
    case TAB5_WIFI_CONNECTED:
        lv_label_set_text_fmt(p->status, LV_SYMBOL_WIFI "  Connected to %s\nIP address %s, signal %d dBm", ssid, ip,
                              tab5_wifi_rssi());
        break;
    case TAB5_WIFI_CONNECTING:
        lv_label_set_text_fmt(p->status, LV_SYMBOL_REFRESH "  Connecting to %s ...", ssid);
        break;
    case TAB5_WIFI_FAILED:
        lv_label_set_text_fmt(p->status, LV_SYMBOL_WARNING "  Could not connect to %s.\nWrong password? Pick it again.", ssid);
        break;
    default:
        lv_label_set_text(p->status, "Not connected. Pick your network below.");
        break;
    }
}

static void fill_list(picker_t *p, int n)
{
    lv_obj_clean(p->list);
    if (n == 0) {
        lv_list_add_text(p->list, "No networks found. Tap Scan to try again.");
    }
    for (int i = 0; i < n; i++) {
        char line[96];
        int bars = p->aps[i].rssi > -55 ? 3 : p->aps[i].rssi > -70 ? 2 : 1;
        snprintf(line, sizeof(line), "%.32s   %s%s", p->aps[i].ssid, bars == 3 ? "|||" : bars == 2 ? "||" : "|",
                 p->aps[i].open ? "  (open)" : "");
        lv_obj_t *b = lv_list_add_button(p->list, p->aps[i].open ? LV_SYMBOL_WIFI : LV_SYMBOL_EYE_CLOSE, line);
        lv_obj_set_height(b, 76);
        lv_obj_set_style_text_font(b, &lv_font_montserrat_24, 0);
        lv_obj_add_event_cb(b, ap_clicked, LV_EVENT_CLICKED, p);
        lv_obj_set_user_data(b, (void *)(intptr_t)i);
    }
}

static void start_scan(picker_t *p)
{
    if (tab5_wifi_scan_start() == ESP_OK) {
        p->scanning = true;
        lv_obj_clean(p->list);
        lv_list_add_text(p->list, "Scanning ...");
    }
}

static void poll_timer(lv_timer_t *t)
{
    picker_t *p = lv_timer_get_user_data(t);
    set_status(p);
    if (p->scanning) {
        int n = tab5_wifi_scan_results(p->aps, MAX_APS);
        if (n >= 0) {
            p->scanning = false;
            fill_list(p, n);
        }
    } else if (lv_obj_get_child_count(p->list) == 0) {
        if (tab5_wifi_state() == TAB5_WIFI_CONNECTING) {
            lv_list_add_text(p->list, "The network list appears when the radio is free. Tap Scan.");
        } else {
            start_scan(p);     /* first scan, once the radio is free */
        }
    }
}

static void scan_clicked(lv_event_t *e)
{
    start_scan(lv_event_get_user_data(e));
}

static void close_password(picker_t *p)
{
    lv_obj_add_flag(p->pw_panel, LV_OBJ_FLAG_HIDDEN);
    lv_textarea_set_text(p->pw_ta, "");
}

static void do_connect(picker_t *p, const char *password)
{
    tab5_wifi_connect_to(p->chosen, password, true, 0);   /* 0: do not block the screen */
    set_status(p);
}

static void kb_event(lv_event_t *e)
{
    picker_t *p = lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_READY) {
        char pw[65];
        snprintf(pw, sizeof(pw), "%s", lv_textarea_get_text(p->pw_ta));
        close_password(p);
        do_connect(p, pw);
    } else if (lv_event_get_code(e) == LV_EVENT_CANCEL) {
        close_password(p);
    }
}

static void ap_clicked(lv_event_t *e)
{
    picker_t *p = lv_event_get_user_data(e);
    int i = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target(e));
    snprintf(p->chosen, sizeof(p->chosen), "%s", p->aps[i].ssid);
    if (p->aps[i].open) {
        do_connect(p, "");
        return;
    }
    lv_label_set_text_fmt(p->pw_title, "Password for %s", p->chosen);
    lv_obj_remove_flag(p->pw_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(p->pw_panel);
}

static void on_delete(lv_event_t *e)
{
    picker_t *p = lv_event_get_user_data(e);
    lv_timer_delete(p->timer);
    free(p);
}

lv_obj_t *tab5_wifi_picker_create(lv_obj_t *parent)
{
    picker_t *p = calloc(1, sizeof(*p));
    if (!p) {
        return NULL;
    }
    lv_obj_t *root = lv_obj_create(parent);
    p->root = root;
    lv_obj_set_size(root, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 16, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(root, on_delete, LV_EVENT_DELETE, p);

    p->status = lv_label_create(root);
    lv_obj_set_width(p->status, lv_pct(72));
    lv_label_set_long_mode(p->status, LV_LABEL_LONG_WRAP);
    lv_obj_align(p->status, LV_ALIGN_TOP_LEFT, 0, 4);

    p->scan_btn = lv_button_create(root);
    lv_obj_set_size(p->scan_btn, 150, 64);
    lv_obj_align(p->scan_btn, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_t *l = lv_label_create(p->scan_btn);
    lv_label_set_text(l, LV_SYMBOL_REFRESH " Scan");
    lv_obj_center(l);
    lv_obj_add_event_cb(p->scan_btn, scan_clicked, LV_EVENT_CLICKED, p);

    p->list = lv_list_create(root);
    lv_obj_set_width(p->list, lv_pct(100));
    lv_obj_set_flex_grow(p->list, 1);
    lv_obj_align(p->list, LV_ALIGN_TOP_LEFT, 0, 96);
    lv_obj_set_height(p->list, lv_pct(85));

    /* password panel, hidden until a protected network is picked */
    p->pw_panel = lv_obj_create(root);
    lv_obj_set_size(p->pw_panel, lv_pct(100), lv_pct(100));
    lv_obj_align(p->pw_panel, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_remove_flag(p->pw_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p->pw_panel, LV_OBJ_FLAG_HIDDEN);
    p->pw_title = lv_label_create(p->pw_panel);
    lv_obj_align(p->pw_title, LV_ALIGN_TOP_LEFT, 0, 0);
    p->pw_ta = lv_textarea_create(p->pw_panel);
    lv_textarea_set_one_line(p->pw_ta, true);
    lv_textarea_set_password_mode(p->pw_ta, false);   /* show it: easier to type on a big screen */
    lv_obj_set_width(p->pw_ta, lv_pct(100));
    lv_obj_align(p->pw_ta, LV_ALIGN_TOP_LEFT, 0, 50);
    lv_obj_t *hint = lv_label_create(p->pw_panel);
    lv_label_set_text(hint, "Type the password, then the " LV_SYMBOL_OK " key. " LV_SYMBOL_KEYBOARD " = cancel.");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_20, 0);
    lv_obj_align(hint, LV_ALIGN_TOP_LEFT, 0, 130);
    p->kb = lv_keyboard_create(p->pw_panel);
    lv_obj_set_size(p->kb, lv_pct(100), 440);
    lv_obj_align(p->kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_font(p->kb, &lv_font_montserrat_28, 0);
    lv_keyboard_set_textarea(p->kb, p->pw_ta);
    lv_obj_add_event_cb(p->kb, kb_event, LV_EVENT_READY, p);
    lv_obj_add_event_cb(p->kb, kb_event, LV_EVENT_CANCEL, p);

    p->timer = lv_timer_create(poll_timer, 300, p);
    set_status(p);
    return root;
}
