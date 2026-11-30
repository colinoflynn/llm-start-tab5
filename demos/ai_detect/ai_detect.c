/*
 * AI Detect: small neural networks find people, faces or cats in the camera
 * picture, on the Tab5 itself (no internet, nothing leaves the device).
 *
 *   - live picture with a box and a score around everything found;
 *   - model picker: Person / Face / Cat; time per picture and pictures per second;
 *   - counter: how many are in view now, how many arrived today;
 *   - "when someone appears" hook: an on-screen event and, if you set a web
 *     address, an HTTP POST (a "webhook") to it, e.g. to a home-automation
 *     server, a chat bot or your own script.
 *
 * How it works: a task takes the newest camera frame, turns it upright and
 * shrinks it with the hardware scaler (PPA) to 360x640, and runs the chosen
 * Espressif esp-dl model on it (detect.cpp). The models were trained on upright
 * people/faces/cats, so turning the picture first matters: the camera sensor
 * is mounted sideways. Boxes are mapped back to the preview and drawn into it.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "tab5.h"
#include "tab5_camera.h"
#include "tab5_wifi.h"
#include "tab5_net.h"
#include "detect.h"

static const char *TAG = "ai_detect";

#define MAX_BOXES 16
#define SMALL_LONG 640          /* the upright picture given to the model: 360 x 640 */
#define SMALL_SHORT 360
#define APPEAR_CONFIRM 2        /* inferences in a row with something in view = "appeared" */
#define GONE_MS 3000            /* nothing in view this long = ready for the next "appeared" */
#define NVS_NS "ai_detect"

typedef struct {
    int x, y, w, h;             /* preview coordinates */
    int score;                  /* percent */
} vbox_t;

typedef struct {
    char model[12];
    int count;
    char when[32];
} event_t;

static const uint32_t MODEL_COLOR[DETECT_MODEL_COUNT] = {0x30e070, 0xffc020, 0x40b0ff};
static const char *MODEL_TITLE[DETECT_MODEL_COUNT] = {"Person", "Face", "Cat"};
static const char *MODEL_PLURAL[DETECT_MODEL_COUNT] = {"People", "Faces", "Cats"};

static struct {
    volatile bool stop;
    bool cam_ok;
    lv_obj_t *preview, *picker, *now_label, *today_label, *perf_label, *event_label, *hook_label;
    lv_obj_t *tags[MAX_BOXES];
    lv_timer_t *timer;
    TaskHandle_t task, worker;
    SemaphoreHandle_t task_done, worker_done;
    QueueHandle_t events;
    portMUX_TYPE mux;
    int pv_w, pv_h;
    /* shared between the inference task, overlay and UI (under mux) */
    vbox_t boxes[MAX_BOXES];
    int nboxes;
    detect_model_t boxes_model;
    volatile detect_model_t want_model;
    /* results / stats (written by the inference task) */
    int ms_infer, ms_prep;
    float fps;
    int now_count, today_count, today_yday;
    int stable, streak;
    bool present;
    int64_t last_seen_us;
    char last_event[64];
    int64_t event_until;
    char webhook[200];
    char hook_status[64];
    int models_mask;            /* available models */
    bool loading;
} s = {.mux = portMUX_INITIALIZER_UNLOCKED};

/* ---- webhook URL, kept on the Tab5 ---------------------------------------- */

static void webhook_load(void)
{
    nvs_handle_t h;
    s.webhook[0] = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s.webhook);
        if (nvs_get_str(h, "webhook", s.webhook, &n) != ESP_OK)
            s.webhook[0] = 0;
        nvs_close(h);
    }
}

static esp_err_t webhook_save(const char *url)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK)
        return err;
    err = url && url[0] ? nvs_set_str(h, "webhook", url) : nvs_erase_key(h, "webhook");
    if (err == ESP_ERR_NVS_NOT_FOUND)
        err = ESP_OK;
    if (err == ESP_OK)
        err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* ---- overlay (preview task: draw boxes into the picture, no LVGL) --------- */

