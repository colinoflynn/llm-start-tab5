/*
 * status_board: a grid of status tiles, configured by a JSON file.
 *
 * Each tile has a title, a source and rules that turn the result into a colour
 * and a text:
 *   "json"   GET a URL that returns JSON, pick one field with a path ("status.indicator")
 *   "http"   GET a URL and look only at the HTTP status code (200, 404, ...)
 *   "mqtt"   the last message on an MQTT topic (optionally a field of a JSON message)
 *   "board"  a value from the Tab5 itself (uptime, free memory, Wi-Fi signal)
 * Tiles refresh on their own period, show how old their value is and go grey
 * when it is too old. Tap a tile for details; if it has a webhook, a button
 * sends it (HTTP POST with a JSON body) and shows the reply.
 *
 * Where the configuration comes from (first found wins):
 *   /storage/status_board.json   what you POSTed to http://<tab5>/config, or copied with tools/files.py
 *   /sdcard/status_board.json    a file on the microSD card
 *   default_config.json          built into the firmware
 * See README.md for the file format, curl and Python examples.
 *
 * Who does what (so nothing blocks the screen):
 *   worker task   fetches tiles when due, sends webhooks, reloads the config,
 *                 publishes the MQTT heartbeat
 *   MQTT task     (inside esp-mqtt) delivers messages: we store them in the tile
 *   web server    GET/POST/DELETE /config, GET /api/tiles; never touches LVGL
 *   lv_timer      redraws the tiles from their state twice a second
 * The tile data is shared between them and protected by one mutex (s.mx).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"
#include "mqtt_client.h"
#include "tab5.h"
#include "tab5_wifi.h"
#include "tab5_net.h"
#include "tab5_storage.h"

static const char *TAG = "status_board";

extern const char default_config_start[] asm("_binary_default_config_json_start");

#define MAX_TILES 16
#define CONFIG_NAME "status_board.json"
#define MAX_CONFIG (32 * 1024)
#define HOOK_RESULT_LEN 700

typedef enum { SRC_JSON, SRC_HTTP, SRC_MQTT, SRC_BOARD } src_t;

typedef struct {
    /* from the config (strings point into s.cfg, valid until the next reload) */
    const char *title, *url, *path, *topic, *unit, *field;
    char *headers;                 /* "Name: value\n..." built from the "headers" object (malloc) */
    const cJSON *rules, *webhook;
    src_t type;
    int every_s, stale_s;
    /* state */
    bool has_value, error, stale;
    char value[64];                /* raw value as text */
    char text[80];                 /* what the tile shows (after rules) */
    uint32_t color;
    int64_t updated_us, next_us;
    int status;                    /* HTTP status, or -1 */
    char detail[600];              /* error message or start of the reply */
} tile_t;

static struct {
    lv_obj_t *screen, *grid, *head, *sub;
    lv_obj_t *tile_obj[MAX_TILES], *tile_title[MAX_TILES], *tile_value[MAX_TILES], *tile_foot[MAX_TILES];
    lv_obj_t *detail, *detail_title, *detail_text, *hook_btn, *hook_label;
    int detail_tile;               /* tile shown in the details panel, -1 = none */
    lv_timer_t *timer;
    TaskHandle_t task;
    SemaphoreHandle_t done, mx;
    volatile bool stop;
    httpd_handle_t server;
    int64_t server_retry_us;       /* next start attempt if the web server failed to start */
    esp_mqtt_client_handle_t mqtt;
    bool mqtt_connected, sd_mounted;
    /* protected by mx */
    cJSON *cfg;
    char source[48];               /* where the config came from */
    tile_t *tile;                  /* MAX_TILES entries, in PSRAM (allocated in start) */
    int ntiles;
    unsigned gen;                  /* +1 on every reload */
    bool ui_rebuild, reload, hook_busy;
    int hook_request;              /* tile index to fire, -1 = none */
    char *hook_result;             /* HOOK_RESULT_LEN bytes, PSRAM */
    unsigned ui_gen;
} s;

/* ---- small helpers ----------------------------------------------------------------- */

static uint32_t color_of(const char *name)
{
    static const struct { const char *n; uint32_t c; } C[] = {
        { "green", 0x1f8a4c }, { "yellow", 0xc9a400 }, { "orange", 0xe07b00 }, { "red", 0xc0392b },
        { "blue", 0x2a6fb0 }, { "purple", 0x7b4bb3 }, { "grey", 0x55606b }, { "gray", 0x55606b },
    };
    if (!name) return 0x2d3e50;
    if (name[0] == '#') return strtoul(name + 1, NULL, 16);
    for (size_t i = 0; i < sizeof(C) / sizeof(C[0]); i++) {
        if (!strcasecmp(name, C[i].n)) return C[i].c;
    }
    return 0x2d3e50;
}

/* Replace {id}, {title}, {value} in `in`. */
static void subst(const char *in, char *out, size_t n, const char *title, const char *value)
{
    size_t o = 0;
    while (*in && o + 1 < n) {
        const char *rep = NULL;
        size_t skip = 0;
        if (!strncmp(in, "{id}", 4)) { rep = tab5_net_device_id(); skip = 4; }
        else if (!strncmp(in, "{title}", 7)) { rep = title ? title : ""; skip = 7; }
        else if (!strncmp(in, "{value}", 7)) { rep = value ? value : ""; skip = 7; }
        if (rep) {
            while (*rep && o + 1 < n) out[o++] = *rep++;
            in += skip;
        } else {
            out[o++] = *in++;
        }
    }
    out[o] = 0;
}

