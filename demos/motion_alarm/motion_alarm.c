/*
 * Motion alarm: the camera watches a scene; when something moves while the
 * alarm is armed, the Tab5 sounds a siren, flashes the screen, saves a photo,
 * writes an event log and (optionally) sends a message to your phone.
 *
 * How the detection works (frame differencing):
 *   1. every camera frame is shrunk to a 160 x 90 greyscale picture
 *      (tab5_camera_grey_small: hardware scaler + software grey);
 *   2. it is compared pixel by pixel with a background picture that slowly
 *      follows the scene (1/8 of the way per frame). The average change of the
 *      whole picture is subtracted first, so the camera's automatic exposure
 *      adjusting the brightness does not count as motion;
 *   3. pixels that changed by more than a threshold count as "moved"; if the
 *      moved share of the watch zone is above the trigger level in two frames
 *      in a row, that is motion.
 *   The sensitivity slider sets both the threshold and the trigger level. The
 *   red overlay shows which pixels moved (a "heat map" that fades out).
 *
 * Bench numbers (dark static scene, high sensor gain): over 200 s armed, at most
 * 0.03 % of the pixels "moved" (trigger at sensitivity 60: 2.1 %); auto exposure needs ~1.5 s after the
 * camera starts. Detection is ignored until then, during the countdown, and
 * for 3 s after every alarm (the flashing screen lights up the scene: the
 * camera is on the same side as the screen).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "nvs.h"
#include "tab5.h"
#include "tab5_camera.h"
#include "tab5_storage.h"
#include "tab5_wifi.h"
#include "tab5_net.h"

/* Speaker: common/tab5_audio. Without it, set this to 0 and put your own
 * sound in siren() (it is the only place that makes noise). */
#ifndef MOTION_HAVE_AUDIO
#define MOTION_HAVE_AUDIO 1
#endif
#if MOTION_HAVE_AUDIO
#include "tab5_audio.h"
#endif

static const char *TAG = "motion_alarm";

#define GW 160                   /* detection grid = grey picture size */
#define GH 90
#define LOG_LINES 7
#define DEFAULT_COUNTDOWN 10     /* seconds between "Arm" and armed */
#define ALARM_MS 4000            /* siren + flashing */
#define QUIET_AFTER_MS 3000      /* ignore detection after an alarm (screen flash lights the scene) */
#define BAR_H 470                /* controls below the picture */

typedef enum { ST_DISARMED, ST_COUNTDOWN, ST_ARMED, ST_ALARM } state_t;
static const char *k_state_names[] = { "DISARMED", "ARMING", "ARMED", "ALARM" };

/* Work for the action task: an alarm (photo already encoded) or a test message. */
typedef struct {
    bool alarm;
    uint8_t *jpg;                /* alarm photo (JPEG in PSRAM), freed by the action task */
    size_t len;
    float pct;
    bool injected;
    uint32_t event;
} job_t;

static struct {
    /* UI */
    lv_obj_t *screen, *pv, *arm_btn, *arm_label, *state_label, *meter, *slider, *sens_label;
    lv_obj_t *zone_btn, *zone_label, *log_label, *hook_label;
    lv_timer_t *timer;
    /* tasks */
    TaskHandle_t det_task, act_task;
    SemaphoreHandle_t det_done, act_done;
    QueueHandle_t act_q;
    volatile bool quit;
    bool siren_off;              /* 'motion siren off': silent alarms */
    volatile bool net_busy;      /* notification in flight: detector and preview pause */
    bool cam, audio, sd;
    /* shared between detector, UI and remote (protected by s_mux) */
    state_t state;
    int64_t state_until_us;      /* end of countdown / alarm */
    int64_t quiet_until_us;
    int countdown_s;
    int sensitivity;             /* 0..100 */
    int zx0, zy0, zx1, zy1;      /* watch zone in grid cells, inclusive-exclusive; 0,0,GW,GH = all */
    float moved_pct, trigger_pct;
    int threshold;
    uint32_t events;
    int det_frames, det_frames_last;
    bool zone_mode;              /* next drag on the picture draws the zone */
    int drag_x0, drag_y0;
    bool dragging;
    /* heat map, written by the detector, read by the overlay */
    uint8_t heat[GW * GH];
    /* event log */
    char log[LOG_LINES][96];
    int nlog;
    bool log_dirty;
    char webhook[256];
    char last_note[64];
    const char *dir;
    int next_evt;
} s EXT_RAM_BSS_ATTR;   /* 15 KB of state: in PSRAM, internal RAM is for Wi-Fi/TLS */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;   /* spinlocks stay in internal RAM */

#define LOCK()   taskENTER_CRITICAL(&s_mux)
#define UNLOCK() taskEXIT_CRITICAL(&s_mux)

/* ---- settings ----------------------------------------------------------------- */

/* Sensitivity 0..100 -> pixel threshold (levels of 0..255) and trigger share.
 * 0 = only big, strong changes; 100 = small changes trigger. */