static void overlay(uint16_t *px, int w, int h, int stride, const tab5_cam_frame_t *src, void *user)
{
    vbox_t b[MAX_BOXES];
    int n;
    detect_model_t m;
    taskENTER_CRITICAL(&s.mux);
    n = s.nboxes;
    memcpy(b, s.boxes, n * sizeof(vbox_t));
    m = s.boxes_model;
    taskEXIT_CRITICAL(&s.mux);
    uint32_t c = MODEL_COLOR[m];
    uint16_t col = tab5_cam_rgb(c >> 16, (c >> 8) & 0xff, c & 0xff);
    for (int i = 0; i < n; i++)
        tab5_cam_draw_rect(px, w, h, stride, b[i].x, b[i].y, b[i].w, b[i].h, col, 4);
}

/* ---- coordinates: upright small picture -> camera frame -> preview -------- */

/* The PPA turned the frame (fw x fh) counter-clockwise by rot and scaled it to
 * sw x sh. Undo that for one point. */
static void small_to_frame(int u, int v, int sw, int sh, int fw, int fh, int rot, int *fx, int *fy)
{
    bool swap = rot == 90 || rot == 270;
    int rw = swap ? fh : fw, rh = swap ? fw : fh;    /* rotated full-size picture */
    int ru = u * rw / sw, rv = v * rh / sh;
    switch (rot) {
    case 90:  *fx = fw - 1 - rv; *fy = ru; break;
    case 180: *fx = fw - 1 - ru; *fy = fh - 1 - rv; break;
    case 270: *fx = rv; *fy = fh - 1 - ru; break;
    default:  *fx = ru; *fy = rv; break;
    }
}

/* ---- the "appeared" hook --------------------------------------------------- */

static void count_update(int n, detect_model_t m)
{
    int64_t now = esp_timer_get_time();
    /* "today" restarts at local midnight (needs the clock: Wi-Fi or RTC) */
    if (tab5_time_valid()) {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        if (s.today_yday != tm.tm_yday) {
            s.today_yday = tm.tm_yday;
            s.today_count = 0;
        }
    }
    /* the count must hold for APPEAR_CONFIRM pictures before it counts (one
     * false detection in one picture is ignored) */
    if (n == s.now_count) {
        s.streak++;
    } else {
        s.now_count = n;
        s.streak = 1;
    }
    if (s.streak == APPEAR_CONFIRM) {
        if (n > s.stable)
            s.today_count += n - s.stable;     /* arrivals */
        s.stable = n;
    }
    if (s.stable > 0)
        s.last_seen_us = now;
    if (!s.present && s.stable > 0) {
        s.present = true;
        event_t ev = {.count = s.stable};
        strlcpy(ev.model, detect_model_name(m), sizeof(ev.model));
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        if (tab5_time_valid())
            strftime(ev.when, sizeof(ev.when), "%H:%M:%S", &tm);
        else
            snprintf(ev.when, sizeof(ev.when), "%llds after start", (long long)(now / 1000000));
        snprintf(s.last_event, sizeof(s.last_event), "%s appeared  %s", MODEL_TITLE[m], ev.when);
        s.event_until = now + 5 * 1000000;
        ESP_LOGI(TAG, "EVENT %s appeared (count %d) at %s", ev.model, ev.count, ev.when);
        xQueueSend(s.events, &ev, 0);
    } else if (s.present && s.stable == 0 && now - s.last_seen_us > GONE_MS * 1000) {
        s.present = false;
        ESP_LOGI(TAG, "EVENT %s gone", detect_model_name(m));
    }
}

/* Sends webhooks (network = slow: never in the inference task or LVGL). */
static void worker_task(void *arg)
{
    event_t ev;
    while (!s.stop) {
        if (xQueueReceive(s.events, &ev, pdMS_TO_TICKS(200)) != pdTRUE || !s.webhook[0])
            continue;
        if (tab5_wifi_state() != TAB5_WIFI_CONNECTED) {
            snprintf(s.hook_status, sizeof(s.hook_status), "webhook: no Wi-Fi");
            continue;
        }
        cJSON *j = cJSON_CreateObject();
        cJSON_AddStringToObject(j, "event", "appeared");
        cJSON_AddStringToObject(j, "what", ev.model);
        cJSON_AddNumberToObject(j, "count", ev.count);
        cJSON_AddStringToObject(j, "time", ev.when);
        cJSON_AddStringToObject(j, "device", tab5_net_device_id());
        int st = tab5_net_post_json(s.webhook, NULL, j, NULL);
        cJSON_Delete(j);
        snprintf(s.hook_status, sizeof(s.hook_status), "webhook: %s %d", st >= 200 && st < 300 ? "sent," : "failed,", st);
        ESP_LOGI(TAG, "webhook POST -> %d", st);
    }
    xSemaphoreGive(s.worker_done);
    vTaskSuspend(NULL);   /* stop() deletes this task */
}