static const char *jstr(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItem(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int jint(const cJSON *o, const char *key, int def)
{
    const cJSON *v = cJSON_GetObjectItem(o, key);
    return cJSON_IsNumber(v) ? v->valueint : def;
}

/* {"Authorization": "Bearer x", ...} -> "Authorization: Bearer x\n..." (malloc'd) */
static char *headers_text(const cJSON *h)
{
    if (!cJSON_IsObject(h)) return NULL;
    size_t len = 1;
    const cJSON *it;
    cJSON_ArrayForEach(it, h) {
        if (cJSON_IsString(it)) len += strlen(it->string) + strlen(it->valuestring) + 3;
    }
    char *out = malloc(len), *p = out;
    if (!out) return NULL;
    cJSON_ArrayForEach(it, h) {
        if (cJSON_IsString(it)) p += sprintf(p, "%s: %s\n", it->string, it->valuestring);
    }
    *p = 0;
    return out;
}

/* Does the rule's condition hold for this value? A rule without a condition always matches. */
static bool rule_matches(const cJSON *r, const char *value)
{
    char *end;
    double num = strtod(value, &end);
    bool is_num = end != value && *end == 0;
    const cJSON *c;
    if ((c = cJSON_GetObjectItem(r, "eq")) || (c = cJSON_GetObjectItem(r, "ne"))) {
        bool ne = !strcmp(c->string, "ne");
        bool eq;
        if (cJSON_IsNumber(c)) eq = is_num && num == c->valuedouble;
        else if (cJSON_IsString(c)) eq = !strcmp(value, c->valuestring);
        else if (cJSON_IsBool(c)) eq = !strcmp(value, cJSON_IsTrue(c) ? "true" : "false");
        else eq = !strcmp(value, "null");
        if (eq == ne) return false;
    }
    static const char *ops[] = { "lt", "le", "gt", "ge" };
    for (int i = 0; i < 4; i++) {
        c = cJSON_GetObjectItem(r, ops[i]);
        if (!c) continue;
        if (!is_num || !cJSON_IsNumber(c)) return false;
        double x = c->valuedouble;
        bool ok = i == 0 ? num < x : i == 1 ? num <= x : i == 2 ? num > x : num >= x;
        if (!ok) return false;
    }
    if ((c = cJSON_GetObjectItem(r, "contains")) && cJSON_IsString(c)) {
        if (!strcasestr(value, c->valuestring)) return false;
    }
    return true;
}

/* Set tile value + run its rules (mx held). */
static void tile_set(tile_t *t, const char *value)
{
    snprintf(t->value, sizeof(t->value), "%s", value);
    t->has_value = true;
    t->error = false;
    t->updated_us = esp_timer_get_time();
    t->color = 0x2d3e50;
    char shown[80];
    snprintf(shown, sizeof(shown), "%s%s", value, t->unit ? t->unit : "");
    const cJSON *r;
    cJSON_ArrayForEach(r, t->rules) {
        if (cJSON_IsObject(r) && rule_matches(r, value)) {
            t->color = color_of(jstr(r, "color"));
            const char *txt = jstr(r, "text");
            if (txt) subst(txt, shown, sizeof(shown), t->title, value);
            break;
        }
    }
    snprintf(t->text, sizeof(t->text), "%s", shown);
}

static void tile_error(tile_t *t, const char *msg)
{
    t->error = true;
    t->updated_us = esp_timer_get_time();
    snprintf(t->detail, sizeof(t->detail), "%s", msg);
}

/* ---- configuration ----------------------------------------------------------------- */

/* Check a config; returns NULL if fine, else a message for the person who sent it. */
static const char *config_problem(const cJSON *c)
{
    static char msg[96];
    const cJSON *tiles = cJSON_GetObjectItem(c, "tiles");
    if (!cJSON_IsArray(tiles) || cJSON_GetArraySize(tiles) == 0) return "needs a non-empty \"tiles\" list";
    if (cJSON_GetArraySize(tiles) > MAX_TILES) return "too many tiles (max 16)";
    int i = 0;
    const cJSON *t;
    cJSON_ArrayForEach(t, tiles) {
        const char *type = jstr(t, "type");
        if (!jstr(t, "title")) { snprintf(msg, sizeof(msg), "tile %d has no \"title\"", i); return msg; }
        if (!type || (strcmp(type, "json") && strcmp(type, "http") && strcmp(type, "mqtt") && strcmp(type, "board"))) {
            snprintf(msg, sizeof(msg), "tile %d: \"type\" must be json, http, mqtt or board", i);
            return msg;
        }
        if ((!strcmp(type, "json") || !strcmp(type, "http")) && !jstr(t, "url")) {
            snprintf(msg, sizeof(msg), "tile %d needs a \"url\"", i);
            return msg;
        }
        if (!strcmp(type, "mqtt") && !jstr(t, "topic")) { snprintf(msg, sizeof(msg), "tile %d needs a \"topic\"", i); return msg; }
        i++;
    }
    return NULL;
}

static cJSON *read_config_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char *buf = heap_caps_malloc(MAX_CONFIG + 1, MALLOC_CAP_SPIRAM);
    size_t n = buf ? fread(buf, 1, MAX_CONFIG, f) : 0;
    fclose(f);
    cJSON *c = NULL;
    if (buf) {
        buf[n] = 0;
        c = cJSON_Parse(buf);
        free(buf);
    }
    const char *bad = c ? config_problem(c) : "not valid JSON";
    if (bad) {
        ESP_LOGW(TAG, "%s ignored: %s", path, bad);
        cJSON_Delete(c);
        return NULL;
    }
    return c;
}

/* Load the config (worker task) and swap it in. */
static void load_config(void)
{
    char src[48];
    cJSON *c = NULL;
    if (tab5_storage_internal_mount() == ESP_OK) {
        c = read_config_file(TAB5_STORAGE_INTERNAL_PATH "/" CONFIG_NAME);
        snprintf(src, sizeof(src), "/storage/" CONFIG_NAME);
    }
    if (!c && s.sd_mounted) {
        c = read_config_file(TAB5_STORAGE_SD_PATH "/" CONFIG_NAME);
        snprintf(src, sizeof(src), "SD card /" CONFIG_NAME);
    }
    if (!c) {
        c = cJSON_Parse(default_config_start);
        snprintf(src, sizeof(src), "built-in default");
    }
    ESP_LOGI(TAG, "config: %s", src);

    xSemaphoreTake(s.mx, portMAX_DELAY);
    for (int i = 0; i < s.ntiles; i++) free(s.tile[i].headers);
    cJSON_Delete(s.cfg);
    memset(s.tile, 0, MAX_TILES * sizeof(tile_t));
    s.cfg = c;
    snprintf(s.source, sizeof(s.source), "%s", src);
    s.ntiles = 0;
    const cJSON *t;
    int64_t now = esp_timer_get_time();
    cJSON_ArrayForEach(t, cJSON_GetObjectItem(c, "tiles")) {
        if (s.ntiles >= MAX_TILES) break;
        tile_t *x = &s.tile[s.ntiles];
        const char *type = jstr(t, "type");
        x->type = !strcmp(type, "json") ? SRC_JSON : !strcmp(type, "http") ? SRC_HTTP
                : !strcmp(type, "mqtt") ? SRC_MQTT : SRC_BOARD;
        x->title = jstr(t, "title");
        x->url = jstr(t, "url");
        x->path = jstr(t, "path");
        x->topic = jstr(t, "topic");
        x->unit = jstr(t, "unit");
        x->field = jstr(t, "field");
        x->headers = headers_text(cJSON_GetObjectItem(t, "headers"));
        x->rules = cJSON_GetObjectItem(t, "rules");
        x->webhook = cJSON_GetObjectItem(t, "webhook");
        /* be polite to public servers: at least 10 s between requests */
        int min = x->type == SRC_BOARD ? 1 : 10;
        x->every_s = jint(t, "every", x->type == SRC_BOARD ? 5 : 300);
        if (x->every_s < min) x->every_s = min;
        x->stale_s = jint(t, "stale", x->type == SRC_MQTT ? 0 : 3 * x->every_s);
        x->status = -1;
        x->color = 0x2d3e50;
        snprintf(x->text, sizeof(x->text), x->type == SRC_MQTT ? "waiting..." : "...");
        x->next_us = now + s.ntiles * 300000LL;     /* spread the first requests out */
        s.ntiles++;
    }
    s.gen++;
    s.ui_rebuild = true;
    xSemaphoreGive(s.mx);
}

/* ---- MQTT ------------------------------------------------------------------------------ */

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = data;
    if (id == MQTT_EVENT_CONNECTED) {
        s.mqtt_connected = true;
        ESP_LOGI(TAG, "MQTT connected");
        xSemaphoreTake(s.mx, portMAX_DELAY);
        for (int i = 0; i < s.ntiles; i++) {
            if (s.tile[i].type == SRC_MQTT) {
                char topic[128];
                subst(s.tile[i].topic, topic, sizeof(topic), NULL, NULL);
                esp_mqtt_client_subscribe(s.mqtt, topic, 0);
            }
        }
        xSemaphoreGive(s.mx);
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        s.mqtt_connected = false;
    } else if (id == MQTT_EVENT_DATA && e->current_data_offset == 0) {
        char topic[128];
        char *payload = malloc(e->data_len + 1);
        if (!payload) return;
        memcpy(payload, e->data, e->data_len);
        payload[e->data_len] = 0;
        snprintf(topic, sizeof(topic), "%.*s", e->topic_len, e->topic);
        xSemaphoreTake(s.mx, portMAX_DELAY);
        for (int i = 0; i < s.ntiles; i++) {
            tile_t *t = &s.tile[i];
            char want[128];
            if (t->type != SRC_MQTT) continue;
            subst(t->topic, want, sizeof(want), NULL, NULL);
            if (strcmp(want, topic)) continue;
            snprintf(t->detail, sizeof(t->detail), "%s", payload);
            if (t->path) {
                cJSON *j = cJSON_Parse(payload);
                char v[64];
                if (j && tab5_json_text(j, t->path, v, sizeof(v))) tile_set(t, v);
                else tile_error(t, "message is not JSON or has no such field");
                cJSON_Delete(j);
            } else {
                char v[64];
                snprintf(v, sizeof(v), "%s", payload);
                tile_set(t, v);
            }
        }
        xSemaphoreGive(s.mx);
        free(payload);
    }
}