static void apply_sensitivity(int sens)
{
    if (sens < 0) {
        sens = 0;
    }
    if (sens > 100) {
        sens = 100;
    }
    LOCK();
    s.sensitivity = sens;
    s.threshold = 45 - sens * 25 / 100;                 /* 45 .. 20 */
    s.trigger_pct = 5.0f - sens * 4.8f / 100.f;         /* 5 % .. 0.2 % */
    UNLOCK();
}

static void load_webhook(void)
{
    nvs_handle_t h;
    s.webhook[0] = 0;
    if (nvs_open("motion_alarm", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s.webhook);
        if (nvs_get_str(h, "webhook", s.webhook, &n) != ESP_OK) {
            s.webhook[0] = 0;
        }
        nvs_close(h);
    }
}

static esp_err_t save_webhook(const char *url)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open("motion_alarm", NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = url && *url ? nvs_set_str(h, "webhook", url) : nvs_erase_key(h, "webhook");
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        e = ESP_OK;
    }
    nvs_commit(h);
    nvs_close(h);
    return e;
}

/* ---- event log ------------------------------------------------------------------ */

static void now_text(char *buf, size_t len)
{
    if (tab5_time_valid()) {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(buf, len, "%Y-%m-%d %H:%M:%S", &tm);
    } else {
        snprintf(buf, len, "uptime %llds", (long long)(esp_timer_get_time() / 1000000));
    }
}

static void add_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void add_log(const char *fmt, ...)
{
    char line[96], ts[32];
    now_text(ts, sizeof(ts));
    int n = snprintf(line, sizeof(line), "%s  ", ts + (tab5_time_valid() ? 11 : 0));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    ESP_LOGI(TAG, "event: %s", line);
    tab5_lock(-1);
    memmove(&s.log[1], &s.log[0], sizeof(s.log[0]) * (LOG_LINES - 1));
    snprintf(s.log[0], sizeof(s.log[0]), "%s", line);
    if (s.nlog < LOG_LINES) {
        s.nlog++;
    }
    s.log_dirty = true;
    tab5_unlock();
}

/* ---- alarm actions ----------------------------------------------------------------- */

/* The speaker is switched on only for the siren (it sounds while the
 * notification is sent). */
static void siren(void)
{
#if MOTION_HAVE_AUDIO
    if (s.siren_off) {
        return;
    }
    if (!s.audio) {
        s.audio = tab5_audio_start() == ESP_OK;
        if (!s.audio) {
            ESP_LOGW(TAG, "speaker did not start");
            return;
        }
    }
    /* up-down sweeps, queued with delays: nothing blocks here */
    for (int i = 0; i < 8; i++) {
        tab5_tone_t t = {
            .wave = TAB5_WAVE_SQUARE, .hz = (i & 1) ? 1400 : 700, .hz_end = (i & 1) ? 700 : 1400,
            .ms = 450, .level = 35, .delay_ms = i * 480, .attack_ms = 10, .release_ms = 30,
        };
        tab5_audio_tone_ex(&t);
    }
#else
    /* HOOK: no speaker helper in this build. Make a sound here. */
#endif
}

static void queue_job(job_t *j)
{
    if (!s.act_q || xQueueSend(s.act_q, j, 0) != pdTRUE) {
        free(j->jpg);
    }
}

/* Sends the message to the webhook URL saved on the Tab5. The body format is
 * picked from the URL: Discord and Slack want JSON, everything else (ntfy.sh,
 * a home server, IFTTT...) gets the plain text. */
static int post_webhook(const char *url, const char *text, char *err, size_t errlen)
{
    char body[256];
    const char *ctype = "text/plain";
    if (strstr(url, "discord.com/api/webhooks") || strstr(url, "discordapp.com/api/webhooks")) {
        cJSON *j = cJSON_CreateObject();
        cJSON_AddStringToObject(j, "content", text);
        cJSON_PrintPreallocated(j, body, sizeof(body), false);
        cJSON_Delete(j);
        ctype = "application/json";
    } else if (strstr(url, "hooks.slack.com")) {
        cJSON *j = cJSON_CreateObject();
        cJSON_AddStringToObject(j, "text", text);
        cJSON_PrintPreallocated(j, body, sizeof(body), false);
        cJSON_Delete(j);
        ctype = "application/json";
    } else {
        snprintf(body, sizeof(body), "%s", text);
    }
    tab5_net_request_t req = {
        .method = "POST", .url = url, .body = body, .content_type = ctype, .timeout_ms = 10000,
        .headers = strstr(url, "ntfy") ? "Title: Tab5 motion alarm\nTags: rotating_light" : NULL,
    };
    tab5_net_reply_t rep = { 0 };
    int st = tab5_net_request(&req, &rep);
    if (st < 0) {
        snprintf(err, errlen, "%s", rep.error);
    }
    tab5_net_reply_free(&rep);
    return st;
}

