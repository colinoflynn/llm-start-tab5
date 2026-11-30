/*
 * tab5_net: HTTP + JSON helpers and a tiny web server wrapper. See tab5_net.h.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "tab5_net.h"
#include "tab5_wifi.h"

static const char *TAG = "tab5_net";

/* ---- HTTP client ------------------------------------------------------------ */

static esp_http_client_method_t method_of(const char *m)
{
    if (!m || !strcasecmp(m, "GET")) return HTTP_METHOD_GET;
    if (!strcasecmp(m, "POST")) return HTTP_METHOD_POST;
    if (!strcasecmp(m, "PUT")) return HTTP_METHOD_PUT;
    if (!strcasecmp(m, "PATCH")) return HTTP_METHOD_PATCH;
    if (!strcasecmp(m, "DELETE")) return HTTP_METHOD_DELETE;
    if (!strcasecmp(m, "HEAD")) return HTTP_METHOD_HEAD;
    return HTTP_METHOD_GET;
}

/* "Name: value\nName2: value2" -> esp_http_client_set_header for each line */
static void set_headers(esp_http_client_handle_t c, const char *headers)
{
    if (!headers) {
        return;
    }
    char line[512];
    while (*headers) {
        const char *nl = strchr(headers, '\n');
        size_t n = nl ? (size_t)(nl - headers) : strlen(headers);
        if (n < sizeof(line)) {
            memcpy(line, headers, n);
            line[n] = 0;
            char *colon = strchr(line, ':');
            if (colon) {
                *colon = 0;
                char *v = colon + 1;
                while (*v == ' ') v++;
                char *end = line + strlen(line);
                while (end > v && (end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
                esp_http_client_set_header(c, line, v);
            }
        }
        headers += n;
        if (*headers == '\n') headers++;
    }
}

int tab5_net_request(const tab5_net_request_t *req, tab5_net_reply_t *reply)
{
    tab5_net_reply_t dummy;
    if (!reply) {
        reply = &dummy;
    }
    memset(reply, 0, sizeof(*reply));
    reply->status = -1;
    int64_t t0 = esp_timer_get_time();

    if (tab5_wifi_state() != TAB5_WIFI_CONNECTED) {
        snprintf(reply->error, sizeof(reply->error), "no Wi-Fi");
        return -1;
    }
    size_t max = req->max_reply ? req->max_reply : 16 * 1024;
    esp_http_client_config_t cfg = {
        .url = req->url,
        .method = method_of(req->method),
        .timeout_ms = req->timeout_ms > 0 ? req->timeout_ms : 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .user_agent = "tab5-starter/1.0 (esp_http_client)",
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        snprintf(reply->error, sizeof(reply->error), "bad URL or out of memory");
        return -1;
    }
    set_headers(c, req->headers);
    int body_len = req->body ? strlen(req->body) : 0;
    if (req->body) {
        esp_http_client_set_header(c, "Content-Type", req->content_type ? req->content_type : "application/json");
    }
    esp_err_t err = esp_http_client_open(c, body_len);
    if (err == ESP_OK && body_len) {
        if (esp_http_client_write(c, req->body, body_len) != body_len) {
            err = ESP_FAIL;
        }
    }
    if (err != ESP_OK) {
        snprintf(reply->error, sizeof(reply->error), "%s",
                 err == ESP_ERR_HTTP_CONNECT ? "cannot connect" : esp_err_to_name(err));
        ESP_LOGW(TAG, "%s %s: %s", req->method ? req->method : "GET", req->url, reply->error);
        esp_http_client_cleanup(c);
        reply->ms = (esp_timer_get_time() - t0) / 1000;
        return -1;
    }
    if (esp_http_client_fetch_headers(c) < 0) {
        snprintf(reply->error, sizeof(reply->error), "no reply (timeout?)");
        esp_http_client_cleanup(c);
        reply->ms = (esp_timer_get_time() - t0) / 1000;
        return -1;
    }
    reply->status = esp_http_client_get_status_code(c);
    reply->body = heap_caps_malloc(max + 1, MALLOC_CAP_SPIRAM);
    if (reply->body) {
        size_t total = 0;
        int n;
        while (total < max && (n = esp_http_client_read(c, reply->body + total, max - total)) > 0) {
            total += n;
        }
        if (total >= max) {
            char tmp[64];
            reply->truncated = esp_http_client_read(c, tmp, sizeof(tmp)) > 0;
        }
        reply->body[total] = 0;
        reply->len = total;
    }
    esp_http_client_cleanup(c);
    reply->ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "%s %s -> %d (%u bytes%s, %d ms)", req->method ? req->method : "GET", req->url,
             reply->status, (unsigned)reply->len, reply->truncated ? ", cut" : "", reply->ms);
    return reply->status;
}

void tab5_net_reply_free(tab5_net_reply_t *reply)
{
    if (reply) {
        free(reply->body);
        reply->body = NULL;
    }
}

cJSON *tab5_net_get_json(const char *url, const char *headers, int *status)
{
    tab5_net_request_t req = { .url = url, .headers = headers, .max_reply = 64 * 1024 };
    tab5_net_reply_t r;
    int st = tab5_net_request(&req, &r);
    cJSON *j = NULL;
    if (st >= 200 && st < 300 && r.body) {
        j = cJSON_Parse(r.body);
        if (!j) {
            ESP_LOGW(TAG, "reply from %s is not valid JSON%s", url, r.truncated ? " (cut: too long)" : "");
        }
    }
    tab5_net_reply_free(&r);
    if (status) {
        *status = st;
    }
    return j;
}

int tab5_net_post_json(const char *url, const char *headers, const cJSON *body, tab5_net_reply_t *reply)
{
    char *text = body ? cJSON_PrintUnformatted(body) : NULL;
    tab5_net_request_t req = { .method = "POST", .url = url, .headers = headers, .body = text ? text : "{}" };
    int st = tab5_net_request(&req, reply);
    cJSON_free(text);
    return st;
}

/* ---- JSON path --------------------------------------------------------------------- */

const cJSON *tab5_json_path(const cJSON *root, const char *path)
{
    const cJSON *cur = root;
    const char *p = path ? path : "";
    char key[64];
    while (cur && *p) {
        if (*p == '.' ) { p++; continue; }
        if (*p == '[') {
            p++;
            int idx = atoi(p);
            while (*p && *p != ']') p++;
            if (*p == ']') p++;
            cur = cJSON_IsArray(cur) ? cJSON_GetArrayItem(cur, idx) : NULL;
            continue;
        }
        size_t n = 0;
        while (*p && *p != '.' && *p != '[' && n < sizeof(key) - 1) key[n++] = *p++;
        key[n] = 0;
        bool numeric = n > 0;
        for (size_t i = 0; i < n; i++) {
            if (!isdigit((unsigned char)key[i])) numeric = false;
        }
        if (cJSON_IsArray(cur) && numeric) {
            cur = cJSON_GetArrayItem(cur, atoi(key));
        } else if (cJSON_IsObject(cur)) {
            cur = cJSON_GetObjectItemCaseSensitive(cur, key);
        } else {
            cur = NULL;
        }
    }
    return cur;
}

static void number_text(double v, char *buf, size_t len)
{
    if (v == (double)(long long)v && fabs(v) < 1e15) {
        snprintf(buf, len, "%lld", (long long)v);
    } else {
        snprintf(buf, len, "%.3f", v);
        char *e = buf + strlen(buf);
        while (e > buf && e[-1] == '0') *--e = 0;
        if (e > buf && e[-1] == '.') *--e = 0;
    }
}

bool tab5_json_text(const cJSON *root, const char *path, char *buf, size_t len)
{
    if (!len) return false;
    buf[0] = 0;
    const cJSON *v = tab5_json_path(root, path);
    if (!v) return false;
    if (cJSON_IsString(v)) {
        snprintf(buf, len, "%s", v->valuestring);
    } else if (cJSON_IsNumber(v)) {
        number_text(v->valuedouble, buf, len);
    } else if (cJSON_IsBool(v)) {
        snprintf(buf, len, "%s", cJSON_IsTrue(v) ? "true" : "false");
    } else if (cJSON_IsNull(v)) {
        snprintf(buf, len, "null");
    } else {
        char *s = cJSON_PrintUnformatted(v);
        snprintf(buf, len, "%s", s ? s : "");
        cJSON_free(s);
    }
    return true;
}

double tab5_json_number(const cJSON *root, const char *path, double fallback)
{
    const cJSON *v = tab5_json_path(root, path);
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v)) {
        char *end;
        double d = strtod(v->valuestring, &end);
        if (end != v->valuestring) return d;
    }
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    return fallback;
}

