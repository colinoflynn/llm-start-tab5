/*
 * Tab5 Wi-Fi helper: powers the ESP32-C6 radio chip, brings up ESP-Hosted
 * (SDIO link to the C6) and the normal esp_wifi station, keeps it connected,
 * and offers scan / SNTP / HTTP helpers. See include/tab5_wifi.h.
 */
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "nvs.h"
#include "esp_hosted.h"
#include "bsp/m5stack_tab5.h"
#include "tab5.h"
#include "tab5_wifi.h"

#ifdef TAB5_WIFI_SECRETS_FILE
#include TAB5_WIFI_SECRETS_FILE
#endif

static const char *TAG = "tab5_wifi";

#define BIT_CONNECTED BIT0
#define BIT_FAILED    BIT1
#define BIT_SCAN_DONE BIT2
#define BIT_STA_START BIT3

#define MAX_LISTENERS 8
#define MAX_SCAN      24
#define FIRST_TRIES   5      /* attempts before reporting FAILED on a new network */

static SemaphoreHandle_t s_mutex;        /* init + listeners */
static EventGroupHandle_t s_events;
static esp_netif_t *s_netif;
static bool s_started;
static char s_c6_fw[32];                 /* "ESP-Hosted 1.4.1", filled at start */
static volatile tab5_wifi_state_t s_state = TAB5_WIFI_OFF;
static bool s_want;                      /* we want to be connected */
static bool s_was_connected;             /* connected at least once to this network */
static int s_tries;
static esp_timer_handle_t s_retry_timer;
static char s_ssid[33];
static char s_pass[65];
static bool s_save_on_success;

static struct { tab5_wifi_cb_t cb; void *arg; } s_listeners[MAX_LISTENERS];

static tab5_wifi_ap_t s_scan[MAX_SCAN];
static volatile int s_scan_count = -1;   /* -1 = scanning / never scanned */
static bool s_scanning;

static bool s_sntp_started;
static void sntp_start(void);

bool tab5_wifi_started(void)
{
    return s_started;
}

const char *tab5_wifi_coprocessor_version(void)
{
    return s_c6_fw;
}

const char *tab5_wifi_state_name(tab5_wifi_state_t s)
{
    switch (s) {
    case TAB5_WIFI_OFF: return "off";
    case TAB5_WIFI_CONNECTING: return "connecting";
    case TAB5_WIFI_CONNECTED: return "connected";
    case TAB5_WIFI_FAILED: return "failed";
    }
    return "?";
}

static void set_state(tab5_wifi_state_t st)
{
    if (s_state == st) {
        return;
    }
    s_state = st;
    ESP_LOGI(TAG, "state: %s", tab5_wifi_state_name(st));
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (s_listeners[i].cb) {
            s_listeners[i].cb(st, s_listeners[i].arg);
        }
    }
    xSemaphoreGive(s_mutex);
}

void tab5_wifi_add_listener(tab5_wifi_cb_t cb, void *arg)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (!s_listeners[i].cb) {
            s_listeners[i].cb = cb;
            s_listeners[i].arg = arg;
            break;
        }
    }
    xSemaphoreGive(s_mutex);
}

void tab5_wifi_remove_listener(tab5_wifi_cb_t cb, void *arg)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (s_listeners[i].cb == cb && s_listeners[i].arg == arg) {
            s_listeners[i].cb = NULL;
        }
    }
    xSemaphoreGive(s_mutex);
}

/* ---- credentials ------------------------------------------------------------ */

static bool load_saved(char *ssid, size_t sl, char *pass, size_t pl)
{
    nvs_handle_t h;
    if (nvs_open("tab5_wifi", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_get_str(h, "ssid", ssid, &sl) == ESP_OK && ssid[0];
    if (ok && nvs_get_str(h, "pass", pass, &pl) != ESP_OK) {
        pass[0] = 0;
    }
    nvs_close(h);
    return ok;
}

static void save_creds(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open("tab5_wifi", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", pass);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "saved network '%s' on the Tab5", ssid);
    }
}

static bool get_creds(char *ssid, size_t sl, char *pass, size_t pl)
{
    if (load_saved(ssid, sl, pass, pl)) {
        return true;
    }
#if defined(TAB5_WIFI_SSID) && defined(TAB5_WIFI_PASSWORD)
    snprintf(ssid, sl, "%s", TAB5_WIFI_SSID);
    snprintf(pass, pl, "%s", TAB5_WIFI_PASSWORD);
    return ssid[0] != 0;
#else
    return false;
#endif
}

bool tab5_wifi_has_credentials(void)
{
    char s[33], p[65];
    return get_creds(s, sizeof(s), p, sizeof(p));
}

esp_err_t tab5_wifi_forget(void)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open("tab5_wifi", NVS_READWRITE, &h), TAG, "nvs");
    nvs_erase_all(h);
    nvs_commit(h);
    nvs_close(h);
    return ESP_OK;
}