static void mqtt_start(void)
{
    xSemaphoreTake(s.mx, portMAX_DELAY);
    const cJSON *m = cJSON_GetObjectItem(s.cfg, "mqtt");
    bool want = jstr(m, "heartbeat_topic") != NULL;
    for (int i = 0; i < s.ntiles; i++) want |= s.tile[i].type == SRC_MQTT;
    const char *broker = jstr(m, "broker");
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = broker,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,   /* for mqtts:// */
        .credentials.username = jstr(m, "username"),
        .credentials.authentication.password = jstr(m, "password"),
        .session.keepalive = 60,
        .network.reconnect_timeout_ms = 15000,
        .task.stack_size = 6144,
        .buffer.size = 2048,
    };
    if (want && broker) {
        s.mqtt = esp_mqtt_client_init(&cfg);       /* copies the strings */
    }
    xSemaphoreGive(s.mx);
    if (s.mqtt) {
        esp_mqtt_client_register_event(s.mqtt, ESP_EVENT_ANY_ID, mqtt_event, NULL);
        esp_mqtt_client_start(s.mqtt);
    }
}

static void mqtt_stop(void)
{
    if (s.mqtt) {
        esp_mqtt_client_destroy(s.mqtt);           /* stops its task and waits */
        s.mqtt = NULL;
        s.mqtt_connected = false;
    }
}

/* ---- fetching tiles (worker task) ------------------------------------------------ */

