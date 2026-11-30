/*
 * weather: fetch a forecast as JSON from the internet and show it.
 *
 *   1. build a URL for Open-Meteo (free, no account or key needed)
 *   2. GET it (tab5_net_get_json: HTTPS + parse with cJSON)
 *   3. pick the fields out (tab5_json_number / tab5_json_text with a path)
 *   4. show them, with weather icons drawn from simple shapes
 *
 * The location is picked from a short city list or typed as latitude/longitude
 * and saved on the Tab5 (NVS). The forecast refreshes every 15 minutes, or when
 * you press Refresh. Network work runs in our own task, never in LVGL callbacks.
 *
 * Weather data by Open-Meteo.com (CC BY 4.0).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "nvs.h"
#include "tab5.h"
#include "tab5_wifi.h"
#include "tab5_net.h"

static const char *TAG = "weather";

#define DAYS 5
#define REFRESH_MS (15 * 60 * 1000)

typedef struct { const char *name; double lat, lon; } city_t;
static const city_t CITIES[] = {
    { "Berlin", 52.52, 13.41 },
    { "London", 51.51, -0.13 },
    { "Paris", 48.85, 2.35 },
    { "Zurich", 47.37, 8.55 },
    { "New York", 40.71, -74.01 },
    { "San Francisco", 37.77, -122.42 },
    { "Tokyo", 35.68, 139.69 },
    { "Sydney", -33.87, 151.21 },
};
#define NCITIES ((int)(sizeof(CITIES) / sizeof(CITIES[0])))
#define CUSTOM NCITIES          /* last dropdown entry: "Custom: type lat/lon" */

/* What we keep from one forecast (filled by the task, shown by show()). */
typedef struct {
    bool ok;
    char error[64];
    double temp, feels, wind, humidity;
    int code;
    bool is_day;
    char time[24];
    struct { char date[12]; int code; double tmax, tmin, rain; } day[DAYS];
} forecast_t;

static struct {
    lv_obj_t *screen, *dd, *status, *cur_icon, *cur_temp, *cur_desc, *cur_more;
    lv_obj_t *day_row[DAYS], *day_icon[DAYS], *day_name[DAYS], *day_temp[DAYS], *day_desc[DAYS];
    lv_obj_t *custom_box, *ta_lat, *ta_lon, *kb, *wifi_box;
    int city;                  /* dropdown index */
    double lat, lon;           /* chosen location */
    char place[32];
    TaskHandle_t task;
    SemaphoreHandle_t done;
    volatile bool stop;
    forecast_t fc;             /* last result (the task's copy) */
} s;

/* ---- WMO weather codes (what Open-Meteo returns in weather_code) ------------------ */

typedef enum { IC_SUN, IC_PARTLY, IC_CLOUD, IC_FOG, IC_DRIZZLE, IC_RAIN, IC_SNOW, IC_THUNDER } icon_t;

static icon_t icon_of(int code)
{
    if (code == 0) return IC_SUN;
    if (code <= 2) return IC_PARTLY;
    if (code == 3) return IC_CLOUD;
    if (code == 45 || code == 48) return IC_FOG;
    if (code >= 51 && code <= 57) return IC_DRIZZLE;
    if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return IC_RAIN;
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return IC_SNOW;
    if (code >= 95) return IC_THUNDER;
    return IC_CLOUD;
}

static const char *describe(int code)
{
    switch (code) {
    case 0: return "Clear sky";
    case 1: return "Mainly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing drizzle";
    case 61: case 63: return "Rain";
    case 65: return "Heavy rain";
    case 66: case 67: return "Freezing rain";
    case 71: case 73: case 75: case 77: return "Snow";
    case 80: case 81: case 82: return "Rain showers";
    case 85: case 86: return "Snow showers";
    case 95: return "Thunderstorm";
    case 96: case 99: return "Thunderstorm, hail";
    default: return "?";
    }
}

/* ---- drawn icons: circles and rounded boxes, no image files ------------------------ */

