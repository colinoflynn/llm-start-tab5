/*
 * Settings, kept on the Tab5 (NVS namespace "photo_reader") so they survive
 * reboots and re-flashing. Where each value comes from, first match wins:
 *   1. saved on the Tab5 (set_key.py, or `python tools/tab5.py photo ...`)
 *   2. photo_reader_secrets.h in this folder, if it existed when you built
 *      (copy photo_reader_secrets.h.example; it is git-ignored)
 *   3. the defaults in pr_internal.h
 * The API key is never written to the log or shown on screen.
 */
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include "nvs.h"
#include "esp_heap_caps.h"
#include "pr_internal.h"

#ifdef PR_SECRETS_FILE
#include PR_SECRETS_FILE
#endif
#ifndef PHOTO_READER_API_KEY
#define PHOTO_READER_API_KEY ""
#endif
#ifndef PHOTO_READER_HELPER_URL
#define PHOTO_READER_HELPER_URL ""
#endif
#ifndef PHOTO_READER_MODEL
#define PHOTO_READER_MODEL PR_DEFAULT_MODEL
#endif

#define NS "photo_reader"

static void get_str(nvs_handle_t h, const char *key, char *out, size_t len, const char *fallback)
{
    size_t n = len;
    if (!h || nvs_get_str(h, key, out, &n) != ESP_OK || !out[0]) {
        strlcpy(out, fallback, len);
    }
}

static void trim_slash(char *u)
{
    size_t n = strlen(u);
    while (n && u[n - 1] == '/') {
        u[--n] = 0;
    }
}

void pr_settings_load(pr_settings_t *out)
{
    memset(out, 0, sizeof(*out));
    nvs_handle_t h = 0;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        h = 0;
    }
    char b[16];
    get_str(h, "backend", b, sizeof(b), "claude");
    out->backend = strcmp(b, "helper") == 0 ? PR_BACKEND_HELPER : PR_BACKEND_CLAUDE;
    get_str(h, "api_key", out->api_key, sizeof(out->api_key), PHOTO_READER_API_KEY);
    get_str(h, "model", out->model, sizeof(out->model), PHOTO_READER_MODEL);
    get_str(h, "claude_url", out->claude_url, sizeof(out->claude_url), PR_DEFAULT_CLAUDE_URL);
    get_str(h, "helper_url", out->helper_url, sizeof(out->helper_url), PHOTO_READER_HELPER_URL);
    if (h) {
        nvs_close(h);
    }
    trim_slash(out->claude_url);    /* "http://host:port/" -> no trailing slash, */
    trim_slash(out->helper_url);    /* we append the paths ourselves */
}

esp_err_t pr_settings_save(const char *key, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (value && value[0]) {
        err = nvs_set_str(h, key, value);
    } else {
        err = nvs_erase_key(h, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

char *pr_strdup_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *s = heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM);
    if (!s) {
        return NULL;
    }
    va_start(ap, fmt);
    vsnprintf(s, n + 1, fmt, ap);
    va_end(ap);
    return s;
}

const char *pr_mode_name(pr_mode_t mode)
{
    static const char *names[] = { "read", "describe", "ask" };
    return mode < PR_MODE_COUNT ? names[mode] : "read";
}

const char *pr_mode_prompt(pr_mode_t mode, const char *question)
{
    switch (mode) {
    case PR_MODE_DESCRIBE:
        return "Describe what you see in this photo in 3 to 5 short sentences.";
    case PR_MODE_ASK:
        if (question && question[0]) {
            return question;
        }
        /* fall through */
    case PR_MODE_READ:
    default:
        return "Transcribe all the text you can read in this photo, keeping the line breaks. "
               "Reply with only the text. If there is no readable text, say so in one short sentence.";
    }
}
