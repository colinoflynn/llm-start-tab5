/*
 * web_remote: the Tab5 is a little web server you can script.
 *
 * While this demo is open, the Tab5 serves on your local network:
 *   GET  /              a web page (page.html, compiled in) for a phone or PC
 *   GET  /api/state     live values as JSON: uptime, free memory, Wi-Fi signal,
 *                       motion sensor, the text/colour shown, button counters
 *   POST /api/message   {"text": "...", "color": "#rrggbb"} (both optional)
 *   POST /api/press     press the big button on the Tab5's screen
 *
 * How the pieces talk: the web server runs in its own task and must not touch
 * LVGL. Its handlers only change the `shared` struct (under a mutex) and bump a
 * counter; an lv_timer (which runs inside LVGL) notices and updates the screen.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "tab5.h"
#include "tab5_wifi.h"
#include "tab5_net.h"
#include "tab5_imu.h"

static const char *TAG = "web_remote";

extern const char page_html_start[] asm("_binary_page_html_start");
extern const char page_html_end[] asm("_binary_page_html_end");

static struct {
    lv_obj_t *screen, *url, *hint, *curl, *qr, *msg, *live, *btn, *btn_label;
    lv_timer_t *timer;
    httpd_handle_t server;
    SemaphoreHandle_t mutex;
    bool imu_on;
    char shown_ip[16];
    unsigned shown_version;
    int64_t press_until;       /* show the button as pressed until this time (us) */
    /* written by the web server task, read by the timer: protected by mutex */
    struct {
        char text[128];
        uint32_t color;
        unsigned version;      /* +1 on every change from the web */
        int web_presses, tablet_presses;
        bool press_pending;
    } shared;
} s;

/* ---- live values, as JSON (used by GET /api/state) -------------------------------- */

static void add_sensor_values(cJSON *sensors)
{
    /* SENSOR HOOK: add more readings here and they appear on the web page and in
     * /api/state automatically, e.g. cJSON_AddNumberToObject(sensors, "temperature_c", t);
     * Today: the motion sensor (common/tab5_imu). */
    tab5_imu_sample_t m;
    if (s.imu_on && tab5_imu_read(&m)) {
        cJSON_AddNumberToObject(sensors, "tilt_x", roundf(m.tilt_x * 1000) / 1000);
        cJSON_AddNumberToObject(sensors, "tilt_y", roundf(m.tilt_y * 1000) / 1000);
        cJSON_AddNumberToObject(sensors, "accel_z_g", roundf(m.az * 1000) / 1000);
    }
}

static cJSON *state_json(void)
{
    cJSON *j = cJSON_CreateObject();
    char ip[16], color[8];
    tab5_wifi_ip(ip, sizeof(ip));
    cJSON_AddNumberToObject(j, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(j, "free_internal", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(j, "free_psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(j, "rssi", tab5_wifi_rssi());
    cJSON_AddStringToObject(j, "ip", ip);
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    snprintf(color, sizeof(color), "#%06lx", (unsigned long)s.shared.color);
    cJSON_AddStringToObject(j, "text", s.shared.text);
    cJSON_AddStringToObject(j, "color", color);
    cJSON_AddNumberToObject(j, "web_presses", s.shared.web_presses);
    cJSON_AddNumberToObject(j, "tablet_presses", s.shared.tablet_presses);
    xSemaphoreGive(s.mutex);
    add_sensor_values(cJSON_AddObjectToObject(j, "sensors"));
    return j;
}

/* ---- web server handlers (run in the server task: no LVGL here) ------------------- */

static esp_err_t get_page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, page_html_start, page_html_end - page_html_start);
}

static esp_err_t get_state(httpd_req_t *req)
{
    cJSON *j = state_json();
    esp_err_t err = tab5_net_send_json(req, j);
    cJSON_Delete(j);
    return err;
}

static bool parse_color(const char *t, uint32_t *out)
{
    if (t[0] == '#') t++;
    char *end;
    unsigned long v = strtoul(t, &end, 16);
    if (end - t != 6 || *end) return false;
    *out = v;
    return true;
}

static esp_err_t post_message(httpd_req_t *req)
{
    char *body = tab5_net_read_body(req, 2048);
    if (!body) return ESP_FAIL;
    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!cJSON_IsObject(j)) {
        cJSON_Delete(j);
        return tab5_net_send_error(req, "400 Bad Request", "send a JSON object like {\"text\":\"Hi\",\"color\":\"#336699\"}");
    }
    const cJSON *text = cJSON_GetObjectItem(j, "text");
    const cJSON *color = cJSON_GetObjectItem(j, "color");
    uint32_t c = 0;
    if (cJSON_IsString(color) && !parse_color(color->valuestring, &c)) {
        cJSON_Delete(j);
        return tab5_net_send_error(req, "400 Bad Request", "color must look like \"#336699\"");
    }
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    if (cJSON_IsString(text)) snprintf(s.shared.text, sizeof(s.shared.text), "%s", text->valuestring);
    if (cJSON_IsString(color)) s.shared.color = c;
    s.shared.version++;
    xSemaphoreGive(s.mutex);
    ESP_LOGI(TAG, "message from the web: '%s'", cJSON_IsString(text) ? text->valuestring : "");
    cJSON_Delete(j);
    return get_state(req);
}

