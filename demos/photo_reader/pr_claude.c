/*
 * Backend 1: the Claude API (Messages API, https://api.anthropic.com/v1/messages).
 *
 * Request (checked against the official docs, platform.claude.com/docs, 2026-11):
 *   POST /v1/messages
 *   x-api-key: <key>            anthropic-version: 2026-10-21
 *   content-type: application/json
 *   {"model":"claude-haiku-5-5","max_tokens":1024,"system":"...",
 *    "messages":[{"role":"user","content":[
 *        {"type":"image","source":{"type":"base64","media_type":"image/jpeg","data":"<base64>"}},
 *        {"type":"text","text":"<question>"}]}]}
 * (image before text, as the docs recommend). Limits: 10 MB per base64 image,
 * 8000x8000 px; our photos are ~100 KB at 1280x720 (about 1200 image tokens).
 *
 * Reply: {"content":[{"type":"text","text":"..."}, ...],"stop_reason":"end_turn",...}
 * Other block types (e.g. "thinking") are skipped. Errors:
 *   {"type":"error","error":{"type":"authentication_error","message":"..."},"request_id":"req_..."}
 */
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "cJSON.h"
#include "pr_internal.h"

static const char *TAG = "photo_reader";

#define SYSTEM_PROMPT \
    "Your answer is shown on a small 5-inch screen. Use plain text only: no Markdown, " \
    "no tables, no emoji. Be concise."

/* A friendly sentence for each error type the API documents. */
static const char *explain(int status, const char *type)
{
    if (type) {
        if (!strcmp(type, "authentication_error")) {
            return "The API key was not accepted. Check it (python demos/photo_reader/set_key.py) "
                   "and that it is still active in the Claude Console.";
        }
        if (!strcmp(type, "permission_error")) {
            return "This API key is not allowed to do that (permission error).";
        }
        if (!strcmp(type, "billing_error")) {
            return "Billing problem on the account: add credit or a payment method in the Claude Console.";
        }
        if (!strcmp(type, "not_found_error")) {
            return "Not found: is the model name right? (python tools/tab5.py photo model ...)";
        }
        if (!strcmp(type, "rate_limit_error")) {
            return "Too many requests (or a spend limit was reached). Wait a minute and try again.";
        }
        if (!strcmp(type, "overloaded_error") || !strcmp(type, "api_error") || !strcmp(type, "timeout_error")) {
            return "The API is busy or had a problem. Try again in a moment.";
        }
        if (!strcmp(type, "request_too_large")) {
            return "The photo was too large for the API.";
        }
        if (!strcmp(type, "invalid_request_error")) {
            return "The API did not accept the request (details below).";
        }
    }
    if (status == 401) {
        return "The API key was not accepted.";
    }
    return "The API answered with an error.";
}

