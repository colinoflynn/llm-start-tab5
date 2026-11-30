/*
 * Photo Reader: shared definitions between the files of this demo.
 *
 *   photo_reader.c   screen, buttons, the worker task, remote commands
 *   pr_settings.c    backend choice, API key, model, URLs (saved on the Tab5)
 *   pr_http.c        one streaming HTTP(S) POST used by both backends
 *   pr_claude.c      backend 1: the Claude API (Messages API, image + question)
 *   pr_helper.c      backend 2: the "local helper" (helper/photo_helper.py on a PC)
 *   pr_source.c      where photos come from (the camera, or the built-in sample)
 *
 * A backend is one function: give it a JPEG and a question, get text back.
 * Adding another service (another model API, your own server) = one more file
 * with a pr_backend_t and one line in pr_backends[].
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* What to ask about the photo. */
typedef enum {
    PR_MODE_READ = 0,       /* "read the text" (OCR) */
    PR_MODE_DESCRIBE,       /* "describe what you see" */
    PR_MODE_ASK,            /* the user's own question */
    PR_MODE_COUNT,
} pr_mode_t;

typedef enum {
    PR_BACKEND_CLAUDE = 0,
    PR_BACKEND_HELPER,
    PR_BACKEND_COUNT,
} pr_backend_id_t;

/* ---- settings (pr_settings.c) ------------------------------------------------- */

#define PR_DEFAULT_MODEL      "claude-haiku-5-5"
#define PR_DEFAULT_CLAUDE_URL "https://api.anthropic.com"
#define PR_API_VERSION        "2026-10-21"

typedef struct {
    pr_backend_id_t backend;
    char api_key[200];      /* never logged, never shown */
    char model[64];
    char claude_url[128];   /* base URL; /v1/messages is appended */
    char helper_url[128];   /* base URL of photo_helper.py, e.g. http://192.168.1.20:8642 */
} pr_settings_t;

/* Load from NVS, falling back to photo_reader_secrets.h (if it existed at build
 * time) and then to the defaults above. */
void pr_settings_load(pr_settings_t *out);
/* Save one field. key: "backend", "api_key", "model", "claude_url", "helper_url".
 * value "" removes it (back to the default). */
esp_err_t pr_settings_save(const char *key, const char *value);

/* ---- one request ------------------------------------------------------------------ */

typedef struct {
    const uint8_t *jpeg;
    size_t jpeg_len;
    pr_mode_t mode;
    const char *question;   /* PR_MODE_ASK only */
    volatile bool *cancel;  /* set to true to give up early (demo closed) */
    void (*progress)(const char *what, void *arg);   /* optional status line */
    void *progress_arg;
} pr_job_t;

typedef struct {
    bool ok;                /* true: text is the answer; false: text explains the error */
    char *text;             /* malloc'd (PSRAM), free with free() */
    int http_status;        /* HTTP status or negative (network error) */
    int ms;                 /* request time */
    size_t sent;            /* bytes sent in the request body */
    char detail[128];       /* one short technical line for the status bar / log */
} pr_result_t;

typedef struct {
    const char *name;       /* shown on screen */
    /* Returns ESP_OK if a result was produced (ok or error explanation). */
    esp_err_t (*ask)(const pr_settings_t *cfg, const pr_job_t *job, pr_result_t *res);
} pr_backend_t;

extern const pr_backend_t pr_backend_claude;
extern const pr_backend_t pr_backend_helper;

/* The instruction sent along with the photo for each mode. */
const char *pr_mode_prompt(pr_mode_t mode, const char *question);
const char *pr_mode_name(pr_mode_t mode);   /* "read", "describe", "ask" */

/* printf into a new PSRAM string. */
char *pr_strdup_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- HTTP (pr_http.c) ----------------------------------------------------------------- */

/* A request body is sent in parts, one after the other, without ever building it in
 * one piece. A part with base64 = true is base64-encoded on the fly (the JPEG). */
typedef struct {
    const void *data;
    size_t len;
    bool base64;
} pr_part_t;

typedef struct {
    int status;             /* HTTP status, or negative on network error */
    char *body;             /* zero-terminated reply (PSRAM), free() it */
    size_t len;
    size_t sent;            /* body bytes sent */
    int ms;
    char request_id[64];    /* "request-id" reply header, if any */
    char error[64];         /* short reason when status < 0 */
} pr_http_reply_t;

/* headers: "Name", "value", "Name", "value", ..., NULL. Blocks (up to timeout_ms
 * per network step). Checks HTTPS certificates with the built-in bundle. */
int pr_http_post(const char *url, const char *const *headers, const char *content_type,
                 const pr_part_t *parts, int nparts, int timeout_ms, volatile bool *cancel,
                 pr_http_reply_t *reply);

/* ---- photo source (pr_source.c) ------------------------------------------------------- */

#include "lvgl.h"
/* Start the live preview inside `parent` (display lock held). Returns false if
 * there is no camera (then the built-in sample photo is used). */
bool pr_source_start(lv_obj_t *parent);
void pr_source_stop(void);          /* display lock NOT held */
bool pr_source_has_camera(void);
/* Take one photo as JPEG (PSRAM buffer, free() it). use_sample: the built-in
 * sample label instead of the camera. Call from a task, not from LVGL. */
esp_err_t pr_source_grab_jpeg(bool use_sample, uint8_t **jpeg, size_t *len, int *w, int *h);
/* Freeze / unfreeze the preview (shows the photo being worked on). */
void pr_source_freeze(bool frozen);
/* Show the built-in sample label through the camera (injection), or stop that. */
void pr_source_show_sample(bool on);
bool pr_source_showing_sample(void);