static esp_err_t post_press(httpd_req_t *req)
{
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    s.shared.web_presses++;
    s.shared.press_pending = true;
    xSemaphoreGive(s.mutex);
    ESP_LOGI(TAG, "button pressed from the web");
    return get_state(req);
}

static esp_err_t options_cors(httpd_req_t *req)
{
    /* lets a web page served from somewhere else call this API (browser "CORS" check) */
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static void start_server(void)
{
    s.server = tab5_net_server_start(80, 8, false);
    if (!s.server) return;
    const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = get_page },
        { .uri = "/api/state", .method = HTTP_GET, .handler = get_state },
        { .uri = "/api/message", .method = HTTP_POST, .handler = post_message },
        { .uri = "/api/press", .method = HTTP_POST, .handler = post_press },
        { .uri = "/api/*", .method = HTTP_OPTIONS, .handler = options_cors },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s.server, &uris[i]);
    }
}

/* ---- the screen (LVGL: timer and event callbacks, lock held) ---------------------- */

static void tablet_button(lv_event_t *e)
{
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    s.shared.tablet_presses++;
    xSemaphoreGive(s.mutex);
}

static void tick(lv_timer_t *t)
{
    /* address + QR code, when the IP address changes */
    char ip[16];
    tab5_wifi_ip(ip, sizeof(ip));
    if (strcmp(ip, s.shown_ip) != 0) {
        snprintf(s.shown_ip, sizeof(s.shown_ip), "%s", ip);
        if (ip[0] && !s.server) {
            start_server();                     /* only once the network is up (see tab5_net.h) */
        }
        if (ip[0]) {
            char url[40];
            snprintf(url, sizeof(url), "http://%s", ip);
            lv_label_set_text(s.url, url);
            lv_label_set_text(s.hint, s.server ? "Open this address in a browser on the same network:"
                                               : "Web server failed to start (see log)");
#if LV_USE_QRCODE
            lv_label_set_text_fmt(s.curl, "From a terminal:\ncurl %s/api/state\ncurl -X POST %s/api/message -d '{\"text\":\"Hi\"}'",
                                  url, url);
            lv_qrcode_update(s.qr, url, strlen(url));
            lv_obj_remove_flag(s.qr, LV_OBJ_FLAG_HIDDEN);
#endif
        } else {
            lv_label_set_text(s.url, "no Wi-Fi yet");
            lv_label_set_text(s.curl, "");
            lv_label_set_text(s.hint, tab5_wifi_has_credentials() ? "Connecting to Wi-Fi..."
                                      : "Set up Wi-Fi first (Wi-Fi Clock demo, or tools/tab5.py wifi set)");
            lv_obj_add_flag(s.qr, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* text, colour and button presses from the web */
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    bool changed = s.shared.version != s.shown_version;
    s.shown_version = s.shared.version;
    char text[128];
    snprintf(text, sizeof(text), "%s", s.shared.text);
    uint32_t color = s.shared.color;
    bool press = s.shared.press_pending;
    s.shared.press_pending = false;
    int wp = s.shared.web_presses, tp = s.shared.tablet_presses;
    xSemaphoreGive(s.mutex);

    if (changed) {
        lv_obj_set_style_bg_color(s.screen, lv_color_hex(color), 0);
        /* dark text on light colours, light text on dark ones */
        int lum = ((color >> 16 & 0xff) * 299 + (color >> 8 & 0xff) * 587 + (color & 0xff) * 114) / 1000;
        lv_color_t fg = lum > 140 ? lv_color_black() : lv_color_white();
        lv_obj_set_style_text_color(s.screen, fg, 0);
        lv_label_set_text(s.msg, text);
    }
    int64_t now = esp_timer_get_time();
    if (press) {
        s.press_until = now + 400000;
        lv_obj_add_state(s.btn, LV_STATE_PRESSED);
    } else if (s.press_until && now > s.press_until) {
        s.press_until = 0;
        lv_obj_remove_state(s.btn, LV_STATE_PRESSED);
    }
    lv_label_set_text_fmt(s.btn_label, "Tablet button\nweb: %d   here: %d", wp, tp);

    /* live values (the same numbers the web page shows) */
    int64_t up = now / 1000000;
    lv_label_set_text_fmt(s.live, "Up %d:%02d:%02d   RAM %u KB   PSRAM %u MB   Wi-Fi %d dBm",
                          (int)(up / 3600), (int)(up / 60 % 60), (int)(up % 60),
                          (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                          (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >> 20), tab5_wifi_rssi());
}

static void web_remote_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.screen = screen;
    s.mutex = xSemaphoreCreateMutex();
    snprintf(s.shared.text, sizeof(s.shared.text), "Hello! Change me from your phone.");
    s.shared.color = 0x1c2733;
    s.shared.version = 1;
    s.imu_on = tab5_imu_start(20) == ESP_OK;

    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);

    s.hint = lv_label_create(screen);
    lv_obj_set_style_text_font(s.hint, &lv_font_montserrat_24, 0);
    lv_label_set_text(s.hint, "");
    lv_obj_align(s.hint, LV_ALIGN_TOP_MID, 0, 24);
    s.url = lv_label_create(screen);
    lv_obj_set_style_text_font(s.url, &lv_font_montserrat_48, 0);
    lv_label_set_text(s.url, "");
    lv_obj_align(s.url, LV_ALIGN_TOP_MID, 0, 64);

#if LV_USE_QRCODE
    s.qr = lv_qrcode_create(screen);
    lv_qrcode_set_size(s.qr, 260);
    lv_qrcode_set_dark_color(s.qr, lv_color_black());
    lv_qrcode_set_light_color(s.qr, lv_color_white());
    lv_qrcode_set_quiet_zone(s.qr, true);
#else
    s.qr = lv_obj_create(screen);               /* QR codes need CONFIG_LV_USE_QRCODE=y */
    lv_obj_set_size(s.qr, 1, 1);
#endif
    lv_obj_align(s.qr, LV_ALIGN_TOP_MID, 0, 140);
    lv_obj_add_flag(s.qr, LV_OBJ_FLAG_HIDDEN);

    s.msg = lv_label_create(screen);
    lv_obj_set_style_text_font(s.msg, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_align(s.msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s.msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s.msg, 660);
    lv_label_set_text(s.msg, "");
    lv_obj_align(s.msg, LV_ALIGN_TOP_MID, 0, 440);

    s.curl = lv_label_create(screen);
    lv_obj_set_style_text_font(s.curl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_opa(s.curl, LV_OPA_70, 0);
    lv_label_set_text(s.curl, "");
    lv_obj_align(s.curl, LV_ALIGN_TOP_LEFT, 30, H - 470);

    s.btn = lv_button_create(screen);
    lv_obj_set_size(s.btn, 440, 180);
    lv_obj_align(s.btn, LV_ALIGN_TOP_MID, 0, H - 330);
    lv_obj_set_style_bg_color(s.btn, lv_color_hex(0xff9800), 0);
    lv_obj_set_style_bg_color(s.btn, lv_color_hex(0xb35c00), LV_STATE_PRESSED);
    lv_obj_set_style_transform_scale(s.btn, 230, LV_STATE_PRESSED);
    lv_obj_set_style_transform_pivot_x(s.btn, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(s.btn, lv_pct(50), 0);
    lv_obj_add_event_cb(s.btn, tablet_button, LV_EVENT_CLICKED, NULL);
    s.btn_label = lv_label_create(s.btn);
    lv_obj_set_style_text_font(s.btn_label, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_align(s.btn_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s.btn_label, lv_color_black(), 0);
    lv_obj_center(s.btn_label);

    s.live = lv_label_create(screen);
    lv_obj_set_style_text_font(s.live, &lv_font_montserrat_20, 0);
    lv_label_set_text(s.live, "");
    lv_obj_align(s.live, LV_ALIGN_BOTTOM_MID, 0, -40);

    s.shown_ip[0] = 1;                          /* force the first address update */
    s.timer = lv_timer_create(tick, 100, NULL);
    tick(NULL);
}

static void web_remote_stop(void)
{
    /* the timer first: it starts the server (tick), so it must be gone before
     * the server is stopped, or a late tick could start one nobody stops */
    tab5_lock(-1);
    lv_timer_delete(s.timer);
    s.timer = NULL;
    tab5_unlock();
    if (s.server) {
        tab5_net_server_stop(s.server);         /* waits for running requests to finish */
        s.server = NULL;
    }
    if (s.imu_on) {
        tab5_imu_stop();
    }
    vSemaphoreDelete(s.mutex);
    s.mutex = NULL;
}

TAB5_DEMO(web_remote,
          .title = "Web Remote",
          .description = "The Tab5 serves a web page and JSON API: script it from your PC.",
          .icon = LV_SYMBOL_UPLOAD,
          .order = 320,
          .group = "Internet",
          .start = web_remote_start,
          .stop = web_remote_stop);