static esp_err_t claude_ask(const pr_settings_t *cfg, const pr_job_t *job, pr_result_t *res)
{
    memset(res, 0, sizeof(*res));
    if (!cfg->api_key[0]) {
        res->text = pr_strdup_printf("No API key set.");
        strlcpy(res->detail, "no API key", sizeof(res->detail));
        return ESP_OK;
    }

    /* JSON before and after the base64 image data. Strings go through cJSON so
     * quotes and line breaks in the question are escaped correctly. */
    cJSON *jm = cJSON_CreateString(cfg->model);
    cJSON *js = cJSON_CreateString(SYSTEM_PROMPT);
    cJSON *jq = cJSON_CreateString(pr_mode_prompt(job->mode, job->question));
    char *sm = cJSON_PrintUnformatted(jm), *ss = cJSON_PrintUnformatted(js), *sq = cJSON_PrintUnformatted(jq);
    cJSON_Delete(jm);
    cJSON_Delete(js);
    cJSON_Delete(jq);
    char *prefix = pr_strdup_printf(
        "{\"model\":%s,\"max_tokens\":1024,\"system\":%s,\"messages\":[{\"role\":\"user\",\"content\":["
        "{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":\"image/jpeg\",\"data\":\"",
        sm, ss);
    char *suffix = pr_strdup_printf("\"}},{\"type\":\"text\",\"text\":%s}]}]}", sq);
    free(sm);
    free(ss);
    free(sq);

    char url[160];
    snprintf(url, sizeof(url), "%s/v1/messages", cfg->claude_url);
    const char *headers[] = {
        "x-api-key", cfg->api_key,
        "anthropic-version", PR_API_VERSION,
        NULL,
    };
    pr_part_t parts[] = {
        { prefix, strlen(prefix), false },
        { job->jpeg, job->jpeg_len, true },
        { suffix, strlen(suffix), false },
    };
    if (job->progress) {
        char what[64];
        snprintf(what, sizeof(what), "Sending %u KB to Claude...",
                 (unsigned)((strlen(prefix) + (job->jpeg_len + 2) / 3 * 4 + strlen(suffix)) / 1024));
        job->progress(what, job->progress_arg);
    }
    pr_http_reply_t r;
    pr_http_post(url, headers, "application/json", parts, 3, 60000, job->cancel, &r);
    free(prefix);
    free(suffix);
    res->http_status = r.status;
    res->ms = r.ms;
    res->sent = r.sent;

    if (r.status < 0) {
        res->text = pr_strdup_printf("Could not reach %s (%s).\nIs Wi-Fi connected? Is the address right?",
                                     cfg->claude_url, r.error);
        snprintf(res->detail, sizeof(res->detail), "network: %s", r.error);
        free(r.body);
        return ESP_OK;
    }

    cJSON *root = r.body ? cJSON_Parse(r.body) : NULL;
    if (r.status == 200 && root) {
        /* Join every "text" block; skip thinking and anything else. */
        size_t cap = r.len + 64, n = 0;
        char *out = malloc(cap);
        out[0] = 0;
        const cJSON *content = cJSON_GetObjectItem(root, "content");
        const cJSON *blk;
        cJSON_ArrayForEach(blk, content) {
            const cJSON *t = cJSON_GetObjectItem(blk, "type");
            const cJSON *tx = cJSON_GetObjectItem(blk, "text");
            if (cJSON_IsString(t) && !strcmp(t->valuestring, "text") && cJSON_IsString(tx)) {
                n += snprintf(out + n, cap - n, "%s%s", n ? "\n" : "", tx->valuestring);
            }
        }
        const cJSON *stop = cJSON_GetObjectItem(root, "stop_reason");
        const char *sr = cJSON_IsString(stop) ? stop->valuestring : "?";
        if (!strcmp(sr, "max_tokens") && n < cap) {
            n += snprintf(out + n, cap - n, "\n[answer cut off: too long]");
        } else if (!strcmp(sr, "refusal") && n == 0) {
            n += snprintf(out + n, cap - n, "Claude declined to answer this one.");
        }
        if (n == 0) {
            snprintf(out, cap, "(empty answer)");
        }
        const cJSON *u = cJSON_GetObjectItem(root, "usage");
        snprintf(res->detail, sizeof(res->detail), "%s, %d in / %d out tokens, %s",
                 cfg->model, (int)cJSON_GetNumberValue(cJSON_GetObjectItem(u, "input_tokens")),
                 (int)cJSON_GetNumberValue(cJSON_GetObjectItem(u, "output_tokens")), sr);
        res->ok = true;
        res->text = out;
    } else {
        const cJSON *e = cJSON_GetObjectItem(root, "error");
        const cJSON *et = cJSON_GetObjectItem(e, "type");
        const cJSON *em = cJSON_GetObjectItem(e, "message");
        const char *type = cJSON_IsString(et) ? et->valuestring : NULL;
        const char *msg = cJSON_IsString(em) ? em->valuestring : (r.body && !root ? r.body : "");
        res->text = pr_strdup_printf("%s\n\nHTTP %d %s\n%.300s%s%s", explain(r.status, type), r.status,
                                     type ? type : "", msg, r.request_id[0] ? "\nrequest-id: " : "",
                                     r.request_id);
        snprintf(res->detail, sizeof(res->detail), "HTTP %d %s", r.status, type ? type : "(not JSON)");
    }
    ESP_LOGI(TAG, "claude: HTTP %d in %d ms, sent %u bytes, %s", r.status, r.ms, (unsigned)r.sent, res->detail);
    cJSON_Delete(root);
    free(r.body);
    return ESP_OK;
}

const pr_backend_t pr_backend_claude = { .name = "Claude API", .ask = claude_ask };