static void board_value(const char *field, char *v, size_t n, char *shown, size_t sn)
{
    shown[0] = 0;
    if (!field) field = "uptime";
    if (!strcmp(field, "uptime")) {
        int64_t up = esp_timer_get_time() / 1000000;
        snprintf(v, n, "%lld", (long long)up);
        if (up >= 3600) snprintf(shown, sn, "%d h %02d min", (int)(up / 3600), (int)(up / 60 % 60));
        else snprintf(shown, sn, "%d min %02d s", (int)(up / 60), (int)(up % 60));
    } else if (!strcmp(field, "free_internal_kb")) {
        snprintf(v, n, "%u", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    } else if (!strcmp(field, "free_psram_mb")) {
        snprintf(v, n, "%.1f", heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1048576.0);
    } else if (!strcmp(field, "rssi")) {
        snprintf(v, n, "%d", tab5_wifi_rssi());
    } else if (!strcmp(field, "ip")) {
        tab5_wifi_ip(v, n);
    } else {
        snprintf(v, n, "unknown field");
    }
}

/* Fetch tile i (mx NOT held). Copies what it needs first, so a reload meanwhile is safe. */
static void fetch_tile(int i)
{
    xSemaphoreTake(s.mx, portMAX_DELAY);
    unsigned gen = s.gen;
    tile_t *t = &s.tile[i];
    src_t type = t->type;
    char url[512], path[128] = "";
    char *headers = t->headers ? strdup(t->headers) : NULL;
    subst(t->url ? t->url : "", url, sizeof(url), t->title, t->value);
    if (t->path) snprintf(path, sizeof(path), "%s", t->path);
    xSemaphoreGive(s.mx);

    tab5_net_request_t req = { .url = url, .headers = headers, .max_reply = 64 * 1024,
                               .method = type == SRC_HTTP ? "GET" : NULL };
    tab5_net_reply_t r;
    int st = tab5_net_request(&req, &r);
    free(headers);
    char value[64] = "", err[96] = "";
    if (st < 0) {
        snprintf(err, sizeof(err), "%s", r.error);
    } else if (type == SRC_HTTP) {
        snprintf(value, sizeof(value), "%d", st);
    } else if (st < 200 || st >= 300) {
        snprintf(err, sizeof(err), "HTTP %d", st);
    } else {
        cJSON *j = r.body ? cJSON_Parse(r.body) : NULL;
        if (!j) snprintf(err, sizeof(err), r.truncated ? "reply too long (over 64 KB)" : "reply is not JSON");
        else if (!tab5_json_text(j, path, value, sizeof(value))) snprintf(err, sizeof(err), "no field \"%s\" in the reply", path);
        cJSON_Delete(j);
    }

    xSemaphoreTake(s.mx, portMAX_DELAY);
    if (gen == s.gen) {                            /* config not replaced meanwhile */
        t->status = st;
        if (err[0]) {
            tile_error(t, err);
            /* after a failure try again within a minute, not only after `every` */
            int64_t soon = esp_timer_get_time() + 60000000LL;
            if (t->next_us > soon) t->next_us = soon;
            if (r.body) {
                size_t l = strlen(t->detail);
                snprintf(t->detail + l, sizeof(t->detail) - l, "\n\n%.400s", r.body);
            }
        } else {
            tile_set(t, value);
            snprintf(t->detail, sizeof(t->detail), "%s", r.body ? r.body : "");
        }
    }
    xSemaphoreGive(s.mx);
    tab5_net_reply_free(&r);
}

static void fire_webhook(int i)
{
    xSemaphoreTake(s.mx, portMAX_DELAY);
    tile_t *t = &s.tile[i];
    const cJSON *w = t->webhook;
    char url[512];
    subst(jstr(w, "url") ? jstr(w, "url") : "", url, sizeof(url), t->title, t->value);
    const char *method = jstr(w, "method");
    char *headers = headers_text(cJSON_GetObjectItem(w, "headers"));
    const cJSON *b = cJSON_GetObjectItem(w, "body");
    char *raw = b ? (cJSON_IsString(b) ? strdup(b->valuestring) : cJSON_PrintUnformatted(b)) : strdup("{}");
    size_t blen = (raw ? strlen(raw) : 0) + 256;
    char *body = malloc(blen);
    if (body) subst(raw ? raw : "", body, blen, t->title, t->value);
    char title[64];
    snprintf(title, sizeof(title), "%s", t->title);
    xSemaphoreGive(s.mx);
    free(raw);

    tab5_net_request_t req = { .method = method ? method : "POST", .url = url, .headers = headers, .body = body };
    tab5_net_reply_t r;
    int st = tab5_net_request(&req, &r);
    ESP_LOGI(TAG, "webhook for '%s' -> %s: %d", title, url, st);

    xSemaphoreTake(s.mx, portMAX_DELAY);
    if (st < 0) {
        snprintf(s.hook_result, HOOK_RESULT_LEN, "Webhook failed: %s", r.error);
    } else {
        snprintf(s.hook_result, HOOK_RESULT_LEN, "HTTP %d in %d ms. Reply:\n%.600s", st, r.ms,
                 r.body ? r.body : "");
    }
    s.hook_busy = false;
    xSemaphoreGive(s.mx);
    tab5_net_reply_free(&r);
    free(headers);
    free(body);
}

static void worker(void *arg)
{
    s.sd_mounted = tab5_storage_sd_mount() == ESP_OK;
    load_config();
    bool mqtt_up = false;
    int64_t next_heartbeat = 0;
    while (!s.stop) {
        bool online = tab5_wifi_state() == TAB5_WIFI_CONNECTED;
        if (s.reload) {
            s.reload = false;
            mqtt_stop();
            mqtt_up = false;
            load_config();
        }
        if (online && !mqtt_up) {
            mqtt_start();
            mqtt_up = true;
        }
        int64_t now = esp_timer_get_time();
        int64_t wake = now + 1000000;
        for (int i = 0; i < s.ntiles && !s.stop && !s.reload; i++) {
            xSemaphoreTake(s.mx, portMAX_DELAY);
            tile_t *t = &s.tile[i];
            bool due = t->type != SRC_MQTT && now >= t->next_us;
            src_t type = t->type;
            if (due) t->next_us = now + (int64_t)t->every_s * 1000000;
            if (type == SRC_BOARD && due) {
                char v[64], shown[64];
                board_value(t->field, v, sizeof(v), shown, sizeof(shown));
                tile_set(t, v);
                if (shown[0] && t->text[0] && !strcmp(t->text, v)) {
                    snprintf(t->text, sizeof(t->text), "%s", shown);   /* nicer uptime unless a rule set a text */
                }
                snprintf(t->detail, sizeof(t->detail), "%s = %s", t->field ? t->field : "uptime", v);
                due = false;
            }
            xSemaphoreGive(s.mx);
            if (due) {
                if (online) fetch_tile(i);
                else {
                    xSemaphoreTake(s.mx, portMAX_DELAY);
                    if (!t->has_value) snprintf(t->text, sizeof(t->text), "no Wi-Fi yet");
                    t->next_us = now + 3000000;          /* try again soon */
                    xSemaphoreGive(s.mx);
                }
                now = esp_timer_get_time();
            }
        }
        /* webhook requested by a tap on the details panel */
        xSemaphoreTake(s.mx, portMAX_DELAY);
        int hook = s.hook_request;
        s.hook_request = -1;
        xSemaphoreGive(s.mx);
        if (hook >= 0) fire_webhook(hook);

        /* heartbeat: the board publishes its uptime, the default board shows it */
        if (s.mqtt && s.mqtt_connected && esp_timer_get_time() >= next_heartbeat) {
            xSemaphoreTake(s.mx, portMAX_DELAY);
            const cJSON *m = cJSON_GetObjectItem(s.cfg, "mqtt");
            const char *topic = jstr(m, "heartbeat_topic");
            int every = jint(m, "heartbeat_every", 30);
            char t[128], v[24];
            if (topic) subst(topic, t, sizeof(t), NULL, NULL);
            xSemaphoreGive(s.mx);
            if (topic) {
                snprintf(v, sizeof(v), "%lld", (long long)(esp_timer_get_time() / 1000000));
                esp_mqtt_client_publish(s.mqtt, t, v, 0, 0, 0);
            }
            next_heartbeat = esp_timer_get_time() + (int64_t)(every < 5 ? 5 : every) * 1000000;
        }
        int64_t ms = (wake - esp_timer_get_time()) / 1000;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms > 10 ? ms : 10));
    }
    mqtt_stop();
    xSemaphoreGive(s.done);
    vTaskSuspend(NULL);                            /* stop() deletes us */
}