/* ---- web server -------------------------------------------------------------------- */

/* Running servers, so a "port in use" failure can say why (a server that was
 * started and never stopped, e.g. by a demo whose stop() missed it). */
#define MAX_SERVERS 4
static struct { httpd_handle_t h; int port; } s_servers[MAX_SERVERS];
static portMUX_TYPE s_servers_mux = portMUX_INITIALIZER_UNLOCKED;

httpd_handle_t tab5_net_server_start(int port, int max_handlers, bool internal_stack)
{
    if (tab5_wifi_state() != TAB5_WIFI_CONNECTED) {
        ESP_LOGE(TAG, "web server: start it after Wi-Fi is connected");
        return NULL;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = port;
    cfg.ctrl_port = 32768 + (port % 1000);
    cfg.max_uri_handlers = max_handlers;
    cfg.stack_size = 6144;
    cfg.lru_purge_enable = true;            /* browsers keep idle connections open */
    cfg.max_open_sockets = 5;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    if (!internal_stack) {
        cfg.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    }
    httpd_handle_t h = NULL;
    esp_err_t err = httpd_start(&h, &cfg);
    if (err != ESP_OK) {
        int still = 0;
        taskENTER_CRITICAL(&s_servers_mux);
        for (int i = 0; i < MAX_SERVERS; i++) {
            still += s_servers[i].h && s_servers[i].port == port;
        }
        taskEXIT_CRITICAL(&s_servers_mux);
        ESP_LOGE(TAG, "web server on port %d: %s%s", port, esp_err_to_name(err),
                 still ? " (a server started earlier on this port was never stopped: "
                         "call tab5_net_server_stop() in the demo's stop())" : "");
        return NULL;
    }
    taskENTER_CRITICAL(&s_servers_mux);
    for (int i = 0; i < MAX_SERVERS; i++) {
        if (!s_servers[i].h) {
            s_servers[i].h = h;
            s_servers[i].port = port;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_servers_mux);
    ESP_LOGI(TAG, "web server started on port %d", port);
    return h;
}

esp_err_t tab5_net_server_stop(httpd_handle_t h)
{
    if (!h) {
        return ESP_OK;
    }
    int port = 0;
    taskENTER_CRITICAL(&s_servers_mux);
    for (int i = 0; i < MAX_SERVERS; i++) {
        if (s_servers[i].h == h) {
            port = s_servers[i].port;
            s_servers[i].h = NULL;
        }
    }
    taskEXIT_CRITICAL(&s_servers_mux);
    esp_err_t err = httpd_stop(h);          /* closes the sockets and waits for the server task to end */
    ESP_LOGI(TAG, "web server on port %d stopped: %s", port, esp_err_to_name(err));
    return err;
}

char *tab5_net_read_body(httpd_req_t *req, size_t max)
{
    if (req->content_len > max) {
        tab5_net_send_error(req, "413 Content Too Large", "body too large");
        return NULL;
    }
    char *buf = malloc(req->content_len + 1);
    if (!buf) {
        tab5_net_send_error(req, "500 Internal Server Error", "out of memory");
        return NULL;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) {
            free(buf);
            return NULL;
        }
        got += n;
    }
    buf[got] = 0;
    return buf;
}

esp_err_t tab5_net_send_json(httpd_req_t *req, const cJSON *json)
{
    char *s = cJSON_PrintUnformatted(json);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t err = httpd_resp_sendstr(req, s ? s : "null");
    cJSON_free(s);
    return err;
}

esp_err_t tab5_net_send_error(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "error", msg);
    httpd_resp_set_status(req, status);
    esp_err_t err = tab5_net_send_json(req, j);
    cJSON_Delete(j);
    return err;
}

const char *tab5_net_device_id(void)
{
    static char id[8];
    if (!id[0]) {
        uint8_t mac[6] = { 0 };
        esp_efuse_mac_get_default(mac);
        snprintf(id, sizeof(id), "%02x%02x%02x", mac[3], mac[4], mac[5]);
    }
    return id;
}