/* ---- inference task --------------------------------------------------------- */

static void infer_task(void *arg)
{
    tab5_cam_frame_t f = {0};
    uint16_t *small = tab5_camera_alloc(SMALL_LONG * SMALL_SHORT * 2);
    detect_box_t res[MAX_BOXES];
    detect_model_t cur = s.want_model;
    int64_t fps_t0 = esp_timer_get_time();
    int fps_n = 0;
    while (!s.stop && small) {
        if (s.want_model != cur) {          /* model switch: free the old one first (PSRAM) */
            cur = s.want_model;
            detect_unload_all();
            taskENTER_CRITICAL(&s.mux);
            s.nboxes = 0;
            taskEXIT_CRITICAL(&s.mux);
            s.now_count = s.stable = s.streak = 0;
            s.present = false;
        }
        if (tab5_camera_get_frame(&f, f.seq, 300) != ESP_OK)
            continue;
        int rot;
        bool mx, my;
        tab5_camera_get_orientation(&rot, &mx, &my);
        bool swap = rot == 90 || rot == 270;
        int fw = f.width, fh = f.height;
        int sw = swap ? SMALL_SHORT : SMALL_LONG, sh = swap ? SMALL_LONG : SMALL_SHORT;
        int64_t t0 = esp_timer_get_time();
        /* upright (rotation only, no mirroring) and small, in one hardware pass */
        esp_err_t err = tab5_camera_ppa(f.pixels, fw, fh, small, sw, sh, rot, false, false);
        tab5_camera_release_frame(&f);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "ppa: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        int64_t t1 = esp_timer_get_time();
        s.loading = !s.ms_infer;
        int n = detect_run(cur, small, sw, sh, res, MAX_BOXES);
        int64_t t2 = esp_timer_get_time();
        s.loading = false;
        s.ms_prep = (t1 - t0) / 1000;
        s.ms_infer = (t2 - t1) / 1000;
        if (n < 0)
            n = 0;
        vbox_t vb[MAX_BOXES];
        int nv = 0;
        for (int i = 0; i < n; i++) {
            int ax, ay, bx, by, vx0, vy0, vx1, vy1;
            small_to_frame(res[i].x1, res[i].y1, sw, sh, fw, fh, rot, &ax, &ay);
            small_to_frame(res[i].x2, res[i].y2, sw, sh, fw, fh, rot, &bx, &by);
            tab5_camera_preview_frame_to_view(s.preview, ax, ay, &vx0, &vy0);
            tab5_camera_preview_frame_to_view(s.preview, bx, by, &vx1, &vy1);
            vbox_t *v = &vb[nv++];
            v->x = vx0 < vx1 ? vx0 : vx1;
            v->y = vy0 < vy1 ? vy0 : vy1;
            v->w = abs(vx1 - vx0);
            v->h = abs(vy1 - vy0);
            v->score = (int)(res[i].score * 100 + 0.5f);
            ESP_LOGD(TAG, "%s %d%% small[%d,%d,%d,%d] view[%d,%d %dx%d]", detect_model_name(cur), v->score,
                     res[i].x1, res[i].y1, res[i].x2, res[i].y2, v->x, v->y, v->w, v->h);
        }
        taskENTER_CRITICAL(&s.mux);
        memcpy(s.boxes, vb, nv * sizeof(vbox_t));
        s.nboxes = nv;
        s.boxes_model = cur;
        taskEXIT_CRITICAL(&s.mux);
        count_update(nv, cur);
        fps_n++;
        if (t2 - fps_t0 > 2000000) {
            s.fps = fps_n * 1e6f / (t2 - fps_t0);
            ESP_LOGI(TAG, "%s: %.1f fps, inference %d ms (+%d ms rotate/scale), %d found", detect_model_name(cur),
                     s.fps, s.ms_infer, s.ms_prep, nv);
            fps_n = 0;
            fps_t0 = t2;
        }
        /* a short pause each round: other tasks and the idle task (task watchdog) get the CPU */
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    free(small);
    detect_unload_all();
    xSemaphoreGive(s.task_done);
    vTaskSuspend(NULL);   /* stop() deletes this task */
}

/* ---- UI ------------------------------------------------------------------- */

static void ui_timer(lv_timer_t *t)
{
    detect_model_t m = s.want_model;
    vbox_t b[MAX_BOXES];
    int n;
    taskENTER_CRITICAL(&s.mux);
    n = s.nboxes;
    memcpy(b, s.boxes, n * sizeof(vbox_t));
    taskEXIT_CRITICAL(&s.mux);
    /* score tags above the boxes (LVGL labels on top of the picture) */
    for (int i = 0; i < MAX_BOXES; i++) {
        if (i < n) {
            lv_label_set_text_fmt(s.tags[i], "%s %d%%", detect_model_name(m), b[i].score);
            int y = b[i].y - 34;
            lv_obj_set_pos(s.tags[i], b[i].x, y < 0 ? b[i].y + 4 : y);
            lv_obj_set_style_bg_color(s.tags[i], lv_color_hex(MODEL_COLOR[m]), 0);
            lv_obj_remove_flag(s.tags[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s.tags[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    lv_label_set_text_fmt(s.now_label, "%s in view: %d", MODEL_PLURAL[m], s.stable);
    lv_label_set_text_fmt(s.today_label, "arrived today: %d", s.today_count);
    if (s.loading)
        lv_label_set_text(s.perf_label, "loading the model...");
    else
        lv_label_set_text_fmt(s.perf_label, "AI %d ms + prepare %d ms = %.1f pictures/s%s", s.ms_infer, s.ms_prep,
                              s.fps, tab5_camera_injected() ? "   [TEST PICTURE]" : "");
    bool ev = esp_timer_get_time() < s.event_until;
    lv_label_set_text(s.event_label, s.last_event[0] ? s.last_event : "Events appear here");
    lv_obj_set_style_text_color(s.event_label, lv_color_hex(ev ? 0xffe060 : 0x808890), 0);
    if (s.hook_status[0])
        lv_label_set_text(s.hook_label, s.hook_status);
    else
        lv_label_set_text(s.hook_label, s.webhook[0] ? "webhook: on" : "webhook: off (tab5.py detect webhook URL)");
}

static void picker_changed(lv_event_t *e)
{
    uint32_t i = lv_buttonmatrix_get_selected_button(s.picker);
    int k = 0;
    for (int m = 0; m < DETECT_MODEL_COUNT; m++) {
        if (s.models_mask & (1 << m)) {
            if ((uint32_t)k == i) {
                s.want_model = m;
                s.ms_infer = 0;
            }
            k++;
        }
    }
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, "");
    return l;
}

/* ---- remote commands (testing without anybody at the board) ---------------- */

static bool s_running;

static void select_model(detect_model_t m)
{
    s.want_model = m;
    s.ms_infer = 0;
    int k = 0;
    for (int i = 0; i < (int)m; i++)
        if (s.models_mask & (1 << i))
            k++;
    if (tab5_lock(1000)) {
        lv_buttonmatrix_set_button_ctrl(s.picker, k, LV_BUTTONMATRIX_CTRL_CHECKED);   /* one_checked: others clear */
        tab5_unlock();
    }
}

static void cmd_detect(const char *args)
{
    char buf[240];
    strlcpy(buf, args, sizeof(buf));
    char *av[3];
    int ac = tab5_remote_split(buf, av, 3);
    if (ac >= 1 && !strcmp(av[0], "webhook")) {          /* works while the demo is closed too */
        const char *url = ac >= 2 && strcmp(av[1], "off") ? av[1] : "";
        esp_err_t err = webhook_save(url);
        strlcpy(s.webhook, url, sizeof(s.webhook));
        s.hook_status[0] = 0;
        tab5_remote_reply("%s webhook %s", err == ESP_OK ? "ok" : "error", url[0] ? url : "off");
        return;
    }
    if (!s_running) {
        tab5_remote_reply("error ai_detect is not open (tab5.py launch ai_detect)");
        return;
    }
    if (ac == 0 || !strcmp(av[0], "status")) {
        vbox_t b[MAX_BOXES];
        int n;
        taskENTER_CRITICAL(&s.mux);
        n = s.nboxes;
        memcpy(b, s.boxes, n * sizeof(vbox_t));
        taskEXIT_CRITICAL(&s.mux);
        tab5_remote_reply("model %s", detect_model_name(s.want_model));
        tab5_remote_reply("ms_infer %d", s.ms_infer);
        tab5_remote_reply("ms_prepare %d", s.ms_prep);
        tab5_remote_reply("fps %.2f", s.fps);
        tab5_remote_reply("now %d", s.stable);
        tab5_remote_reply("today %d", s.today_count);
        tab5_remote_reply("last_event %s", s.last_event);
        tab5_remote_reply("webhook %s", s.webhook[0] ? s.webhook : "off");
        tab5_remote_reply("hook_status %s", s.hook_status);
        for (int i = 0; i < n; i++)
            tab5_remote_reply("box %d%% x=%d y=%d w=%d h=%d", b[i].score, b[i].x, b[i].y, b[i].w, b[i].h);
    } else if (!strcmp(av[0], "model") && ac >= 2) {
        for (int m = 0; m < DETECT_MODEL_COUNT; m++) {
            if (!strcmp(av[1], detect_model_name(m)) && (s.models_mask & (1 << m))) {
                select_model(m);
                tab5_remote_reply("ok");
                return;
            }
        }
        tab5_remote_reply("error unknown or not built-in model '%s'", av[1]);
    } else if (!strcmp(av[0], "reset")) {
        s.today_count = 0;
        s.last_event[0] = 0;
        tab5_remote_reply("ok");
    } else {
        tab5_remote_reply("error usage: detect status | model person|face|cat | webhook URL|off | reset");
    }
}

/* Registered at boot, so the command also answers while the demo is closed. */
__attribute__((constructor)) static void register_remote_command(void)
{
    tab5_remote_add_command("detect", "ai_detect: status | model person|face|cat | webhook URL|off | reset", cmd_detect);
}

/* ---- start / stop ---------------------------------------------------------------- */

static void ad_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.mux = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    webhook_load();
    lv_obj_update_layout(screen);
    int H = lv_obj_get_height(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101010), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    static const char *map[DETECT_MODEL_COUNT + 1];
    int k = 0;
    for (int m = 0; m < DETECT_MODEL_COUNT; m++) {
        if (detect_model_available(m)) {
            s.models_mask |= 1 << m;
            map[k++] = MODEL_TITLE[m];
        }
    }
    map[k] = "";
    if (!k) {
        lv_obj_t *l = label(screen, &lv_font_montserrat_28, 0xff8080);
        lv_label_set_text(l, "No detection model in this firmware\n(see demos/ai_detect/README.md)");
        lv_obj_center(l);
        return;
    }
    s.want_model = __builtin_ctz(s.models_mask);

    esp_err_t err = tab5_camera_start(NULL);
    s.cam_ok = err == ESP_OK;
    if (!s.cam_ok) {
        lv_obj_t *l = label(screen, &lv_font_montserrat_28, 0xff8080);
        lv_label_set_text_fmt(l, "Camera did not start (%s)", esp_err_to_name(err));
        lv_obj_center(l);
        return;
    }

    s.pv_w = 720;
    s.pv_h = H - 300;
    /* 15 fps is plenty for a viewfinder and leaves CPU time for the rest
     * (an unlimited preview starved the USB remote-control task in tests) */
    tab5_cam_preview_config_t pc = {.overlay = overlay, .fill = true, .max_fps = 15};
    s.preview = tab5_camera_preview_create(screen, s.pv_w, s.pv_h, &pc);
    lv_obj_align(s.preview, LV_ALIGN_TOP_MID, 0, 0);
    for (int i = 0; i < MAX_BOXES; i++) {
        s.tags[i] = label(s.preview, &lv_font_montserrat_20, 0x000000);
        lv_obj_set_style_bg_opa(s.tags[i], LV_OPA_COVER, 0);
        lv_obj_set_style_pad_hor(s.tags[i], 6, 0);
        lv_obj_set_style_pad_ver(s.tags[i], 2, 0);
        lv_obj_add_flag(s.tags[i], LV_OBJ_FLAG_HIDDEN);
    }
    s.event_label = label(s.preview, &lv_font_montserrat_28, 0x808890);
    lv_obj_set_style_bg_color(s.event_label, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s.event_label, LV_OPA_60, 0);
    lv_obj_set_style_pad_all(s.event_label, 8, 0);
    lv_obj_align(s.event_label, LV_ALIGN_BOTTOM_MID, 0, -12);

    lv_obj_t *panel = lv_obj_create(screen);
    lv_obj_set_size(panel, 720, 300);
    lv_obj_align(panel, LV_ALIGN_TOP_MID, 0, s.pv_h);
    lv_obj_set_style_radius(panel, 0, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x1b2430), 0);
    lv_obj_set_style_pad_all(panel, 14, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    s.picker = lv_buttonmatrix_create(panel);
    lv_buttonmatrix_set_map(s.picker, map);
    lv_buttonmatrix_set_button_ctrl_all(s.picker, LV_BUTTONMATRIX_CTRL_CHECKABLE);
    lv_buttonmatrix_set_one_checked(s.picker, true);
    lv_buttonmatrix_set_button_ctrl(s.picker, 0, LV_BUTTONMATRIX_CTRL_CHECKED);
    lv_obj_set_size(s.picker, 692, 84);
    lv_obj_set_style_text_font(s.picker, &lv_font_montserrat_28, 0);
    lv_obj_align(s.picker, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_add_event_cb(s.picker, picker_changed, LV_EVENT_VALUE_CHANGED, NULL);

    s.now_label = label(panel, &lv_font_montserrat_40, 0xffffff);
    lv_obj_align(s.now_label, LV_ALIGN_TOP_LEFT, 4, 100);
    s.today_label = label(panel, &lv_font_montserrat_24, 0xb8c4d0);
    lv_obj_align(s.today_label, LV_ALIGN_TOP_RIGHT, -4, 112);
    s.perf_label = label(panel, &lv_font_montserrat_20, 0x9fb0c0);
    lv_obj_align(s.perf_label, LV_ALIGN_TOP_LEFT, 4, 168);
    s.hook_label = label(panel, &lv_font_montserrat_20, 0x9fb0c0);
    lv_obj_align(s.hook_label, LV_ALIGN_TOP_LEFT, 4, 204);

    s.task_done = xSemaphoreCreateBinary();
    s.worker_done = xSemaphoreCreateBinary();
    s.events = xQueueCreate(4, sizeof(event_t));
    s.timer = lv_timer_create(ui_timer, 200, NULL);
    ui_timer(NULL);
    /* Inference: ~100 ms bursts of number crunching. Priority below the UI and
     * camera tasks, on core 1, stack in PSRAM (esp-dl wants a deep one). */
    xTaskCreatePinnedToCoreWithCaps(infer_task, "ai_infer", 32 * 1024, NULL, 2, &s.task, 1, MALLOC_CAP_SPIRAM);
    xTaskCreatePinnedToCoreWithCaps(worker_task, "ai_hook", 6 * 1024, NULL, 2, &s.worker, tskNO_AFFINITY,
                                    MALLOC_CAP_SPIRAM);
    s_running = true;
}

static void ad_stop(void)
{
    s_running = false;
    if (!s.cam_ok)
        return;
    s.stop = true;
    tab5_lock(-1);
    lv_timer_delete(s.timer);
    tab5_unlock();
    xSemaphoreTake(s.task_done, portMAX_DELAY);
    xSemaphoreTake(s.worker_done, portMAX_DELAY);
    vTaskDeleteWithCaps(s.task);
    vTaskDeleteWithCaps(s.worker);
    tab5_camera_preview_delete(s.preview);
    tab5_camera_stop();
    vSemaphoreDelete(s.task_done);
    vSemaphoreDelete(s.worker_done);
    vQueueDelete(s.events);
}

TAB5_DEMO(ai_detect,
          .title = "AI Detect",
          .description = "On-device neural networks find people, faces, cats.",
          .icon = LV_SYMBOL_EYE_OPEN,
          .order = 120,
          .group = "Camera and AI",
          .start = ad_start,
          .stop = ad_stop);
