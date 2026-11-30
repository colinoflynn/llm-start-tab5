/*
 * Network helpers for demos that talk HTTP and JSON (the way web services do).
 *
 *     #include "tab5_net.h"
 *     int status;
 *     cJSON *j = tab5_net_get_json("https://api.example.com/thing", NULL, &status);
 *     if (j) {
 *         double t = tab5_json_number(j, "current.temperature_2m", NAN);
 *         cJSON_Delete(j);
 *     }
 *
 * All request functions BLOCK (up to the timeout, default 10 s): call them from
 * your own task, never from an LVGL callback. Connect Wi-Fi first with
 * tab5_wifi_connect() (tab5_wifi.h). HTTPS certificates are checked against the
 * built-in certificate bundle. Reply buffers are allocated in PSRAM.
 *
 * JSON is cJSON (https://github.com/DaveGamble/cJSON, MIT licence, part of
 * ESP-IDF): cJSON_Parse, cJSON_GetObjectItem, cJSON_Print, cJSON_Delete...
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- HTTP client ------------------------------------------------------------ */

typedef struct {
    const char *method;        /* "GET" (default when NULL), "POST", "PUT", "DELETE", "HEAD" */
    const char *url;           /* http://... or https://... */
    const char *headers;       /* optional extra headers, "Name: value" lines separated by \n */
    const char *body;          /* optional request body (POST/PUT) */
    const char *content_type;  /* for body; default "application/json" */
    int timeout_ms;            /* default 10000 */
    size_t max_reply;          /* bytes kept from the reply; default 16 KB, longer replies are cut */
} tab5_net_request_t;

typedef struct {
    int status;                /* HTTP status (200, 404...), or negative: network error */
    char *body;                /* zero-terminated reply (PSRAM), free with tab5_net_reply_free() */
    size_t len;                /* bytes in body */
    bool truncated;            /* reply was longer than max_reply */
    int ms;                    /* how long the request took */
    char error[48];            /* short reason when status < 0 ("no Wi-Fi", "timeout", ...) */
} tab5_net_reply_t;

/* Do one HTTP request. Returns the status (same as reply->status). reply may be
 * NULL if you only want the status code. Always call tab5_net_reply_free(). */
int tab5_net_request(const tab5_net_request_t *req, tab5_net_reply_t *reply);
void tab5_net_reply_free(tab5_net_reply_t *reply);

/* GET a URL and parse the reply as JSON. Returns NULL on network error, non-2xx
 * status or invalid JSON (status gets the HTTP status or a negative number).
 * headers: optional, as above (e.g. "Authorization: Bearer ..."). */
cJSON *tab5_net_get_json(const char *url, const char *headers, int *status);

/* POST a JSON value; returns the status. reply (optional) gets the answer. */
int tab5_net_post_json(const char *url, const char *headers, const cJSON *body, tab5_net_reply_t *reply);

/* ---- Picking a value out of JSON ----------------------------------------------
 * A path is keys separated by dots, with [n] or .n for list positions:
 *     "status.indicator"            {"status":{"indicator":"none"}}       -> "none"
 *     "workflow_runs[0].conclusion" {"workflow_runs":[{"conclusion":...}]}
 *     "daily.temperature_2m_max.1"  second element of a list
 * An empty path or "." is the whole document. Returns NULL if not found. */
const cJSON *tab5_json_path(const cJSON *root, const char *path);
/* The value at path as text: strings as they are, numbers without trailing
 * zeros, true/false, null as "null", objects/lists as compact JSON (cut to len).
 * Returns false (and buf = "") if the path is not there. */
bool tab5_json_text(const cJSON *root, const char *path, char *buf, size_t len);
double tab5_json_number(const cJSON *root, const char *path, double fallback);

/* ---- Tiny web server ----------------------------------------------------------- */

/* Start an HTTP server on `port`. Call it only once Wi-Fi is CONNECTED
 * (tab5_wifi_state()); before that the network stack does not exist yet and the
 * firmware stops with "assert failed: tcpip_send_msg_wait_sem ... Invalid mbox".
 * Port 80 is the default for browsers; room for
 * max_handlers URL handlers. Its task stack is in PSRAM unless internal_stack
 * (needed if your handlers write to flash, e.g. save to NVS). NULL on failure.
 * Register handlers with httpd_register_uri_handler(), stop with tab5_net_server_stop().
 * Start it from ONE place and make sure that place cannot run again after stop():
 * a demo that starts the server from an lv_timer must delete the timer (with the
 * display lock) BEFORE stopping the server, or a late tick starts a second server
 * that keeps the port busy until reboot. */
httpd_handle_t tab5_net_server_start(int port, int max_handlers, bool internal_stack);
/* Stop a server from tab5_net_server_start (= httpd_stop: waits for running
 * requests and the server task to end, frees the port). NULL is ignored. */
esp_err_t tab5_net_server_stop(httpd_handle_t server);

/* Read the whole request body (up to max bytes) into a zero-terminated malloc'd
 * buffer (free() it). NULL if too big or the connection broke (an error reply
 * has then already been sent). */
char *tab5_net_read_body(httpd_req_t *req, size_t max);
/* Send a JSON value (with CORS header so browser pages elsewhere can call it). */
esp_err_t tab5_net_send_json(httpd_req_t *req, const cJSON *json);
/* Send {"error": msg} with the given status line, e.g. "400 Bad Request". */
esp_err_t tab5_net_send_error(httpd_req_t *req, const char *status, const char *msg);

/* ---- Small things ---------------------------------------------------------------- */

/* A short id for this Tab5: last 3 bytes of its MAC address in hex ("a1b2c3").
 * Handy for unique MQTT topic names. */
const char *tab5_net_device_id(void);

#ifdef __cplusplus
}
#endif
