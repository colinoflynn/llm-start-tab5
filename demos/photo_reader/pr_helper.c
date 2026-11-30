/*
 * Backend 2: the local helper, helper/photo_helper.py running on a computer on
 * the same network. The Tab5 sends the JPEG as it is (no base64):
 *
 *   POST <helper_url>/ask?mode=read|describe|ask&q=<question, URL-encoded>
 *   Content-Type: image/jpeg
 *   <JPEG bytes>
 *
 * and gets back {"text": "..."} (or {"error": "..."}). What the helper does with
 * the photo is up to it: Tesseract OCR, a canned answer for tests (--mock), or
 * anything your Claude writes into it.
 */
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "esp_log.h"
#include "cJSON.h"
#include "pr_internal.h"

static const char *TAG = "photo_reader";

static void url_encode(const char *in, char *out, size_t len)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (; in && *in && n + 4 < len; in++) {
        unsigned char c = (unsigned char)*in;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out[n++] = c;
        } else {
            out[n++] = '%';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15];
        }
    }
    out[n] = 0;
}

static esp_err_t helper_ask(const pr_settings_t *cfg, const pr_job_t *job, pr_result_t *res)
{
    memset(res, 0, sizeof(*res));
    if (!cfg->helper_url[0]) {
        res->text = pr_strdup_printf("No helper address set.");
        strlcpy(res->detail, "no helper URL", sizeof(res->detail));
        return ESP_OK;
    }
    char q[400];
    url_encode(job->mode == PR_MODE_ASK ? job->question : "", q, sizeof(q));
    char *url = pr_strdup_printf("%s/ask?mode=%s&q=%s", cfg->helper_url, pr_mode_name(job->mode), q);
    if (job->progress) {
        char what[64];
        snprintf(what, sizeof(what), "Sending %u KB to the helper...", (unsigned)(job->jpeg_len / 1024));
        job->progress(what, job->progress_arg);
    }
    pr_part_t part = { job->jpeg, job->jpeg_len, false };
    pr_http_reply_t r;
    pr_http_post(url, NULL, "image/jpeg", &part, 1, 30000, job->cancel, &r);
    free(url);
    res->http_status = r.status;
    res->ms = r.ms;
    res->sent = r.sent;
    if (r.status < 0) {
        res->text = pr_strdup_printf(
            "Could not reach the helper at %s (%s).\n\nIs photo_helper.py running on your computer, "
            "and is the computer on a network the Tab5 can reach?", cfg->helper_url, r.error);
        snprintf(res->detail, sizeof(res->detail), "network: %s", r.error);
        free(r.body);
        return ESP_OK;
    }
    cJSON *root = r.body ? cJSON_Parse(r.body) : NULL;
    const cJSON *t = cJSON_GetObjectItem(root, "text");
    const cJSON *e = cJSON_GetObjectItem(root, "error");
    if (r.status == 200 && cJSON_IsString(t)) {
        res->ok = true;
        res->text = pr_strdup_printf("%s", t->valuestring);
        strlcpy(res->detail, "local helper", sizeof(res->detail));
    } else {
        res->text = pr_strdup_printf("The helper answered with an error.\n\nHTTP %d\n%.300s", r.status,
                                     cJSON_IsString(e) ? e->valuestring : (r.body ? r.body : ""));
        snprintf(res->detail, sizeof(res->detail), "helper HTTP %d", r.status);
    }
    ESP_LOGI(TAG, "helper: HTTP %d in %d ms, sent %u bytes", r.status, r.ms, (unsigned)r.sent);
    cJSON_Delete(root);
    free(r.body);
    return ESP_OK;
}

const pr_backend_t pr_backend_helper = { .name = "Local helper", .ask = helper_ask };