/* ---- web server: /config and /api/tiles (no LVGL here) ---------------------------- */

static void mask_headers(cJSON *node)
{
    /* never send tokens back over the network: hide header values */
    cJSON *it;
    cJSON_ArrayForEach(it, node) {
        if (it->string && !strcmp(it->string, "headers") && cJSON_IsObject(it)) {
            cJSON *h;
            cJSON_ArrayForEach(h, it) {
                if (cJSON_IsString(h)) cJSON_SetValuestring(h, "***");
            }
        } else if (cJSON_IsObject(it) || cJSON_IsArray(it)) {
            mask_headers(it);
        }
    }
}

static esp_err_t get_config(httpd_req_t *req)
{
    xSemaphoreTake(s.mx, portMAX_DELAY);
    cJSON *c = cJSON_Duplicate(s.cfg, true);
    xSemaphoreGive(s.mx);
    mask_headers(c);
    esp_err_t err = tab5_net_send_json(req, c);
    cJSON_Delete(c);
    return err;
}

static void request_reload(void)
{
    s.reload = true;
    xTaskNotifyGive(s.task);
}

static esp_err_t post_config(httpd_req_t *req)
{
    char *body = tab5_net_read_body(req, MAX_CONFIG);
    if (!body) return ESP_FAIL;
    cJSON *c = cJSON_Parse(body);
    const char *bad = c ? config_problem(c) : "not valid JSON";
    cJSON_Delete(c);
    if (bad) {
        free(body);
        return tab5_net_send_error(req, "400 Bad Request", bad);
    }
    const char *path = TAB5_STORAGE_INTERNAL_PATH "/" CONFIG_NAME;
    FILE *f = tab5_storage_internal_mount() == ESP_OK ? fopen(path, "w") : NULL;
    bool ok = f && fwrite(body, 1, strlen(body), f) == strlen(body);
    if (f) fclose(f);
    free(body);
    if (!ok) return tab5_net_send_error(req, "500 Internal Server Error", "could not write /storage/" CONFIG_NAME);
    request_reload();
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "ok", true);
    cJSON_AddStringToObject(j, "saved", path);
    esp_err_t err = tab5_net_send_json(req, j);
    cJSON_Delete(j);
    return err;
}

static esp_err_t delete_config(httpd_req_t *req)
{
    if (tab5_storage_internal_mount() == ESP_OK) unlink(TAB5_STORAGE_INTERNAL_PATH "/" CONFIG_NAME);
    request_reload();
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "ok", true);
    cJSON_AddStringToObject(j, "now", s.sd_mounted ? "SD card file if present, else built-in" : "built-in default");
    esp_err_t err = tab5_net_send_json(req, j);
    cJSON_Delete(j);
    return err;
}

static esp_err_t get_tiles(httpd_req_t *req)
{
    cJSON *a = cJSON_CreateArray();
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s.mx, portMAX_DELAY);
    for (int i = 0; i < s.ntiles; i++) {
        tile_t *t = &s.tile[i];
        cJSON *o = cJSON_CreateObject();
        char col[8];
        snprintf(col, sizeof(col), "#%06lx", (unsigned long)t->color);
        cJSON_AddStringToObject(o, "title", t->title);
        cJSON_AddStringToObject(o, "value", t->has_value ? t->value : "");
        cJSON_AddStringToObject(o, "text", t->text);
        cJSON_AddStringToObject(o, "color", col);
        cJSON_AddBoolToObject(o, "error", t->error);
        cJSON_AddBoolToObject(o, "stale", t->stale);
        cJSON_AddNumberToObject(o, "age_s", t->updated_us ? (double)((now - t->updated_us) / 1000000) : -1);
        cJSON_AddItemToArray(a, o);
    }
    xSemaphoreGive(s.mx);
    esp_err_t err = tab5_net_send_json(req, a);
    cJSON_Delete(a);
    return err;
}