/* ---- events ------------------------------------------------------------------ */

static void retry_cb(void *arg)
{
    if (s_want) {
        esp_wifi_connect();
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        xEventGroupSetBits(s_events, BIT_STA_START);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        xEventGroupClearBits(s_events, BIT_CONNECTED);
        if (!s_want) {
            set_state(TAB5_WIFI_OFF);
            return;
        }
        s_tries++;
        ESP_LOGW(TAG, "disconnected (reason %d), attempt %d", d->reason, s_tries);
        /* a new network that keeps rejecting us: most likely a wrong password */
        bool auth = d->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || d->reason == WIFI_REASON_AUTH_FAIL ||
                    d->reason == WIFI_REASON_HANDSHAKE_TIMEOUT || d->reason == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY;
        if (!s_was_connected && (s_tries >= FIRST_TRIES || (auth && s_tries >= 2))) {
            s_want = false;
            set_state(TAB5_WIFI_FAILED);
            xEventGroupSetBits(s_events, BIT_FAILED);
            return;
        }
        set_state(TAB5_WIFI_CONNECTING);
        /* back off: 1 s, 2 s, ... up to 10 s */
        int delay_s = s_tries < 10 ? s_tries : 10;
        esp_timer_start_once(s_retry_timer, (uint64_t)delay_s * 1000000);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        uint16_t n = MAX_SCAN;
        wifi_ap_record_t *rec = calloc(MAX_SCAN, sizeof(wifi_ap_record_t));
        int count = 0;
        if (rec && esp_wifi_scan_get_ap_records(&n, rec) == ESP_OK) {
            for (int i = 0; i < n; i++) {
                if (!rec[i].ssid[0]) {
                    continue;          /* hidden network */
                }
                bool dup = false;      /* same name on several access points: keep the strongest */
                for (int j = 0; j < count; j++) {
                    if (strcmp(s_scan[j].ssid, (char *)rec[i].ssid) == 0) {
                        dup = true;
                    }
                }
                if (dup) {
                    continue;
                }
                snprintf(s_scan[count].ssid, sizeof(s_scan[count].ssid), "%s", (char *)rec[i].ssid);
                s_scan[count].rssi = rec[i].rssi;
                s_scan[count].open = rec[i].authmode == WIFI_AUTH_OPEN;
                count++;
            }
        } else {
            esp_wifi_clear_ap_list();
        }
        free(rec);
        s_scan_count = count;
        s_scanning = false;
        xEventGroupSetBits(s_events, BIT_SCAN_DONE);
        ESP_LOGI(TAG, "scan found %d networks", count);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "connected to '%s', IP " IPSTR, s_ssid, IP2STR(&e->ip_info.ip));
        s_tries = 0;
        s_was_connected = true;
        if (s_save_on_success) {
            save_creds(s_ssid, s_pass);
            s_save_on_success = false;
        }
        sntp_start();                  /* the clock follows the internet whenever online */
        set_state(TAB5_WIFI_CONNECTED);
        xEventGroupSetBits(s_events, BIT_CONNECTED);
    }
}

/* ---- start-up ----------------------------------------------------------------- */