static lv_obj_t *blob(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color, int radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static void sun(lv_obj_t *p, int x, int y, int d, bool night)
{
    lv_obj_t *o = blob(p, x, y, d, d, night ? 0xdde3ea : 0xffc93c, LV_RADIUS_CIRCLE);
    lv_obj_set_style_shadow_width(o, d / 3, 0);
    lv_obj_set_style_shadow_color(o, lv_color_hex(night ? 0x8899aa : 0xffa000), 0);
    lv_obj_set_style_shadow_opa(o, LV_OPA_60, 0);
    if (night) {                      /* a crescent: cover part of the moon with background */
        blob(p, x + d / 3, y - d / 8, d, d, 0x1c2733, LV_RADIUS_CIRCLE);
    }
}

static void cloud(lv_obj_t *p, int x, int y, int w, uint32_t color)
{
    int h = w * 55 / 100;
    blob(p, x + w * 10 / 100, y + h * 40 / 100, w * 80 / 100, h * 60 / 100, color, h);
    blob(p, x + w * 18 / 100, y + h * 22 / 100, w * 36 / 100, w * 36 / 100, color, LV_RADIUS_CIRCLE);
    blob(p, x + w * 38 / 100, y, w * 46 / 100, w * 46 / 100, color, LV_RADIUS_CIRCLE);
}

/* Fill an empty `size` x `size` container with the icon for a weather code. */
static void draw_icon(lv_obj_t *box, int code, bool is_day)
{
    lv_obj_clean(box);
    int sz = lv_obj_get_width(box);
    icon_t ic = icon_of(code);
    int cw = sz * 80 / 100, cx = sz * 10 / 100, cy = sz * 20 / 100;
    uint32_t grey = ic == IC_THUNDER || ic == IC_RAIN ? 0x9aa5b1 : 0xd6dde5;
    switch (ic) {
    case IC_SUN:
        sun(box, sz / 5, sz / 5, sz * 3 / 5, !is_day);
        break;
    case IC_PARTLY:
        sun(box, sz * 38 / 100, sz * 8 / 100, sz * 50 / 100, !is_day);
        cloud(box, sz * 5 / 100, sz * 35 / 100, sz * 75 / 100, grey);
        break;
    case IC_FOG:
        for (int i = 0; i < 4; i++) {
            blob(box, sz / 8 + (i % 2) * sz / 12, sz / 5 + i * sz / 6, sz * 2 / 3, sz / 12, 0xb8c2cc, sz / 24);
        }
        break;
    default:
        cloud(box, cx, cy - sz / 10, cw, grey);
        break;
    }
    int by = cy - sz / 10 + cw * 55 / 100 + sz / 20;     /* below the cloud */
    if (ic == IC_RAIN || ic == IC_DRIZZLE) {
        int n = ic == IC_RAIN ? 4 : 3;
        for (int i = 0; i < n; i++) {
            blob(box, sz / 5 + i * sz * 3 / 5 / n, by + (i % 2) * sz / 12, sz / 16, sz / (ic == IC_RAIN ? 6 : 10),
                 0x4aa3ff, sz / 32);
        }
    } else if (ic == IC_SNOW) {
        for (int i = 0; i < 4; i++) {
            blob(box, sz / 5 + i * sz * 3 / 20, by + (i % 2) * sz / 10, sz / 10, sz / 10, 0xffffff, LV_RADIUS_CIRCLE);
        }
    } else if (ic == IC_THUNDER) {
        lv_obj_t *bolt = lv_label_create(box);                  /* the font has a lightning symbol */
        lv_label_set_text(bolt, LV_SYMBOL_CHARGE);
        lv_obj_set_style_text_font(bolt, sz >= 120 ? &lv_font_montserrat_48 : &lv_font_montserrat_28, 0);
        lv_obj_set_style_text_color(bolt, lv_color_hex(0xffd400), 0);
        lv_obj_set_pos(bolt, sz * 40 / 100, by - sz / 20);
    }
}

/* ---- showing a forecast (display lock held) ---------------------------------------- */

static void day_name(const char *date, char *buf, size_t len, int i)
{
    if (i == 0) { snprintf(buf, len, "Today"); return; }
    struct tm tm = { 0 };
    if (sscanf(date, "%d-%d-%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday) == 3) {
        tm.tm_year -= 1900;
        tm.tm_mon -= 1;
        tm.tm_hour = 12;
        time_t t = mktime(&tm);
        localtime_r(&t, &tm);
        strftime(buf, len, "%a %d", &tm);
    } else {
        snprintf(buf, len, "%s", date);
    }
}

/* Rounded temperature without "-0" */
static int deg(double v)
{
    return isnan(v) ? 0 : (int)lround(v);   /* (int) of -0.0 is plain 0 */
}

static void show(const forecast_t *f)
{
    if (!f->ok) {
        lv_label_set_text_fmt(s.status, "%s", f->error);
        return;
    }
    draw_icon(s.cur_icon, f->code, f->is_day);
    lv_label_set_text_fmt(s.cur_temp, "%d°", deg(f->temp));
    lv_label_set_text_fmt(s.cur_desc, "%s\nin %s", describe(f->code), s.place);
    lv_label_set_text_fmt(s.cur_more, "Feels like %d°   Wind %.0f km/h   Humidity %.0f%%",
                          deg(f->feels), f->wind, f->humidity);
    for (int i = 0; i < DAYS; i++) {
        char name[16];
        day_name(f->day[i].date, name, sizeof(name), i);
        lv_label_set_text(s.day_name[i], name);
        draw_icon(s.day_icon[i], f->day[i].code, true);
        lv_label_set_text_fmt(s.day_temp[i], "%d° / %d°", deg(f->day[i].tmax), deg(f->day[i].tmin));
        if (f->day[i].rain >= 0.5) {
            lv_label_set_text_fmt(s.day_desc[i], "%s, %.0f mm", describe(f->day[i].code), f->day[i].rain);
        } else {
            lv_label_set_text(s.day_desc[i], describe(f->day[i].code));
        }
    }
    const char *t = strchr(f->time, 'T');
    lv_label_set_text_fmt(s.status, "Updated %s (local time there)  -  data: Open-Meteo.com", t ? t + 1 : f->time);
}

/* ---- the network task --------------------------------------------------------------- */

static void fetch(forecast_t *f, double lat, double lon)
{
    memset(f, 0, sizeof(*f));
    char url[400];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m,is_day"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_sum"
             "&timezone=auto&forecast_days=%d", lat, lon, DAYS);
    int status;
    cJSON *j = tab5_net_get_json(url, NULL, &status);
    if (!j) {
        snprintf(f->error, sizeof(f->error), status < 0 ? "Network error (is Wi-Fi up?)" : "Server said HTTP %d", status);
        return;
    }
    /* The reply looks like {"current":{"temperature_2m":3.1,...},"daily":{"weather_code":[3,61,...],...}} */
    f->temp = tab5_json_number(j, "current.temperature_2m", NAN);
    f->feels = tab5_json_number(j, "current.apparent_temperature", NAN);
    f->humidity = tab5_json_number(j, "current.relative_humidity_2m", NAN);
    f->wind = tab5_json_number(j, "current.wind_speed_10m", NAN);
    f->code = tab5_json_number(j, "current.weather_code", -1);
    f->is_day = tab5_json_number(j, "current.is_day", 1) != 0;
    tab5_json_text(j, "current.time", f->time, sizeof(f->time));
    for (int i = 0; i < DAYS; i++) {
        char p[48];
        snprintf(p, sizeof(p), "daily.time[%d]", i);
        tab5_json_text(j, p, f->day[i].date, sizeof(f->day[i].date));
        snprintf(p, sizeof(p), "daily.weather_code[%d]", i);
        f->day[i].code = tab5_json_number(j, p, -1);
        snprintf(p, sizeof(p), "daily.temperature_2m_max[%d]", i);
        f->day[i].tmax = tab5_json_number(j, p, NAN);
        snprintf(p, sizeof(p), "daily.temperature_2m_min[%d]", i);
        f->day[i].tmin = tab5_json_number(j, p, NAN);
        snprintf(p, sizeof(p), "daily.precipitation_sum[%d]", i);
        f->day[i].rain = tab5_json_number(j, p, 0);
    }
    cJSON_Delete(j);
    f->ok = !isnan(f->temp);
    if (!f->ok) {
        snprintf(f->error, sizeof(f->error), "Unexpected reply (no temperature)");
    }
}

static void set_status(const char *text)
{
    tab5_lock(-1);
    if (!s.stop) {
        lv_label_set_text(s.status, text);
    }
    tab5_unlock();
}

static void weather_task(void *arg)
{
    while (!s.stop) {
        if (tab5_wifi_state() != TAB5_WIFI_CONNECTED) {
            set_status(tab5_wifi_has_credentials() ? "Connecting to Wi-Fi..."
                                                   : "No Wi-Fi yet: tap the Wi-Fi button (top right)");
            tab5_wifi_connect(15000);
            if (tab5_wifi_state() != TAB5_WIFI_CONNECTED) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
                continue;
            }
        }
        tab5_lock(-1);
        double lat = s.lat, lon = s.lon;
        if (!s.stop) {
            lv_label_set_text_fmt(s.status, "Fetching the forecast for %s...", s.place);
        }
        tab5_unlock();

        fetch(&s.fc, lat, lon);
        ESP_LOGI(TAG, "forecast %.2f,%.2f: %s temp %.1f code %d", lat, lon, s.fc.ok ? "ok" : s.fc.error,
                 s.fc.temp, s.fc.code);

        tab5_lock(-1);
        if (!s.stop) {
            show(&s.fc);
        }
        tab5_unlock();
        /* sleep until the next refresh, or until someone presses Refresh / changes city */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(s.fc.ok ? REFRESH_MS : 30000));
    }
    xSemaphoreGive(s.done);
    vTaskSuspend(NULL);                        /* stop() deletes us */
}