static esp_err_t get_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req,
        "Tab5 status board\n\n"
        "GET    /api/tiles   current tile values (JSON)\n"
        "GET    /config      current configuration (header values hidden)\n"
        "POST   /config      send a new configuration (JSON body); it is saved on the Tab5\n"
        "DELETE /config      forget it, back to the built-in default\n\n"
        "curl -X POST --data-binary @my_board.json http://<this address>/config\n");
}

static void start_server(void)
{
    s.server = tab5_net_server_start(80, 8, true);   /* internal stack: POST /config writes flash */
    if (!s.server) return;
    const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = get_index },
        { .uri = "/config", .method = HTTP_GET, .handler = get_config },
        { .uri = "/config", .method = HTTP_POST, .handler = post_config },
        { .uri = "/config", .method = HTTP_DELETE, .handler = delete_config },
        { .uri = "/api/tiles", .method = HTTP_GET, .handler = get_tiles },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s.server, &uris[i]);
    }
}

/* ---- the screen (LVGL context: lock held) -------------------------------------------- */

static void age_text(int64_t us, char *buf, size_t n)
{
    int a = us / 1000000;
    if (a < 60) snprintf(buf, n, "%d s ago", a);
    else if (a < 3600) snprintf(buf, n, "%d min ago", a / 60);
    else snprintf(buf, n, "%d h ago", a / 3600);
}

static void show_detail(void);

static void tile_clicked(lv_event_t *e)
{
    s.detail_tile = (int)(intptr_t)lv_event_get_user_data(e);
    xSemaphoreTake(s.mx, portMAX_DELAY);
    s.hook_result[0] = 0;
    xSemaphoreGive(s.mx);
    lv_obj_remove_flag(s.detail, LV_OBJ_FLAG_HIDDEN);
    show_detail();
}

static void detail_close(lv_event_t *e)
{
    s.detail_tile = -1;
    lv_obj_add_flag(s.detail, LV_OBJ_FLAG_HIDDEN);
}

static void hook_clicked(lv_event_t *e)
{
    xSemaphoreTake(s.mx, portMAX_DELAY);
    if (!s.hook_busy && s.detail_tile >= 0) {
        s.hook_busy = true;
        s.hook_request = s.detail_tile;
        snprintf(s.hook_result, HOOK_RESULT_LEN, "Sending...");
    }
    xSemaphoreGive(s.mx);
    xTaskNotifyGive(s.task);
}