static esp_err_t wifi_start(void)
{
    static SemaphoreHandle_t init_lock;
    if (!init_lock) {
        init_lock = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(init_lock, portMAX_DELAY);
    if (s_started) {
        xSemaphoreGive(init_lock);
        return ESP_OK;
    }
    esp_err_t ret = ESP_OK;
    int64_t t0 = esp_timer_get_time();

    /* 1. power the C6 (an IO-expander pin) and connect to it over SDIO */
    bsp_feature_enable(BSP_FEATURE_WIFI, true);
    if (esp_hosted_init() != 0 || esp_hosted_connect_to_slave() != 0) {
        ESP_LOGE(TAG, "no answer from the ESP32-C6 Wi-Fi chip over SDIO");
        ret = ESP_FAIL;
        goto out;
    }
    esp_hosted_coprocessor_fwver_t ver = { 0 };
    if (esp_hosted_get_coprocessor_fwversion(&ver) == 0) {
        ESP_LOGI(TAG, "ESP32-C6 runs ESP-Hosted firmware %lu.%lu.%lu",
                 (unsigned long)ver.major1, (unsigned long)ver.minor1, (unsigned long)ver.patch1);
        snprintf(s_c6_fw, sizeof(s_c6_fw), "ESP-Hosted %lu.%lu.%lu",
                 (unsigned long)ver.major1, (unsigned long)ver.minor1, (unsigned long)ver.patch1);
    }

    /* 2. the usual ESP-IDF station set-up; esp_wifi_* calls go to the C6 */
    s_events = xEventGroupCreate();
    esp_netif_init();
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        goto out;
    }
    ret = ESP_OK;
    s_netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(s_netif, "tab5");
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_GOTO_ON_ERROR(esp_wifi_init(&cfg), out, TAG, "esp_wifi_init");
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    ESP_GOTO_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), out, TAG, "set_mode");
    ESP_GOTO_ON_ERROR(esp_wifi_start(), out, TAG, "esp_wifi_start");
    /* connecting before the station has started makes the first attempts fail */
    xEventGroupWaitBits(s_events, BIT_STA_START, pdFALSE, pdFALSE, pdMS_TO_TICKS(3000));
    const esp_timer_create_args_t ta = { .callback = retry_cb, .name = "wifi_retry" };
    esp_timer_create(&ta, &s_retry_timer);
    s_started = true;
    ESP_LOGI(TAG, "Wi-Fi ready in %d ms", (int)((esp_timer_get_time() - t0) / 1000));
out:
    xSemaphoreGive(init_lock);
    return ret;
}

static esp_err_t wait_connected(int timeout_ms)
{
    if (timeout_ms <= 0) {
        return s_state == TAB5_WIFI_CONNECTED ? ESP_OK : ESP_ERR_TIMEOUT;
    }
    EventBits_t b = xEventGroupWaitBits(s_events, BIT_CONNECTED | BIT_FAILED, pdFALSE, pdFALSE,
                                        pdMS_TO_TICKS(timeout_ms));
    if (b & BIT_CONNECTED) {
        return ESP_OK;
    }
    return (b & BIT_FAILED) ? ESP_FAIL : ESP_ERR_TIMEOUT;
}

static SemaphoreHandle_t s_connect_lock;
static esp_err_t connect_locked(const char *ssid, const char *password, bool save);

esp_err_t tab5_wifi_connect_to(const char *ssid, const char *password, bool save, int timeout_ms)
{
    ESP_RETURN_ON_ERROR(wifi_start(), TAG, "Wi-Fi start failed");
    xSemaphoreTake(s_connect_lock, portMAX_DELAY);
    esp_err_t ret = connect_locked(ssid, password, save);
    xSemaphoreGive(s_connect_lock);
    return ret == ESP_OK ? wait_connected(timeout_ms) : ret;
}

/* Starts connecting (or notes that we are already on / joining this network). */
static esp_err_t connect_locked(const char *ssid, const char *password, bool save)
{
    if (s_state == TAB5_WIFI_CONNECTED && strcmp(ssid, s_ssid) == 0) {
        if (save) {
            save_creds(ssid, password);
        }
        return ESP_OK;
    }
    if (s_state == TAB5_WIFI_CONNECTING && strcmp(ssid, s_ssid) == 0 && strcmp(password, s_pass) == 0) {
        s_save_on_success |= save;
        return ESP_OK;
    }
    s_want = false;
    esp_timer_stop(s_retry_timer);
    esp_wifi_disconnect();

    wifi_config_t wc = { 0 };
    snprintf((char *)wc.sta.ssid, sizeof(wc.sta.ssid), "%s", ssid);
    snprintf((char *)wc.sta.password, sizeof(wc.sta.password), "%s", password);
    wc.sta.threshold.authmode = password[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wc), TAG, "set_config");

    snprintf(s_ssid, sizeof(s_ssid), "%s", ssid);
    snprintf(s_pass, sizeof(s_pass), "%s", password);
    s_save_on_success = save;
    s_tries = 0;
    s_was_connected = false;
    s_want = true;
    xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_FAILED);
    set_state(TAB5_WIFI_CONNECTING);
    ESP_LOGI(TAG, "connecting to '%s'", ssid);
    esp_wifi_connect();
    return ESP_OK;
}