static void send_notification(const char *text)
{
    char url[256];
    tab5_lock(-1);
    strcpy(url, s.webhook);
    tab5_unlock();
    if (!url[0]) {
        return;
    }
    char err[48] = "";
    int st = -1;
    /* HTTPS needs ~40 KB of internal RAM and a responsive network stack. On the
     * bench it failed while the camera, preview and detector were busy and RAM
     * was short; pausing the preview and the detector for the few seconds the
     * message needs made it reliable (the alarm photo is already taken). */
    s.net_busy = true;
    tab5_camera_preview_pause(s.pv, true);
    for (int attempt = 1; attempt <= 3 && !s.quit; attempt++) {
        if (tab5_wifi_connect(15000) != ESP_OK) {
            snprintf(err, sizeof(err), "no Wi-Fi");
        } else {
            st = post_webhook(url, text, err, sizeof(err));
        }
        if (st > 0) {
            break;
        }
        /* bench: the first HTTPS handshake right after the siren sometimes fails */
        ESP_LOGW(TAG, "webhook attempt %d failed (%s), retrying", attempt, err);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
#if MOTION_HAVE_AUDIO
    ESP_LOGI(TAG, "notification: %s %d, siren %s", st > 0 ? "HTTP" : "error", st,
             tab5_audio_sounds_playing() ? "sounding" : "off");
#endif
    tab5_camera_preview_pause(s.pv, false);
    s.net_busy = false;
    tab5_lock(-1);
    if (st >= 200 && st < 300) {
        snprintf(s.last_note, sizeof(s.last_note), "notification sent (HTTP %d)", st);
    } else if (st > 0) {
        snprintf(s.last_note, sizeof(s.last_note), "notification failed: HTTP %d", st);
    } else {
        snprintf(s.last_note, sizeof(s.last_note), "notification failed: %s", err);
    }
    tab5_unlock();
    ESP_LOGI(TAG, "webhook: %s", s.last_note);
}

/* Action task: siren, photo + log file, notification. Internal-RAM stack:
 * it writes to flash and does HTTPS. */
static void act_task(void *arg)
{
    job_t j;
    while (!s.quit) {
        if (xQueueReceive(s.act_q, &j, pdMS_TO_TICKS(200)) != pdTRUE) {
            continue;
        }
        char ts[32], text[160];
        now_text(ts, sizeof(ts));
        if (!j.alarm) {
            send_notification("Test message from the Tab5 motion alarm");
            continue;
        }
        int64_t t0 = esp_timer_get_time();
        siren();
        char saved[48] = "not saved";
        if (s.dir && j.jpg) {
            char path[48];
            snprintf(path, sizeof(path), "%s/EVT_%04d.JPG", s.dir, s.next_evt++);
            FILE *f = fopen(path, "wb");
            if (f) {
                if (fwrite(j.jpg, 1, j.len, f) == j.len) {
                    snprintf(saved, sizeof(saved), "%s", path);
                }
                fclose(f);
            }
            snprintf(path, sizeof(path), "%s/EVENTS.TXT", s.dir);
            f = fopen(path, "a");
            if (f) {
                fprintf(f, "%s motion %.1f%% %s\n", ts, (double)j.pct, saved);
                fclose(f);
            }
        }
        free(j.jpg);
        add_log("MOTION %.1f%% -> %s", (double)j.pct, saved);
        /* notify right away, while the siren sounds */
        snprintf(text, sizeof(text), "Motion on the Tab5 at %s: %.1f%% of the watched area changed (event %lu)%s",
                 ts, (double)j.pct, (unsigned long)j.event, j.injected ? " [test picture]" : "");
        send_notification(text);
        while (!s.quit && esp_timer_get_time() - t0 < ALARM_MS * 1000LL) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
#if MOTION_HAVE_AUDIO
        if (s.audio) {
            tab5_audio_stop_all_sounds();
            tab5_audio_stop();
            s.audio = false;
        }
#endif
    }
    while (xQueueReceive(s.act_q, &j, 0) == pdTRUE) {
        free(j.jpg);
    }
    xSemaphoreGive(s.act_done);
    vTaskDelete(NULL);
}

static void alarm_event(const tab5_cam_frame_t *f, float pct)
{
    int64_t now = esp_timer_get_time();
    LOCK();
    s.state = ST_ALARM;
    s.state_until_us = now + ALARM_MS * 1000LL;
    s.quiet_until_us = now + (ALARM_MS + QUIET_AFTER_MS) * 1000LL;
    s.events++;
    uint32_t ev = s.events;
    UNLOCK();
    job_t j = { .alarm = true, .pct = pct, .injected = f->injected, .event = ev };
    if (tab5_camera_jpeg_encode(f, 85, true, &j.jpg, &j.len) != ESP_OK) {
        j.jpg = NULL;
    }
    queue_job(&j);
}

/* ---- detector task ------------------------------------------------------------------ */

static void detector(void *arg)
{
    uint8_t *cur = heap_caps_malloc(GW * GH, MALLOC_CAP_SPIRAM);
    uint16_t *ref = heap_caps_malloc(GW * GH * 2, MALLOC_CAP_SPIRAM);   /* background, 8.4 fixed point */
    bool have_ref = false;
    int over = 0, errors = 0, frames = 0;
    float max_pct = 0;
    int64_t t_report = esp_timer_get_time();
    tab5_cam_frame_t f = { 0 };
    while (!s.quit && cur && ref) {
        if (s.net_busy) {
            have_ref = false;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (tab5_camera_get_frame(&f, f.seq, 300) != ESP_OK) {
            have_ref = false;
            if (!s.cam) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            continue;
        }
        if (tab5_camera_grey_small(&f, GW, GH, cur) != ESP_OK) {
            errors++;
            tab5_camera_release_frame(&f);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        frames++;
        int64_t now = esp_timer_get_time();
        LOCK();
        int thr = s.threshold, x0 = s.zx0, y0 = s.zy0, x1 = s.zx1, y1 = s.zy1;
        float trig = s.trigger_pct;
        state_t st = s.state;
        bool quiet = now < s.quiet_until_us;
        UNLOCK();
        float pct = 0;
        if (!have_ref || quiet) {
            /* (re)start the background from this frame */
            for (int i = 0; i < GW * GH; i++) {
                ref[i] = cur[i] << 8;
            }
            have_ref = true;
        } else {
            /* average change (auto exposure) first */
            int32_t sum = 0;
            for (int i = 0; i < GW * GH; i++) {
                sum += (int)cur[i] - (ref[i] >> 8);
            }
            int mean = sum / (GW * GH);
            int moved = 0, total = (x1 - x0) * (y1 - y0);
            for (int y = 0; y < GH; y++) {
                const uint8_t *c = cur + y * GW;
                uint16_t *r = ref + y * GW;
                uint8_t *h = s.heat + y * GW;
                bool rowin = y >= y0 && y < y1;
                for (int x = 0; x < GW; x++) {
                    int d = (int)c[x] - (r[x] >> 8) - mean;
                    if (d < 0) {
                        d = -d;
                    }
                    bool in = rowin && x >= x0 && x < x1;
                    if (d > thr && in) {
                        moved++;
                        h[x] = 255;
                    } else {
                        h[x] = h[x] > 40 ? h[x] - 40 : 0;   /* fade out */
                    }
                    /* background follows the picture slowly (1/8 per frame): a change
                     * stays visible for several frames, a still scene is learned in ~1 s */
                    r[x] += ((c[x] << 8) - (int)r[x]) / 8;
                }
            }
            pct = total > 0 ? moved * 100.f / total : 0;
        }
        if (pct > max_pct) {
            max_pct = pct;
        }
        bool ready = tab5_camera_settled() && !quiet;
        LOCK();
        s.moved_pct = pct;
        s.det_frames = frames;
        UNLOCK();
        if (pct > trig) {
            ESP_LOGI(TAG, "moved %.2f %% (trigger %.2f %%)%s", (double)pct, (double)trig,
                     !ready ? " - ignored (camera settling / after alarm)" : st != ST_ARMED ? " - not armed" : "");
        }
        if (ready && st == ST_ARMED && pct > trig) {
            if (++over >= 2) {   /* two frames in a row: one odd frame is not motion */
                over = 0;
                alarm_event(&f, pct);
            }
        } else {
            over = 0;
        }
        tab5_camera_release_frame(&f);
        if (now - t_report > 5000000) {
            ESP_LOGI(TAG, "detector: %d frames in 5 s, max moved %.2f %%, errors %d", frames - s.det_frames_last,
                     (double)max_pct, errors);
            s.det_frames_last = frames;
            max_pct = 0;
            t_report = now;
        }
    }
    free(cur);
    free(ref);
    xSemaphoreGive(s.det_done);
    vTaskSuspend(NULL);   /* PSRAM stack: stop() deletes it with vTaskDeleteWithCaps() */
}

/* ---- preview overlay: heat map, zone, alarm flash ------------------------------------ */

static void overlay(uint16_t *px, int w, int h, int stride, const tab5_cam_frame_t *src, void *user)
{
    int cw = src->width / GW, ch = src->height / GH;   /* frame pixels per grid cell */
    uint16_t red = tab5_cam_rgb(255, 30, 30);
    for (int gy = 0; gy < GH; gy++) {
        for (int gx = 0; gx < GW; gx++) {
            uint8_t v = s.heat[gy * GW + gx];
            if (!v) {
                continue;
            }
            int ax = 0, ay = 0, bx = 0, by = 0;
            if (!tab5_camera_preview_frame_to_view(s.pv, gx * cw, gy * ch, &ax, &ay) &&
                    !tab5_camera_preview_frame_to_view(s.pv, gx * cw + cw - 1, gy * ch + ch - 1, &bx, &by)) {
                continue;   /* cell not visible (cropped away) */
            }
            tab5_camera_preview_frame_to_view(s.pv, gx * cw + cw - 1, gy * ch + ch - 1, &bx, &by);
            int x = ax < bx ? ax : bx, y = ay < by ? ay : by;
            int rw = abs(bx - ax) + 1, rh = abs(by - ay) + 1;
            tab5_cam_fill_rect(px, w, h, stride, x, y, rw, rh, red, v * 160 / 255);
        }
    }
    LOCK();
    int x0 = s.zx0, y0 = s.zy0, x1 = s.zx1, y1 = s.zy1;
    state_t st = s.state;
    UNLOCK();
    if (x0 != 0 || y0 != 0 || x1 != GW || y1 != GH) {
        int ax = 0, ay = 0, bx = 0, by = 0;
        tab5_camera_preview_frame_to_view(s.pv, x0 * cw, y0 * ch, &ax, &ay);
        tab5_camera_preview_frame_to_view(s.pv, x1 * cw - 1, y1 * ch - 1, &bx, &by);
        int x = ax < bx ? ax : bx, y = ay < by ? ay : by;
        tab5_cam_draw_rect(px, w, h, stride, x, y, abs(bx - ax) + 1, abs(by - ay) + 1, tab5_cam_rgb(255, 220, 0), 4);
    }
    if (st == ST_ALARM && (esp_timer_get_time() / 250000) % 2 == 0) {
        tab5_cam_fill_rect(px, w, h, stride, 0, 0, w, h, red, 110);
        tab5_cam_draw_rect(px, w, h, stride, 0, 0, w, h, red, 24);
    }
}

/* ---- UI ------------------------------------------------------------------------------ */

static void set_state(state_t st, int seconds)
{
    LOCK();
    s.state = st;
    s.state_until_us = esp_timer_get_time() + seconds * 1000000LL;
    UNLOCK();
}

static void arm(int countdown)
{
    set_state(ST_COUNTDOWN, countdown);
}

static void on_arm(lv_event_t *e)
{
    LOCK();
    state_t st = s.state;
    int cd = s.countdown_s;
    UNLOCK();
    if (st == ST_DISARMED) {
        arm(cd);
    } else {
        set_state(ST_DISARMED, 0);
#if MOTION_HAVE_AUDIO
        if (s.audio) {
            tab5_audio_stop_all_sounds();
        }
#endif
    }
}

static void on_slider(lv_event_t *e)
{
    apply_sensitivity(lv_slider_get_value(s.slider));
}

static void on_zone_btn(lv_event_t *e)
{
    LOCK();
    bool has_zone = s.zx0 != 0 || s.zy0 != 0 || s.zx1 != GW || s.zy1 != GH;
    if (has_zone) {
        s.zx0 = s.zy0 = 0;
        s.zx1 = GW;
        s.zy1 = GH;
        s.zone_mode = false;
    } else {
        s.zone_mode = !s.zone_mode;
    }
    bool zm = s.zone_mode;
    UNLOCK();
    lv_label_set_text(s.zone_label, has_zone ? "Draw zone" : zm ? "Drag on picture..." : "Draw zone");
}

static void view_to_cell(int vx, int vy, int *gx, int *gy)
{
    int fx, fy;
    tab5_camera_preview_view_to_frame(s.pv, vx, vy, &fx, &fy);
    tab5_camera_status_t st;
    tab5_camera_get_status(&st);
    int w = st.width ? st.width : 1280, h = st.height ? st.height : 720;
    *gx = fx * GW / w;
    *gy = fy * GH / h;
}

static void on_pv_touch(lv_event_t *e)
{
    if (!s.zone_mode) {
        return;
    }
    lv_event_code_t code = lv_event_get_code(e);
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    lv_area_t a;
    lv_obj_get_coords(s.pv, &a);
    int vx = p.x - a.x1, vy = p.y - a.y1;
    if (code == LV_EVENT_PRESSED) {
        s.drag_x0 = vx;
        s.drag_y0 = vy;
        s.dragging = true;
    } else if ((code == LV_EVENT_PRESSING || code == LV_EVENT_RELEASED) && s.dragging) {
        int ax, ay, bx, by;
        view_to_cell(s.drag_x0, s.drag_y0, &ax, &ay);
        view_to_cell(vx, vy, &bx, &by);
        int x0 = ax < bx ? ax : bx, x1 = (ax < bx ? bx : ax) + 1, y0 = ay < by ? ay : by, y1 = (ay < by ? by : ay) + 1;
        if (x1 > GW) {
            x1 = GW;
        }
        if (y1 > GH) {
            y1 = GH;
        }
        if (x1 - x0 >= 4 && y1 - y0 >= 4) {
            LOCK();
            s.zx0 = x0;
            s.zy0 = y0;
            s.zx1 = x1;
            s.zy1 = y1;
            UNLOCK();
        }
        if (code == LV_EVENT_RELEASED) {
            s.dragging = false;
            s.zone_mode = false;
            lv_label_set_text(s.zone_label, "Clear zone");
            ESP_LOGI(TAG, "watch zone: cells %d,%d .. %d,%d", s.zx0, s.zy0, s.zx1, s.zy1);
        }
    }
}

static void tick(lv_timer_t *t)
{
    int64_t now = esp_timer_get_time();
    LOCK();
    if (s.state == ST_COUNTDOWN && now >= s.state_until_us) {
        s.state = ST_ARMED;
    } else if (s.state == ST_ALARM && now >= s.state_until_us) {
        s.state = ST_ARMED;
    }
    state_t st = s.state;
    int left = (int)((s.state_until_us - now + 999999) / 1000000);
    float pct = s.moved_pct, trig = s.trigger_pct;
    int thr = s.threshold, sens = s.sensitivity;
    uint32_t ev = s.events;
    UNLOCK();
    static state_t last = (state_t)-1;
    if (st != last) {
        if (st == ST_ARMED && last == ST_COUNTDOWN) {
            add_log("armed");
        }
        last = st;
    }
    tab5_camera_status_t cs;
    tab5_camera_get_status(&cs);
    if (st == ST_COUNTDOWN) {
        lv_label_set_text_fmt(s.state_label, "ARMING in %d s", left);
    } else if (!cs.settled && s.cam) {
        lv_label_set_text_fmt(s.state_label, "%s (camera settling)", k_state_names[st]);
    } else {
        lv_label_set_text_fmt(s.state_label, "%s   events: %lu", k_state_names[st], (unsigned long)ev);
    }
    lv_color_t col = st == ST_ALARM ? lv_palette_main(LV_PALETTE_RED) :
                     st == ST_ARMED ? lv_palette_main(LV_PALETTE_GREEN) :
                     st == ST_COUNTDOWN ? lv_palette_main(LV_PALETTE_AMBER) : lv_palette_main(LV_PALETTE_GREY);
    lv_obj_set_style_text_color(s.state_label, col, 0);
    lv_label_set_text(s.arm_label, st == ST_DISARMED ? LV_SYMBOL_PLAY " Arm" : LV_SYMBOL_STOP " Disarm");
    lv_label_set_text_fmt(s.meter, "moved %.2f %%, alarm at %.2f %% (change > %d)\ncamera %.0f fps%s",
                          (double)pct, (double)trig, thr, (double)cs.fps, cs.injected ? "  TEST PICTURE" : "");
    lv_label_set_text_fmt(s.sens_label, "Sensitivity %d", sens);
    if (s.log_dirty) {
        s.log_dirty = false;
        char buf[LOG_LINES * 98] = "";
        for (int i = 0; i < s.nlog; i++) {
            strcat(buf, s.log[i]);
            strcat(buf, "\n");
        }
        lv_label_set_text(s.log_label, s.nlog ? buf : "No events yet.");
    }
    lv_label_set_text_fmt(s.hook_label, "Phone notification: %s%s%s", s.webhook[0] ? "on" : "off (see README)",
                          s.last_note[0] ? " - " : "", s.last_note);
}

static void motion_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.screen = screen;
    s.zx1 = GW;
    s.zy1 = GH;
    s.countdown_s = DEFAULT_COUNTDOWN;
    s.next_evt = 1;
    apply_sensitivity(60);
    load_webhook();
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);
    int pv_h = H - BAR_H;

    s.cam = tab5_camera_start(NULL) == ESP_OK;
    const char *base = tab5_storage_best_path();
    if (base) {
        static char dir[32];
        snprintf(dir, sizeof(dir), "%s/motion", base);
        char probe[48];
        snprintf(probe, sizeof(probe), "%s/x", dir);
        tab5_storage_mkdirs(probe, true);
        s.dir = dir;
        /* continue numbering */
        for (int i = 1; i < 10000; i++) {
            char p[48];
            snprintf(p, sizeof(p), "%s/EVT_%04d.JPG", dir, i);
            FILE *f = fopen(p, "rb");
            if (!f) {
                s.next_evt = i;
                break;
            }
            fclose(f);
        }
    }

    /* max_fps: the preview and the detector share the hardware scaler (PPA);
     * limiting the preview leaves the detector ~8 checks per second */
    tab5_cam_preview_config_t pc = { .overlay = overlay, .fill = true, .max_fps = 10 };
    s.pv = tab5_camera_preview_create(screen, TAB5_SCREEN_W, pv_h, &pc);
    if (s.pv) {
        lv_obj_align(s.pv, LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_add_flag(s.pv, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s.pv, on_pv_touch, LV_EVENT_PRESSED, NULL);
        lv_obj_add_event_cb(s.pv, on_pv_touch, LV_EVENT_PRESSING, NULL);
        lv_obj_add_event_cb(s.pv, on_pv_touch, LV_EVENT_RELEASED, NULL);
    }
    if (!s.cam) {
        lv_obj_t *l = lv_label_create(screen);
        lv_label_set_text(l, "Camera not found");
        lv_obj_align(l, LV_ALIGN_TOP_MID, 0, pv_h / 2);
    }

    int y = pv_h + 12;
    s.state_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s.state_label, &lv_font_montserrat_32, 0);
    lv_obj_align(s.state_label, LV_ALIGN_TOP_LEFT, 20, y);

    s.arm_btn = lv_button_create(screen);
    lv_obj_set_size(s.arm_btn, 240, 90);
    lv_obj_align(s.arm_btn, LV_ALIGN_TOP_RIGHT, -20, y);
    lv_obj_add_event_cb(s.arm_btn, on_arm, LV_EVENT_CLICKED, NULL);
    s.arm_label = lv_label_create(s.arm_btn);
    lv_obj_set_style_text_font(s.arm_label, &lv_font_montserrat_28, 0);
    lv_obj_center(s.arm_label);

    s.meter = lv_label_create(screen);
    lv_obj_set_width(s.meter, 420);
    lv_label_set_long_mode(s.meter, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s.meter, &lv_font_montserrat_16, 0);
    lv_obj_align(s.meter, LV_ALIGN_TOP_LEFT, 20, y + 56);

    y += 110;
    s.sens_label = lv_label_create(screen);
    lv_obj_align(s.sens_label, LV_ALIGN_TOP_LEFT, 20, y + 12);
    s.slider = lv_slider_create(screen);
    lv_slider_set_range(s.slider, 0, 100);
    lv_slider_set_value(s.slider, s.sensitivity, LV_ANIM_OFF);
    lv_obj_set_size(s.slider, 260, 24);
    lv_obj_align(s.slider, LV_ALIGN_TOP_LEFT, 230, y + 14);
    lv_obj_add_event_cb(s.slider, on_slider, LV_EVENT_VALUE_CHANGED, NULL);
    s.zone_btn = lv_button_create(screen);
    lv_obj_set_size(s.zone_btn, 180, 64);
    lv_obj_align(s.zone_btn, LV_ALIGN_TOP_RIGHT, -20, y);
    lv_obj_add_event_cb(s.zone_btn, on_zone_btn, LV_EVENT_CLICKED, NULL);
    s.zone_label = lv_label_create(s.zone_btn);
    lv_obj_set_style_text_font(s.zone_label, &lv_font_montserrat_20, 0);
    lv_label_set_text(s.zone_label, "Draw zone");
    lv_obj_center(s.zone_label);

    y += 80;
    s.hook_label = lv_label_create(screen);
    lv_obj_set_width(s.hook_label, 680);
    lv_obj_set_style_text_font(s.hook_label, &lv_font_montserrat_16, 0);
    lv_label_set_long_mode(s.hook_label, LV_LABEL_LONG_DOT);
    lv_obj_align(s.hook_label, LV_ALIGN_TOP_LEFT, 20, y);

    y += 30;
    s.log_label = lv_label_create(screen);
    lv_obj_set_size(s.log_label, 680, H - y - 8);
    lv_obj_set_style_text_font(s.log_label, &lv_font_montserrat_20, 0);
    lv_label_set_long_mode(s.log_label, LV_LABEL_LONG_CLIP);
    lv_obj_align(s.log_label, LV_ALIGN_TOP_LEFT, 20, y);
    lv_label_set_text(s.log_label, "No events yet.");

    s.det_done = xSemaphoreCreateBinary();
    s.act_done = xSemaphoreCreateBinary();
    s.act_q = xQueueCreate(4, sizeof(job_t));
    /* detector: stack in PSRAM (internal RAM is scarce; it never touches flash).
     * action task: internal stack, it writes files to flash and does HTTPS. */
    xTaskCreatePinnedToCoreWithCaps(detector, "motion_det", 8192, NULL, 3, &s.det_task, 0, MALLOC_CAP_SPIRAM);
    xTaskCreatePinnedToCore(act_task, "motion_act", 7168, NULL, 2, &s.act_task, 0);
    s.timer = lv_timer_create(tick, 200, NULL);
    tick(s.timer);
}

static void motion_stop(void)
{
    tab5_lock(-1);
    lv_timer_delete(s.timer);
    s.timer = NULL;
    tab5_unlock();
    s.quit = true;
    xSemaphoreTake(s.det_done, portMAX_DELAY);
    vTaskDeleteWithCaps(s.det_task);
    xSemaphoreTake(s.act_done, portMAX_DELAY);    /* waits for a webhook in flight (max ~25 s) */
    vSemaphoreDelete(s.det_done);
    vSemaphoreDelete(s.act_done);
    vQueueDelete(s.act_q);
    s.act_q = NULL;
    tab5_camera_preview_delete(s.pv);
    s.pv = NULL;
    if (s.cam) {
        tab5_camera_stop();
    }
#if MOTION_HAVE_AUDIO
    if (s.audio) {
        tab5_audio_stop_all_sounds();
        tab5_audio_stop();
    }
#endif
    s.cam = s.audio = false;
}

/* ---- remote command for tests: "motion ..." -------------------------------------------- */

static void cmd_motion(const char *args)
{
    char *line = strdup(args ? args : "");
    char *argv[6];
    int argc = tab5_remote_split(line, argv, 6);
    const char *sub = argc ? argv[0] : "status";
    const tab5_demo_t *cur = tab5_demo_current();
    bool running = s.timer != NULL && (!cur || strcmp(cur->name, "motion_alarm") == 0);
    if (strcmp(sub, "webhook") == 0) {
        if (argc >= 2 && strcmp(argv[1], "clear") == 0) {
            save_webhook(NULL);
            tab5_lock(-1);
            s.webhook[0] = 0;
            tab5_unlock();
            tab5_remote_reply("webhook cleared");
        } else if (argc >= 2 && strcmp(argv[1], "test") == 0) {
            if (!running) {
                tab5_remote_reply("error open the motion_alarm demo first");
            } else {
                job_t j = { .alarm = false };
                queue_job(&j);
                tab5_remote_reply("test notification queued (see 'motion status' -> note)");
            }
        } else if (argc >= 2) {
            if (strncmp(argv[1], "http://", 7) && strncmp(argv[1], "https://", 8)) {
                tab5_remote_reply("error URL must start with http:// or https://");
            } else {
                save_webhook(argv[1]);
                tab5_lock(-1);
                snprintf(s.webhook, sizeof(s.webhook), "%s", argv[1]);
                tab5_unlock();
                tab5_remote_reply("webhook saved on the Tab5 (%d chars)", (int)strlen(argv[1]));
            }
        } else {
            load_webhook();
            tab5_remote_reply("webhook %s", s.webhook[0] ? "set" : "not set");
        }
        free(line);
        return;
    }
    if (!running) {
        tab5_remote_reply("error open the motion_alarm demo first (tab5.py launch motion_alarm)");
        free(line);
        return;
    }
    if (strcmp(sub, "status") == 0) {
        LOCK();
        state_t st = s.state;
        float pct = s.moved_pct, trig = s.trigger_pct;
        int thr = s.threshold, sens = s.sensitivity;
        uint32_t ev = s.events;
        int z[4] = { s.zx0, s.zy0, s.zx1, s.zy1 };
        UNLOCK();
        tab5_remote_reply("state %s", k_state_names[st]);
        tab5_remote_reply("moved_pct %.3f", (double)pct);
        tab5_remote_reply("trigger_pct %.3f", (double)trig);
        tab5_remote_reply("threshold %d", thr);
        tab5_remote_reply("sensitivity %d", sens);
        tab5_remote_reply("events %lu", (unsigned long)ev);
        tab5_remote_reply("zone %d %d %d %d", z[0], z[1], z[2], z[3]);
        tab5_remote_reply("settled %d", tab5_camera_settled());
        tab5_remote_reply("detector_frames %d", s.det_frames);
        tab5_remote_reply("storage %s", s.dir ? s.dir : "-");
        tab5_remote_reply("note %s", s.last_note[0] ? s.last_note : "-");
        tab5_lock(-1);
        for (int i = 0; i < s.nlog; i++) {
            tab5_remote_reply("log %s", s.log[i]);
        }
        tab5_unlock();
    } else if (strcmp(sub, "arm") == 0) {
        int cd = argc >= 2 ? atoi(argv[1]) : s.countdown_s;
        arm(cd);
        tab5_remote_reply("arming in %d s", cd);
    } else if (strcmp(sub, "siren") == 0 && argc >= 2) {
        s.siren_off = strcmp(argv[1], "off") == 0;
        tab5_remote_reply("siren %s", s.siren_off ? "off" : "on");
    } else if (strcmp(sub, "disarm") == 0) {
        set_state(ST_DISARMED, 0);
        tab5_remote_reply("disarmed");
    } else if (strcmp(sub, "sens") == 0 && argc >= 2) {
        apply_sensitivity(atoi(argv[1]));
        tab5_lock(-1);
        lv_slider_set_value(s.slider, s.sensitivity, LV_ANIM_OFF);
        tab5_unlock();
        tab5_remote_reply("sensitivity %d threshold %d trigger %.2f%%", s.sensitivity, s.threshold, (double)s.trigger_pct);
    } else if (strcmp(sub, "zone") == 0 && argc >= 2) {
        LOCK();
        if (strcmp(argv[1], "clear") == 0 || argc < 5) {
            s.zx0 = s.zy0 = 0;
            s.zx1 = GW;
            s.zy1 = GH;
        } else {
            s.zx0 = atoi(argv[1]);
            s.zy0 = atoi(argv[2]);
            s.zx1 = atoi(argv[3]);
            s.zy1 = atoi(argv[4]);
            if (s.zx0 < 0 || s.zy0 < 0 || s.zx1 > GW || s.zy1 > GH || s.zx1 - s.zx0 < 1 || s.zy1 - s.zy0 < 1) {
                s.zx0 = s.zy0 = 0;
                s.zx1 = GW;
                s.zy1 = GH;
            }
        }
        UNLOCK();
        tab5_remote_reply("zone %d %d %d %d (grid %dx%d, x0 y0 x1 y1)", s.zx0, s.zy0, s.zx1, s.zy1, GW, GH);
    } else {
        tab5_remote_reply("error usage: motion status | arm [SECONDS] | disarm | sens 0..100 | "
                          "zone X0 Y0 X1 Y1 | zone clear | siren on|off | webhook URL | webhook clear | webhook test");
    }
    free(line);
}

__attribute__((constructor)) static void motion_ctor(void)
{
    tab5_remote_add_command("motion", "status | arm [S] | disarm | sens N | zone ... | webhook URL|clear|test", cmd_motion);
}

TAB5_DEMO(motion_alarm,
          .title = "Motion Alarm",
          .description = "Camera watches; siren, photo and phone alert on motion.",
          .icon = LV_SYMBOL_WARNING,
          .order = 130,
          .group = "Camera and AI",
          .start = motion_start,
          .stop = motion_stop);
