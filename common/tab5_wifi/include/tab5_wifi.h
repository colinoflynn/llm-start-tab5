/*
 * Wi-Fi for Tab5 demos, in one call.
 *
 * The Tab5's Wi-Fi radio is a separate chip (ESP32-C6) that the main chip talks
 * to over an SDIO link ("ESP-Hosted"). You do not need to know that: the usual
 * esp_wifi_... and lwIP/socket/esp_http_client APIs work as on any ESP32 once
 * tab5_wifi_connect() has run.
 *
 *     #include "tab5_wifi.h"
 *     if (tab5_wifi_connect(15000) == ESP_OK) {   // blocks up to 15 s
 *         tab5_time_sync(10000);                   // optional: clock from the internet
 *         ...use the network...
 *     }
 *
 * Where the network name and password come from, first match wins:
 *   1. saved on the Tab5 (typed on the screen in the Wi-Fi Clock demo, or sent with
 *      `python tools/tab5.py wifi set "NAME" "PASSWORD"`), kept across reboots;
 *   2. wifi_secrets.h in the repo root (copy wifi_secrets.h.example; never committed).
 *
 * In the tour, Wi-Fi connects in the background at boot when credentials exist,
 * so demos usually find it already connected. Wi-Fi stays on when a demo stops
 * (it is shared): never call esp_wifi_stop()/deinit from a demo.
 *
 * Blocking calls (connect with a timeout, scan, time sync, HTTP) must not run
 * inside LVGL callbacks (they would freeze the screen): call them from your own
 * task, or use timeout 0 / the *_start variants and poll from an lv_timer.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TAB5_WIFI_OFF,          /* not started, or no credentials */
    TAB5_WIFI_CONNECTING,   /* joining the network / waiting for an IP address */
    TAB5_WIFI_CONNECTED,    /* has an IP address */
    TAB5_WIFI_FAILED,       /* gave up (wrong password, network not found) */
} tab5_wifi_state_t;

/* Connect with saved credentials (see above). timeout_ms: how long to wait for an
 * IP address; 0 = start connecting and return at once. Returns ESP_OK when
 * connected, ESP_ERR_NOT_FOUND without credentials, ESP_ERR_TIMEOUT, ESP_FAIL. */
esp_err_t tab5_wifi_connect(int timeout_ms);

/* Connect to a given network. save=true stores it on the Tab5 for next time
 * (only once the connection worked). */
esp_err_t tab5_wifi_connect_to(const char *ssid, const char *password, bool save, int timeout_ms);

tab5_wifi_state_t tab5_wifi_state(void);
/* Has the Wi-Fi chip been started (powered, linked over SDIO, esp_wifi_init done)?
 * Until then esp_wifi_* / esp_hosted_* calls must not be made. Never starts it. */
bool tab5_wifi_started(void);
/* Firmware of the ESP32-C6 Wi-Fi chip, e.g. "ESP-Hosted 1.4.1"; "" before
 * tab5_wifi_started() or if the chip did not say. */
const char *tab5_wifi_coprocessor_version(void);
const char *tab5_wifi_state_name(tab5_wifi_state_t s);
bool tab5_wifi_has_credentials(void);
/* Forget the credentials saved on the Tab5 (wifi_secrets.h still applies). */
esp_err_t tab5_wifi_forget(void);

/* Wi-Fi power save (the radio naps between the access point's beacons).
 * Default here: OFF (Kconfig TAB5_WIFI_POWER_SAVE_*), because with ESP-IDF's
 * own default (MIN_MODEM) replies from the LAN arrived seconds late or not at
 * all on the bench (median 4.3 s instead of 41 ms). Turn it on for battery use
 * (costs latency; its battery saving was not measured). Applied every time
 * Wi-Fi starts and connects. save=true remembers the choice on the Tab5
 * (NVS) until tab5_wifi_power_save_reset(). Remote: `wifi ps on|off|max|default|status`. */
typedef enum {
    TAB5_WIFI_PS_OFF = 0,          /* WIFI_PS_NONE: fastest replies, most power */
    TAB5_WIFI_PS_ON,               /* WIFI_PS_MIN_MODEM: ESP-IDF's default */
    TAB5_WIFI_PS_MAX,              /* WIFI_PS_MAX_MODEM: sleeps longest, slowest */
} tab5_wifi_ps_t;
esp_err_t tab5_wifi_set_power_save(tab5_wifi_ps_t mode, bool save);
tab5_wifi_ps_t tab5_wifi_power_save(void);          /* the mode we ask for */
esp_err_t tab5_wifi_power_save_reset(void);         /* forget the saved choice: Kconfig default */
const char *tab5_wifi_ps_name(tab5_wifi_ps_t mode); /* "off", "on", "max" */

/* Current network name, IP address ("" when not connected), signal in dBm (0 if none). */
void tab5_wifi_ssid(char *buf, size_t len);
void tab5_wifi_ip(char *buf, size_t len);
int tab5_wifi_rssi(void);

/* Status callback: called from the Wi-Fi event task each time the state changes.
 * Keep it short and do NOT call LVGL or tab5_lock() in it: set a variable and
 * let an lv_timer pick it up. Remove it in your demo's stop(). */
typedef void (*tab5_wifi_cb_t)(tab5_wifi_state_t state, void *arg);
void tab5_wifi_add_listener(tab5_wifi_cb_t cb, void *arg);
void tab5_wifi_remove_listener(tab5_wifi_cb_t cb, void *arg);

/* Scanning for networks. */
typedef struct {
    char ssid[33];
    int8_t rssi;            /* dBm, higher (closer to 0) is stronger */
    bool open;              /* no password needed */
} tab5_wifi_ap_t;
esp_err_t tab5_wifi_scan_start(void);                    /* returns at once */
int tab5_wifi_scan_results(tab5_wifi_ap_t *out, int max); /* -1 while scanning, else count */
int tab5_wifi_scan(tab5_wifi_ap_t *out, int max);         /* blocking (~3 s), count or -1 */

/* The clock is set from the internet (SNTP, pool.ntp.org) automatically every
 * time Wi-Fi connects, and copied into the RTC. tab5_time_sync() waits for that
 * (returns at once if it already happened since boot; ESP_ERR_INVALID_STATE
 * when Wi-Fi is not connected). tab5_time_synced(): has it happened? */
esp_err_t tab5_time_sync(int timeout_ms);
bool tab5_time_synced(void);

/* Simple HTTPS/HTTP GET into a buffer (zero-terminated, truncated to len-1).
 * Returns the HTTP status (200...) or a negative number on network error.
 * HTTPS certificates are checked against the built-in CA bundle. */
int tab5_http_get(const char *url, char *buf, size_t len);

/* Ready-made "pick your Wi-Fi" panel: network list, password keyboard, connect
 * button and status line. Fills `parent`. Create it with the display lock held
 * (e.g. in start()); it is deleted with its parent and cleans up after itself.
 * The network is saved on the Tab5 once the connection works. */
#include "lvgl.h"
lv_obj_t *tab5_wifi_picker_create(lv_obj_t *parent);

#ifdef __cplusplus
}
#endif