static void build_tiles(void)                     /* lock + mx held */
{
    lv_obj_clean(s.grid);
    memset(s.tile_obj, 0, sizeof(s.tile_obj));
    int rows = (s.ntiles + 1) / 2;
    int h = lv_obj_get_height(s.grid) / (rows ? rows : 1) - 16;
    if (h > 300) h = 300;
    if (h < 170) h = 170;
    for (int i = 0; i < s.ntiles; i++) {
        lv_obj_t *o = lv_obj_create(s.grid);
        s.tile_obj[i] = o;
        lv_obj_set_size(o, 336, h);
        lv_obj_set_style_radius(o, 18, 0);
        lv_obj_set_style_border_width(o, 0, 0);
        lv_obj_set_style_pad_all(o, 14, 0);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(o, tile_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_style_text_color(o, lv_color_white(), 0);
        s.tile_title[i] = lv_label_create(o);
        lv_obj_set_style_text_font(s.tile_title[i], &lv_font_montserrat_24, 0);
        lv_obj_set_size(s.tile_title[i], lv_pct(100), 30);
        lv_label_set_long_mode(s.tile_title[i], LV_LABEL_LONG_DOT);
        lv_label_set_text(s.tile_title[i], s.tile[i].title);
        lv_obj_align(s.tile_title[i], LV_ALIGN_TOP_LEFT, 0, 0);
        s.tile_value[i] = lv_label_create(o);
        lv_obj_set_style_text_font(s.tile_value[i], &lv_font_montserrat_40, 0);
        lv_obj_set_size(s.tile_value[i], lv_pct(100), 50);
        lv_label_set_long_mode(s.tile_value[i], LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(s.tile_value[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(s.tile_value[i], LV_ALIGN_CENTER, 0, 4);
        s.tile_foot[i] = lv_label_create(o);
        lv_obj_set_style_text_font(s.tile_foot[i], &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_opa(s.tile_foot[i], LV_OPA_80, 0);
        lv_obj_set_size(s.tile_foot[i], lv_pct(100), 26);   /* one line, "..." if longer */
        lv_label_set_long_mode(s.tile_foot[i], LV_LABEL_LONG_DOT);
        lv_obj_align(s.tile_foot[i], LV_ALIGN_BOTTOM_LEFT, 0, 0);
    }
}

static const char *type_name(src_t t)
{
    return t == SRC_JSON ? "JSON from URL" : t == SRC_HTTP ? "HTTP status check" : t == SRC_MQTT ? "MQTT topic" : "Tab5 itself";
}

static void show_detail(void)                     /* lock held, takes mx */
{
    int i = s.detail_tile;
    if (i < 0) return;
    xSemaphoreTake(s.mx, portMAX_DELAY);
    if (i >= s.ntiles) {
        xSemaphoreGive(s.mx);
        detail_close(NULL);
        return;
    }
    tile_t *t = &s.tile[i];
    char age[24] = "never", src[200];
    if (t->updated_us) age_text(esp_timer_get_time() - t->updated_us, age, sizeof(age));
    if (t->type == SRC_MQTT) subst(t->topic, src, sizeof(src), NULL, NULL);
    else if (t->type == SRC_BOARD) snprintf(src, sizeof(src), "%s", t->field ? t->field : "uptime");
    else snprintf(src, sizeof(src), "%s", t->url);
    lv_label_set_text(s.detail_title, t->title);
    lv_label_set_text_fmt(s.detail_text,
        "Source: %s\n%s\n%s%s%s"
        "Value: %s\nShown as: %s\nUpdated: %s, every %d s%s\n%s%s\n\n"
        "Reply / message:\n%.500s",
        type_name(t->type), src,
        t->path ? "Path: " : "", t->path ? t->path : "", t->path ? "\n" : "",
        t->has_value ? t->value : "-", t->text, age, t->every_s,
        t->type == SRC_MQTT ? " (when a message comes)" : "",
        t->error ? "Last attempt failed: " : "", t->error ? t->detail : "",
        t->error ? "" : t->detail);
    bool hook = t->webhook != NULL;
    if (hook) {
        char u[96];
        subst(jstr(t->webhook, "url") ? jstr(t->webhook, "url") : "?", u, sizeof(u), t->title, t->value);
        lv_label_set_text_fmt(lv_obj_get_child(s.hook_btn, 0), LV_SYMBOL_UPLOAD " Send webhook\n%s", u);
        lv_obj_remove_flag(s.hook_btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s.hook_btn, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(s.hook_label, hook ? s.hook_result : "This tile has no \"webhook\" in the config.");
    xSemaphoreGive(s.mx);
}

static void tick(lv_timer_t *timer)
{
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s.mx, portMAX_DELAY);
    if (s.ui_rebuild) {
        s.ui_rebuild = false;
        build_tiles();
    }
    for (int i = 0; i < s.ntiles; i++) {
        tile_t *t = &s.tile[i];
        if (!s.tile_obj[i]) continue;
        t->stale = t->has_value && t->stale_s > 0 && now - t->updated_us > (int64_t)t->stale_s * 1000000;
        uint32_t bg = t->error ? 0x6b2626 : t->stale ? 0x4a4f55 : t->color;
        lv_obj_set_style_bg_color(s.tile_obj[i], lv_color_hex(bg), 0);
        lv_label_set_text(s.tile_value[i], t->has_value ? t->text : t->error ? "?" : t->text);
        char foot[96], age[24];
        if (t->updated_us) age_text(now - t->updated_us, age, sizeof(age));
        if (t->error) snprintf(foot, sizeof(foot), LV_SYMBOL_WARNING " %.80s", t->detail);
        else if (t->stale) snprintf(foot, sizeof(foot), "stale: %s", age);
        else if (t->updated_us) snprintf(foot, sizeof(foot), "%s", age);
        else if (t->type == SRC_MQTT && s.mqtt_connected) subst(t->topic, foot, sizeof(foot), NULL, NULL);
        else snprintf(foot, sizeof(foot), "%s", t->type == SRC_MQTT ? "connecting to broker" : "");
        char *nl = strchr(foot, '\n');
        if (nl) *nl = 0;
        lv_label_set_text(s.tile_foot[i], foot);
    }
    char ip[16];
    tab5_wifi_ip(ip, sizeof(ip));
    lv_label_set_text_fmt(s.sub, "Config: %s   |   %s%s%s", s.source,
                          ip[0] ? "send a new one: POST http://" : "Wi-Fi: ", ip[0] ? ip : tab5_wifi_state_name(tab5_wifi_state()),
                          ip[0] ? "/config" : "");
    xSemaphoreGive(s.mx);
    /* start the web server once the network is up; after a failure retry every 5 s, not every tick */
    if (ip[0] && !s.server && !s.stop && now >= s.server_retry_us) {
        start_server();
        if (!s.server) s.server_retry_us = now + 5000000;
    }
    show_detail();
}

static void status_board_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.screen = screen;
    /* the big parts live in PSRAM: internal RAM is scarce, and a static array
     * would cost internal RAM even while the demo is closed */
    s.tile = heap_caps_calloc(MAX_TILES, sizeof(tile_t), MALLOC_CAP_SPIRAM);
    s.hook_result = heap_caps_calloc(1, HOOK_RESULT_LEN, MALLOC_CAP_SPIRAM);
    s.detail_tile = -1;
    s.hook_request = -1;
    s.mx = xSemaphoreCreateMutex();
    s.done = xSemaphoreCreateBinary();
    snprintf(s.source, sizeof(s.source), "loading...");

    lv_obj_set_style_bg_color(screen, lv_color_hex(0x111a22), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);

    s.head = lv_label_create(screen);
    lv_obj_set_style_text_font(s.head, &lv_font_montserrat_32, 0);
    lv_label_set_text_fmt(s.head, "Status board  " LV_SYMBOL_LIST);
    lv_obj_align(s.head, LV_ALIGN_TOP_LEFT, 20, 14);
    s.sub = lv_label_create(screen);
    lv_obj_set_style_text_font(s.sub, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s.sub, lv_color_hex(0x9fb0c0), 0);
    lv_obj_set_size(s.sub, 680, 26);              /* one line; "..." if too long */
    lv_label_set_long_mode(s.sub, LV_LABEL_LONG_DOT);
    lv_obj_align(s.sub, LV_ALIGN_TOP_LEFT, 20, 58);
    lv_label_set_text(s.sub, "");

    s.grid = lv_obj_create(screen);
    lv_obj_remove_style_all(s.grid);
    lv_obj_set_size(s.grid, 720, H - 100);
    lv_obj_set_pos(s.grid, 0, 96);
    lv_obj_set_flex_flow(s.grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(s.grid, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(s.grid, 16, 0);
    lv_obj_set_style_pad_top(s.grid, 8, 0);
    lv_obj_set_scroll_dir(s.grid, LV_DIR_VER);

    /* details panel (hidden until a tile is tapped) */
    s.detail = lv_obj_create(screen);
    lv_obj_set_size(s.detail, 720, H);
    lv_obj_set_pos(s.detail, 0, 0);
    lv_obj_set_style_bg_color(s.detail, lv_color_hex(0x0b1117), 0);
    lv_obj_set_style_radius(s.detail, 0, 0);
    lv_obj_set_style_border_width(s.detail, 0, 0);
    lv_obj_set_style_pad_all(s.detail, 24, 0);
    s.detail_title = lv_label_create(s.detail);
    lv_obj_set_style_text_font(s.detail_title, &lv_font_montserrat_32, 0);
    lv_obj_align(s.detail_title, LV_ALIGN_TOP_LEFT, 0, 0);
    s.detail_text = lv_label_create(s.detail);
    lv_obj_set_width(s.detail_text, 660);
    lv_obj_set_style_text_font(s.detail_text, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s.detail_text, lv_color_hex(0xc8d3dd), 0);
    lv_label_set_long_mode(s.detail_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(s.detail_text, H - 620);
    lv_obj_align(s.detail_text, LV_ALIGN_TOP_LEFT, 0, 56);
    s.hook_btn = lv_button_create(s.detail);
    lv_obj_set_size(s.hook_btn, 660, 100);
    lv_obj_align(s.hook_btn, LV_ALIGN_BOTTOM_LEFT, 0, -320);
    lv_obj_add_event_cb(s.hook_btn, hook_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(s.hook_btn);
    lv_obj_set_width(l, 620);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_center(l);
    s.hook_label = lv_label_create(s.detail);
    lv_obj_set_size(s.hook_label, 660, 190);
    lv_label_set_long_mode(s.hook_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s.hook_label, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s.hook_label, lv_color_hex(0xc8d3dd), 0);
    lv_obj_align(s.hook_label, LV_ALIGN_BOTTOM_LEFT, 0, -110);
    lv_obj_t *close = lv_button_create(s.detail);
    lv_obj_set_size(close, 660, 80);
    lv_obj_align(close, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(close, lv_color_hex(0x37474f), 0);
    lv_obj_add_event_cb(close, detail_close, LV_EVENT_CLICKED, NULL);
    l = lv_label_create(close);
    lv_label_set_text(l, LV_SYMBOL_LEFT " Back to the board");
    lv_obj_center(l);
    lv_obj_add_flag(s.detail, LV_OBJ_FLAG_HIDDEN);

    if (!s.tile || !s.hook_result ||
        xTaskCreatePinnedToCoreWithCaps(worker, "status_board", 10240, NULL, 4, &s.task, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s.task = NULL;
        lv_label_set_text(s.sub, "Could not start the worker task (out of memory)");
    }
    s.timer = lv_timer_create(tick, 500, NULL);
}

static void status_board_stop(void)
{
    /* 1. the timer first: it is what starts the web server (tick), and stop()
     *    runs without the display lock, so a tick between httpd_stop() and
     *    deleting the timer would start a NEW server that nobody stops. That
     *    leaked server kept port 80 until reboot ("Web server failed to start"
     *    in Web Remote) and still pointed at this demo's freed data. */
    tab5_lock(-1);
    s.stop = true;
    lv_timer_delete(s.timer);
    s.timer = NULL;
    tab5_unlock();
    /* 2. the web server: httpd_stop() waits until its task has ended */
    if (s.server) {
        tab5_net_server_stop(s.server);
        s.server = NULL;
    }
    /* 3. the worker */
    if (s.task) {
        xTaskNotifyGive(s.task);
        xSemaphoreTake(s.done, portMAX_DELAY);     /* at most one request timeout (~10 s) */
        vTaskDeleteWithCaps(s.task);
        s.task = NULL;
    }
    if (s.sd_mounted) tab5_storage_sd_unmount();
    for (int i = 0; i < s.ntiles; i++) free(s.tile[i].headers);
    cJSON_Delete(s.cfg);
    s.cfg = NULL;
    free(s.tile);
    free(s.hook_result);
    s.tile = NULL;
    vSemaphoreDelete(s.done);
    vSemaphoreDelete(s.mx);
}

/* ---- remote command for testing without touching the screen ------------------------ */
static void cmd_board(const char *args)
{
    if (!s.mx || !s.task) {
        tab5_remote_reply("error status_board is not running");
        return;
    }
    int n;
    if (sscanf(args, "fire %d", &n) == 1) {
        xSemaphoreTake(s.mx, portMAX_DELAY);
        bool ok = n >= 0 && n < s.ntiles && s.tile[n].webhook;
        if (ok) { s.hook_busy = true; s.hook_request = n; }
        xSemaphoreGive(s.mx);
        xTaskNotifyGive(s.task);
        tab5_remote_reply(ok ? "webhook of tile %d queued" : "error tile %d has no webhook", n);
    } else if (!strncmp(args, "reload", 6)) {
        request_reload();
        tab5_remote_reply("reloading config");
    } else if (!strncmp(args, "hook", 4)) {
        xSemaphoreTake(s.mx, portMAX_DELAY);
        tab5_remote_reply("busy %d result %.200s", s.hook_busy, s.hook_result);
        xSemaphoreGive(s.mx);
    } else {
        xSemaphoreTake(s.mx, portMAX_DELAY);
        tab5_remote_reply("config %s, mqtt %s", s.source, s.mqtt_connected ? "connected" : "not connected");
        for (int i = 0; i < s.ntiles; i++) {
            tile_t *t = &s.tile[i];
            tab5_remote_reply("%d %-16s value=%s text=%s color=%06lx%s%s err=%.60s", i, t->title, t->value, t->text,
                              (unsigned long)t->color, t->error ? " ERROR" : "", t->stale ? " STALE" : "",
                              t->error ? t->detail : "");
        }
        xSemaphoreGive(s.mx);
    }
}

__attribute__((constructor)) static void status_board_register_cmd(void)
{
    tab5_remote_add_command("board", "board [fire N | hook | reload]: status board tiles / webhook", cmd_board);
}

TAB5_DEMO(status_board,
          .title = "Status Board",
          .description = "Tiles for your services: JSON APIs, HTTP checks, MQTT, webhooks.",
          .icon = LV_SYMBOL_BARS,
          .order = 330,
          .group = "Internet",
          .start = status_board_start,
          .stop = status_board_stop);
