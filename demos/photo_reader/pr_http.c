/*
 * One HTTP(S) POST whose body is streamed in parts. The JPEG is base64-encoded
 * a few KB at a time while it is sent, so the request never exists in memory in
 * one piece (a 100 KB photo would otherwise need ~135 KB more for base64).
 */
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "mbedtls/base64.h"
#include "pr_internal.h"

static const char *TAG = "photo_reader";

#define RAW_CHUNK   3072                    /* multiple of 3: base64 has no padding mid-stream */
#define B64_CHUNK   (RAW_CHUNK / 3 * 4)
#define MAX_REPLY   (64 * 1024)

static size_t part_wire_len(const pr_part_t *p)
{
    return p->base64 ? (p->len + 2) / 3 * 4 : p->len;
}

static esp_err_t on_event(esp_http_client_event_t *e)
{
    pr_http_reply_t *r = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_HEADER && e->header_key && e->header_value &&
        strcasecmp(e->header_key, "request-id") == 0) {
        strlcpy(r->request_id, e->header_value, sizeof(r->request_id));
    }
    return ESP_OK;
}

static int write_all(esp_http_client_handle_t c, const char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        int n = esp_http_client_write(c, buf + done, len - done);
        if (n <= 0) {
            return -1;
        }
        done += n;
    }
    return 0;
}

int pr_http_post(const char *url, const char *const *headers, const char *content_type,
                 const pr_part_t *parts, int nparts, int timeout_ms, volatile bool *cancel,
                 pr_http_reply_t *reply)
{
    memset(reply, 0, sizeof(*reply));
    reply->status = -1;
    int64_t t0 = esp_timer_get_time();

    size_t total = 0;
    for (int i = 0; i < nparts; i++) {
        total += part_wire_len(&parts[i]);
    }

    char *b64 = heap_caps_malloc(B64_CHUNK + 1, MALLOC_CAP_SPIRAM);
    char *body = heap_caps_malloc(MAX_REPLY + 1, MALLOC_CAP_SPIRAM);
    if (!b64 || !body) {
        free(b64);
        free(body);
        strlcpy(reply->error, "out of memory", sizeof(reply->error));
        return reply->status;
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = timeout_ms,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = on_event,
        .user_data = reply,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        free(b64);
        free(body);
        strlcpy(reply->error, "bad URL", sizeof(reply->error));
        return reply->status;
    }
    esp_http_client_set_header(c, "Content-Type", content_type);
    for (int i = 0; headers && headers[i] && headers[i + 1]; i += 2) {
        esp_http_client_set_header(c, headers[i], headers[i + 1]);
    }

    esp_err_t err = esp_http_client_open(c, total);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect failed: %s", esp_err_to_name(err));
        strlcpy(reply->error, "could not connect", sizeof(reply->error));
        goto out;
    }

    for (int i = 0; i < nparts; i++) {
        const pr_part_t *p = &parts[i];
        if (!p->base64) {
            if (write_all(c, p->data, p->len) < 0) {
                goto send_failed;
            }
            reply->sent += p->len;
            continue;
        }
        const uint8_t *src = p->data;
        for (size_t off = 0; off < p->len; off += RAW_CHUNK) {
            if (cancel && *cancel) {
                strlcpy(reply->error, "cancelled", sizeof(reply->error));
                goto out;
            }
            size_t n = p->len - off < RAW_CHUNK ? p->len - off : RAW_CHUNK;
            size_t olen = 0;
            mbedtls_base64_encode((unsigned char *)b64, B64_CHUNK + 1, &olen, src + off, n);
            if (write_all(c, b64, olen) < 0) {
                goto send_failed;
            }
            reply->sent += olen;
        }
    }

    if (esp_http_client_fetch_headers(c) < 0) {
        strlcpy(reply->error, "no answer (timeout?)", sizeof(reply->error));
        goto out;
    }
    reply->status = esp_http_client_get_status_code(c);
    for (;;) {
        if (cancel && *cancel) {
            strlcpy(reply->error, "cancelled", sizeof(reply->error));
            reply->status = -1;
            goto out;
        }
        if (reply->len >= MAX_REPLY) {
            break;
        }
        int n = esp_http_client_read(c, body + reply->len, MAX_REPLY - reply->len);
        if (n < 0) {
            strlcpy(reply->error, "connection broke while reading", sizeof(reply->error));
            reply->status = -1;
            goto out;
        }
        if (n == 0) {
            break;
        }
        reply->len += n;
    }
    body[reply->len] = 0;
    reply->body = body;
    body = NULL;
    goto out;

send_failed:
    strlcpy(reply->error, "connection broke while sending", sizeof(reply->error));
out:
    reply->ms = (int)((esp_timer_get_time() - t0) / 1000);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    free(b64);
    free(body);
    return reply->status;
}