esp_err_t tab5_wifi_connect(int timeout_ms)
{
    char ssid[33], pass[65];
    if (s_state == TAB5_WIFI_CONNECTED) {
        return ESP_OK;
    }
    if (!get_creds(ssid, sizeof(ssid), pass, sizeof(pass))) {
        ESP_LOGW(TAG, "no Wi-Fi credentials (see wifi_secrets.h.example)");
        return ESP_ERR_NOT_FOUND;
    }
    return tab5_wifi_connect_to(ssid, pass, false, timeout_ms);
}

tab5_wifi_state_t tab5_wifi_state(void)
{
    return s_state;
}

void tab5_wifi_ssid(char *buf, size_t len)
{
    snprintf(buf, len, "%s", s_state == TAB5_WIFI_OFF ? "" : s_ssid);
}

void tab5_wifi_ip(char *buf, size_t len)
{
    esp_netif_ip_info_t ip;
    if (s_state == TAB5_WIFI_CONNECTED && s_netif && esp_netif_get_ip_info(s_netif, &ip) == ESP_OK) {
        snprintf(buf, len, IPSTR, IP2STR(&ip.ip));
    } else if (len) {
        buf[0] = 0;
    }
}

int tab5_wifi_rssi(void)
{
    int rssi = 0;
    if (s_state == TAB5_WIFI_CONNECTED && esp_wifi_sta_get_rssi(&rssi) == ESP_OK) {
        return rssi;
    }
    return 0;
}

/* ---- scan ----------------------------------------------------------------------- */

esp_err_t tab5_wifi_scan_start(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;   /* still starting up (never blocks the caller) */
    }
    if (s_scanning) {
        return ESP_OK;
    }
    if (s_state == TAB5_WIFI_CONNECTING) {
        return ESP_ERR_INVALID_STATE;   /* the radio is busy joining a network */
    }
    s_scanning = true;
    s_scan_count = -1;
    xEventGroupClearBits(s_events, BIT_SCAN_DONE);
    esp_err_t err = esp_wifi_scan_start(NULL, false);
    if (err != ESP_OK) {
        s_scanning = false;
        s_scan_count = 0;
    }
    return err;
}

int tab5_wifi_scan_results(tab5_wifi_ap_t *out, int max)
{
    int n = s_scan_count;
    if (n < 0) {
        return -1;
    }
    n = n < max ? n : max;
    memcpy(out, s_scan, n * sizeof(*out));
    /* strongest first */
    for (int i = 1; i < n; i++) {
        for (int j = i; j > 0 && out[j].rssi > out[j - 1].rssi; j--) {
            tab5_wifi_ap_t t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    }
    return n;
}

int tab5_wifi_scan(tab5_wifi_ap_t *out, int max)
{
    if (wifi_start() != ESP_OK || tab5_wifi_scan_start() != ESP_OK) {
        return -1;
    }
    xEventGroupWaitBits(s_events, BIT_SCAN_DONE, pdFALSE, pdFALSE, pdMS_TO_TICKS(10000));
    return tab5_wifi_scan_results(out, max);
}

/* ---- time ------------------------------------------------------------------------ */

static volatile bool s_synced;

static void on_sntp_sync(struct timeval *tv)
{
    s_synced = true;
    ESP_LOGI(TAG, "clock set from the internet (SNTP)");
    tab5_rtc_save_system_time();
}

static void sntp_start(void)
{
    if (!s_sntp_started) {
        esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        cfg.sync_cb = on_sntp_sync;
        if (esp_netif_sntp_init(&cfg) == ESP_OK) {
            s_sntp_started = true;
        }
    }
}

esp_err_t tab5_time_sync(int timeout_ms)
{
    if (s_synced) {
        return ESP_OK;
    }
    if (s_state != TAB5_WIFI_CONNECTED) {
        return ESP_ERR_INVALID_STATE;
    }
    sntp_start();
    int64_t end = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (!s_synced && esp_timer_get_time() < end) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return s_synced ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool tab5_time_synced(void)
{
    return s_synced;
}

/* ---- HTTP -------------------------------------------------------------------------- */

int tab5_http_get(const char *url, char *buf, size_t len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return -1;
    }
    int status = -1;
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GET %s: %s", url, esp_err_to_name(err));
    } else {
        esp_http_client_fetch_headers(c);
        int total = 0, n;
        while (len > 1 && (n = esp_http_client_read(c, buf + total, len - 1 - total)) > 0) {
            total += n;
            if (total >= (int)len - 1) {
                break;
            }
        }
        if (len) {
            buf[total] = 0;
        }
        status = esp_http_client_get_status_code(c);
    }
    esp_http_client_cleanup(c);
    return status;
}