static void refresh_now(void)
{
    if (s.task) {
        xTaskNotifyGive(s.task);
    }
}

/* ---- location choice, saved in NVS ----------------------------------------------- */

static void save_location(void)
{
    nvs_handle_t h;
    if (nvs_open("weather", NVS_READWRITE, &h) == ESP_OK) {
        char buf[48];
        nvs_set_i32(h, "city", s.city);
        snprintf(buf, sizeof(buf), "%.4f,%.4f", s.lat, s.lon);
        nvs_set_str(h, "latlon", buf);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void load_location(void)
{
    s.city = 0;
    s.lat = CITIES[0].lat;
    s.lon = CITIES[0].lon;
    nvs_handle_t h;
    if (nvs_open("weather", NVS_READONLY, &h) == ESP_OK) {
        int32_t c = 0;
        char buf[48];
        size_t n = sizeof(buf);
        if (nvs_get_i32(h, "city", &c) == ESP_OK && c >= 0 && c <= CUSTOM) {
            s.city = c;
        }
        if (s.city == CUSTOM && nvs_get_str(h, "latlon", buf, &n) == ESP_OK) {
            sscanf(buf, "%lf,%lf", &s.lat, &s.lon);
        } else if (s.city < NCITIES) {
            s.lat = CITIES[s.city].lat;
            s.lon = CITIES[s.city].lon;
        }
        nvs_close(h);
    }
    if (s.city < NCITIES) {
        snprintf(s.place, sizeof(s.place), "%s", CITIES[s.city].name);
    } else {
        snprintf(s.place, sizeof(s.place), "%.2f, %.2f", s.lat, s.lon);
    }
}

static void city_changed(lv_event_t *e)
{
    int i = lv_dropdown_get_selected(s.dd);
    if (i == CUSTOM) {
        lv_obj_remove_flag(s.custom_box, LV_OBJ_FLAG_HIDDEN);
        lv_textarea_set_text(s.ta_lat, "");
        lv_textarea_set_text(s.ta_lon, "");
        lv_keyboard_set_textarea(s.kb, s.ta_lat);
        return;
    }
    s.city = i;
    s.lat = CITIES[i].lat;
    s.lon = CITIES[i].lon;
    snprintf(s.place, sizeof(s.place), "%s", CITIES[i].name);
    save_location();
    refresh_now();
}

static void custom_ok(lv_event_t *e)
{
    double lat = atof(lv_textarea_get_text(s.ta_lat));
    double lon = atof(lv_textarea_get_text(s.ta_lon));
    if (lat < -90 || lat > 90 || lon < -180 || lon > 180 || !*lv_textarea_get_text(s.ta_lat)) {
        lv_label_set_text(s.status, "Latitude must be -90..90 and longitude -180..180");
        return;
    }
    s.city = CUSTOM;
    s.lat = lat;
    s.lon = lon;
    snprintf(s.place, sizeof(s.place), "%.2f, %.2f", lat, lon);
    save_location();
    lv_obj_add_flag(s.custom_box, LV_OBJ_FLAG_HIDDEN);
    refresh_now();
}

static void custom_cancel(lv_event_t *e)
{
    lv_obj_add_flag(s.custom_box, LV_OBJ_FLAG_HIDDEN);
    lv_dropdown_set_selected(s.dd, s.city);
}

static void ta_focused(lv_event_t *e)
{
    lv_keyboard_set_textarea(s.kb, lv_event_get_target(e));
}

static void refresh_clicked(lv_event_t *e) { refresh_now(); }

static void wifi_clicked(lv_event_t *e)
{
    if (s.wifi_box) {
        lv_obj_delete(s.wifi_box);
        s.wifi_box = NULL;
        refresh_now();
        return;
    }
    s.wifi_box = lv_obj_create(s.screen);
    lv_obj_set_size(s.wifi_box, lv_pct(100), lv_obj_get_height(s.screen) - 110);
    lv_obj_align(s.wifi_box, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(s.wifi_box, 0, 0);
    tab5_wifi_picker_create(s.wifi_box);
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_height(b, 70);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, "");
    return l;
}

static lv_obj_t *icon_box(lv_obj_t *parent, int size)
{
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, size, size);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return b;
}

static void weather_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.screen = screen;
    load_location();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x1c2733), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);

    /* top row: city list, Refresh, Wi-Fi */
    s.dd = lv_dropdown_create(screen);
    lv_obj_set_size(s.dd, 360, 70);
    lv_obj_align(s.dd, LV_ALIGN_TOP_LEFT, 20, 20);
    lv_dropdown_clear_options(s.dd);
    for (int i = 0; i < NCITIES; i++) {
        lv_dropdown_add_option(s.dd, CITIES[i].name, LV_DROPDOWN_POS_LAST);
    }
    lv_dropdown_add_option(s.dd, "Custom: type lat/lon", LV_DROPDOWN_POS_LAST);
    lv_dropdown_set_selected(s.dd, s.city);
    lv_obj_set_style_max_height(lv_dropdown_get_list(s.dd), 520, 0);   /* show all entries, no scrolling */
    lv_obj_add_event_cb(s.dd, city_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_t *b = button(screen, LV_SYMBOL_REFRESH " Refresh", refresh_clicked);
    lv_obj_set_width(b, 190);
    lv_obj_align(b, LV_ALIGN_TOP_LEFT, 396, 20);
    b = button(screen, LV_SYMBOL_WIFI, wifi_clicked);
    lv_obj_set_width(b, 96);
    lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -20, 20);

    /* current conditions */
    s.cur_icon = icon_box(screen, 220);
    lv_obj_align(s.cur_icon, LV_ALIGN_TOP_LEFT, 30, 120);
    s.cur_temp = label(screen, &lv_font_montserrat_48, 0xffffff);
    lv_obj_set_style_transform_scale(s.cur_temp, 512, 0);          /* 2x: ~96 px digits */
    lv_obj_set_pos(s.cur_temp, 330, 150);
    lv_label_set_text(s.cur_temp, "--°");
    s.cur_desc = label(screen, &lv_font_montserrat_28, 0xe6edf3);
    lv_obj_set_pos(s.cur_desc, 290, 260);
    lv_label_set_text_fmt(s.cur_desc, "...\nin %s", s.place);
    s.cur_more = label(screen, &lv_font_montserrat_20, 0x9fb0c0);
    lv_obj_align(s.cur_more, LV_ALIGN_TOP_MID, 0, 365);

    /* next days, one row each */
    int top = 410, rowh = (H - top - 70) / DAYS;
    for (int i = 0; i < DAYS; i++) {
        lv_obj_t *row = lv_obj_create(screen);
        s.day_row[i] = row;
        lv_obj_set_size(row, 680, rowh - 10);
        lv_obj_set_pos(row, 20, top + i * rowh);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x263545), 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        s.day_name[i] = label(row, &lv_font_montserrat_28, 0xffffff);
        lv_obj_align(s.day_name[i], LV_ALIGN_LEFT_MID, 20, 0);
        int isz = rowh - 30 > 120 ? 120 : rowh - 30;
        s.day_icon[i] = icon_box(row, isz);
        lv_obj_align(s.day_icon[i], LV_ALIGN_LEFT_MID, 160, 0);
        s.day_temp[i] = label(row, &lv_font_montserrat_32, 0xffffff);
        lv_obj_align(s.day_temp[i], LV_ALIGN_TOP_LEFT, 180 + isz, rowh / 2 - 50);
        s.day_desc[i] = label(row, &lv_font_montserrat_20, 0x9fb0c0);
        lv_obj_align(s.day_desc[i], LV_ALIGN_TOP_LEFT, 180 + isz, rowh / 2 + 2);
    }
    s.status = label(screen, &lv_font_montserrat_20, 0x9fb0c0);
    lv_obj_set_width(s.status, 680);
    lv_label_set_long_mode(s.status, LV_LABEL_LONG_DOT);
    lv_obj_align(s.status, LV_ALIGN_BOTTOM_LEFT, 20, -24);
    lv_label_set_text(s.status, "Starting...");

    /* hidden panel for typing a custom location */
    s.custom_box = lv_obj_create(screen);
    lv_obj_set_size(s.custom_box, lv_pct(100), H - 110);
    lv_obj_align(s.custom_box, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s.custom_box, lv_color_hex(0x10171f), 0);
    lv_obj_remove_flag(s.custom_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *l = label(s.custom_box, &lv_font_montserrat_24, 0xffffff);
    lv_label_set_text(l, "Latitude and longitude in degrees\n(e.g. 48.14 and 11.58 for Munich; south and west are negative)");
    lv_obj_set_width(l, 640);
    lv_obj_align(l, LV_ALIGN_TOP_LEFT, 10, 10);
    s.ta_lat = lv_textarea_create(s.custom_box);
    s.ta_lon = lv_textarea_create(s.custom_box);
    lv_obj_t *tas[2] = { s.ta_lat, s.ta_lon };
    for (int i = 0; i < 2; i++) {
        lv_textarea_set_one_line(tas[i], true);
        lv_textarea_set_accepted_chars(tas[i], "0123456789.-");
        lv_textarea_set_max_length(tas[i], 10);
        lv_textarea_set_placeholder_text(tas[i], i ? "longitude" : "latitude");
        lv_obj_set_width(tas[i], 300);
        lv_obj_align(tas[i], LV_ALIGN_TOP_LEFT, 10 + i * 320, 110);
        lv_obj_add_event_cb(tas[i], ta_focused, LV_EVENT_FOCUSED, NULL);
    }
    b = button(s.custom_box, LV_SYMBOL_OK " Use this place", custom_ok);
    lv_obj_set_width(b, 320);
    lv_obj_align(b, LV_ALIGN_TOP_LEFT, 10, 200);
    b = button(s.custom_box, "Cancel", custom_cancel);
    lv_obj_set_width(b, 200);
    lv_obj_align(b, LV_ALIGN_TOP_LEFT, 350, 200);
    s.kb = lv_keyboard_create(s.custom_box);
    lv_keyboard_set_mode(s.kb, LV_KEYBOARD_MODE_NUMBER);
    lv_obj_set_size(s.kb, lv_pct(100), 400);
    lv_obj_align(s.kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(s.kb, s.ta_lat);
    lv_obj_add_flag(s.custom_box, LV_OBJ_FLAG_HIDDEN);

    s.done = xSemaphoreCreateBinary();
    if (xTaskCreatePinnedToCoreWithCaps(weather_task, "weather", 8192, NULL, 4, &s.task, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s.task = NULL;
        lv_label_set_text(s.status, "Could not start the network task (out of memory)");
    }
}

static void weather_stop(void)
{
    s.stop = true;
    if (s.task) {
        xTaskNotifyGive(s.task);
        xSemaphoreTake(s.done, portMAX_DELAY);    /* at most one request timeout (~10 s) */
        vTaskDeleteWithCaps(s.task);
        s.task = NULL;
    }
    vSemaphoreDelete(s.done);
}

/* ---- remote commands for testing without touching the screen -------------------- */
static void cmd_weather(const char *args)
{
    double lat, lon;
    if (sscanf(args, "%lf %lf", &lat, &lon) == 2) {
        tab5_lock(-1);
        s.city = CUSTOM;
        s.lat = lat;
        s.lon = lon;
        snprintf(s.place, sizeof(s.place), "%.2f, %.2f", lat, lon);
        save_location();
        if (s.dd && s.task) {
            lv_dropdown_set_selected(s.dd, CUSTOM);   /* demo is open: show it in the list */
        }
        tab5_unlock();
        refresh_now();
        tab5_remote_reply("location %.4f %.4f (saved), refreshing", lat, lon);
    } else if (strncmp(args, "refresh", 7) == 0) {
        refresh_now();
        tab5_remote_reply("refreshing");
    } else {
        forecast_t f = s.fc;
        tab5_remote_reply("place %s (%.4f, %.4f)", s.place, s.lat, s.lon);
        tab5_remote_reply("ok %d %s", f.ok, f.error);
        tab5_remote_reply("temp %.1f code %d (%s) time %s", f.temp, f.code, describe(f.code), f.time);
        for (int i = 0; i < DAYS; i++) {
            tab5_remote_reply("day %s code %d max %.1f min %.1f", f.day[i].date, f.day[i].code, f.day[i].tmax,
                              f.day[i].tmin);
        }
    }
}

__attribute__((constructor)) static void weather_register_cmd(void)
{
    tab5_remote_add_command("weather", "weather [LAT LON | refresh]: show / set location", cmd_weather);
}

TAB5_DEMO(weather,
          .title = "Weather",
          .description = "Fetch a forecast as JSON from the internet and draw it.",
          .icon = LV_SYMBOL_TINT,
          .order = 310,
          .group = "Internet",
          .start = weather_start,
          .stop = weather_stop);