/* ---- remote commands (tools/tab5.py wifi ...) -------------------------------------- */

static void cmd_wifi(const char *args_in)
{
    char args[200];
    snprintf(args, sizeof(args), "%s", args_in);
    char *argv[4];
    int argc = tab5_remote_split(args, argv, 4);
    const char *sub = argc ? argv[0] : "status";

    if (strcmp(sub, "set") == 0 && argc >= 2) {
        esp_err_t err = tab5_wifi_connect_to(argv[1], argc >= 3 ? argv[2] : "", true, 20000);
        tab5_remote_reply("connect '%s': %s", argv[1], err == ESP_OK ? "ok, saved" : esp_err_to_name(err));
    } else if (strcmp(sub, "connect") == 0) {
        esp_err_t err = tab5_wifi_connect(20000);
        tab5_remote_reply("connect: %s", esp_err_to_name(err));
    } else if (strcmp(sub, "forget") == 0) {
        tab5_wifi_forget();
        tab5_remote_reply("forgot saved network");
    } else if (strcmp(sub, "scan") == 0) {
        tab5_wifi_ap_t *aps = calloc(MAX_SCAN, sizeof(*aps));
        int n = aps ? tab5_wifi_scan(aps, MAX_SCAN) : -1;
        for (int i = 0; i < n; i++) {
            tab5_remote_reply("%4d dBm  %s%s", aps[i].rssi, aps[i].ssid, aps[i].open ? "  (open)" : "");
        }
        if (n < 0) {
            tab5_remote_reply("error scan failed (busy connecting?)");
        }
        free(aps);
    } else if (strcmp(sub, "test") == 0) {
        if (tab5_wifi_connect(20000) != ESP_OK) {
            tab5_remote_reply("error not connected");
            return;
        }
        int64_t t0 = esp_timer_get_time();
        esp_err_t err = tab5_time_sync(15000);
        tab5_remote_reply("ntp: %s (%d ms)", err == ESP_OK ? "ok" : esp_err_to_name(err),
                          (int)((esp_timer_get_time() - t0) / 1000));
        char *body = malloc(512);
        t0 = esp_timer_get_time();
        int st = body ? tab5_http_get("https://example.com/", body, 512) : -1;
        tab5_remote_reply("https GET https://example.com/: status %d (%d ms)", st,
                          (int)((esp_timer_get_time() - t0) / 1000));
        free(body);
    } else {
        char ssid[33], ip[16];
        tab5_wifi_ssid(ssid, sizeof(ssid));
        tab5_wifi_ip(ip, sizeof(ip));
        tab5_remote_reply("state %s", tab5_wifi_state_name(s_state));
        tab5_remote_reply("ssid %s", ssid);
        tab5_remote_reply("ip %s", ip);
        tab5_remote_reply("rssi %d", tab5_wifi_rssi());
        tab5_remote_reply("saved_credentials %s", tab5_wifi_has_credentials() ? "yes" : "no");
        tab5_remote_reply("time_valid %s", tab5_time_valid() ? "yes" : "no");
    }
}

/* Runs once in the background after boot: start the radio (so scanning and
 * connecting from the UI never wait for it), then join the known network. */
static void autoconnect(void)
{
    if (wifi_start() != ESP_OK) {
        return;
    }
#if CONFIG_TAB5_WIFI_AUTOCONNECT
    if (tab5_wifi_has_credentials()) {
        tab5_wifi_connect(0);
    }
#endif
}

__attribute__((constructor)) static void tab5_wifi_register(void)
{
    s_mutex = xSemaphoreCreateMutex();
    s_connect_lock = xSemaphoreCreateMutex();
    tab5_remote_add_command("wifi", "status | scan | set SSID [PASS] | connect | forget | test", cmd_wifi);
    tab5_app_on_start(autoconnect);
}
