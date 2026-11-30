/*
 * tab5_camera: camera start/stop (counted), frame delivery to several
 * consumers, test-picture injection, status.
 *
 * How frames flow: a capture task takes frames from the V4L2 device
 * (/dev/video0, esp_video driver: sensor -> MIPI-CSI -> ISP -> RGB565) and
 * "publishes" the newest one. Consumers (the preview, a detector, ...) take a
 * reference to the newest frame with tab5_camera_get_frame() and give it back
 * with tab5_camera_release_frame(). A frame buffer goes back to the driver
 * only when nobody holds it and a newer frame was published. While a test
 * picture is injected, the capture task still paces itself on the sensor
 * (30 fps) but publishes the injected picture instead.
 */
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "nvs.h"
#include "linux/videodev2.h"
#include "esp_video_init.h"
#include "esp_video_device.h"
#include "esp_video_ioctl.h"
#include "esp_video_isp_ioctl.h"
#include "bsp/esp-bsp.h"
#include "sdkconfig.h"
#include "tab5_camera.h"
#include "cam_internal.h"

#if !CONFIG_CAMERA_SC202CS || !CONFIG_ESP_VIDEO_ENABLE_ISP_PIPELINE_CONTROLLER
#error "tab5_camera: the camera lines of the repo sdkconfig.defaults are missing from this build: delete the build folder (idf.py fullclean) and build again"
#endif

static const char *TAG = "tab5_camera";

#define MAX_V4L2 6
#define SETTLE_MS 1500

typedef struct slot {
    uint16_t *buf;
    size_t len;
    int v4l2_idx;        /* -1: injected picture */
    int refs;
    bool latest;
    bool dead;           /* injected picture replaced: free when refs == 0 */
} slot_t;

static struct {
    SemaphoreHandle_t mux;      /* protects everything below */
    SemaphoreHandle_t life;     /* serialises start/stop */
    int users;
    bool streaming;
    int fd;
    bool video_inited;
    int w, h;
    tab5_cam_mode_t mode;
    slot_t v4l2[MAX_V4L2];
    int nbuf;
    slot_t *latest;
    uint32_t seq;
    int64_t latest_ts;
    bool latest_injected;
    TaskHandle_t task;
    volatile bool stop;
    SemaphoreHandle_t task_done;
    int64_t stream_t0;
    uint32_t frames;
    int mean_luma;
    /* fps window */
    int64_t fps_t0;
    uint32_t fps_n;
    float fps;
    /* injection */
    uint16_t *inj_src;          /* decoded picture, sensor orientation, inj_w x inj_h */
    int inj_w, inj_h;
    slot_t *inj_slot;           /* scaled to the camera size, published while injected */
    bool inj_dirty;             /* inj_src changed: rebuild inj_slot */
    /* orientation */
    int rot;
    bool mx, my;
    bool orient_loaded;
    /* diagnostics (cam status) */
    uint32_t starts, start_fails;
    const char *last_step;      /* which call failed last (start or stop), NULL: none */
    esp_err_t last_err;
    int last_errno;
} S = { .fd = -1 };

/* Remember and log which driver call failed (shown by `cam status`). */
static void note_fail(const char *step, esp_err_t err)
{
    S.last_step = step;
    S.last_err = err;
    S.last_errno = errno;
    ESP_LOGE(TAG, "%s failed (errno %d): %s", step, errno, esp_err_to_name(err));
}

static void ensure_mux(void)
{
    static portMUX_TYPE m = portMUX_INITIALIZER_UNLOCKED;
    taskENTER_CRITICAL(&m);
    bool need = S.mux == NULL;
    taskEXIT_CRITICAL(&m);
    if (need) {
        SemaphoreHandle_t a = xSemaphoreCreateMutex(), b = xSemaphoreCreateMutex();
        taskENTER_CRITICAL(&m);
        if (!S.mux) {
            S.mux = a;
            S.life = b;
            a = b = NULL;
        }
        taskEXIT_CRITICAL(&m);
        if (a) {
            vSemaphoreDelete(a);
            vSemaphoreDelete(b);
        }
    }
}

#define LOCK()   xSemaphoreTake(S.mux, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(S.mux)

size_t cam_align_up(size_t n)
{
    return (n + CAM_ALIGN - 1) & ~(size_t)(CAM_ALIGN - 1);
}

void *tab5_camera_alloc(size_t bytes)
{
    return heap_caps_aligned_calloc(CAM_ALIGN, 1, cam_align_up(bytes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

/* ---- orientation -------------------------------------------------------------- */

static void orient_load(void)
{
    if (S.orient_loaded) {
        return;
    }
    S.orient_loaded = true;
    S.rot = CONFIG_TAB5_CAMERA_ROTATION;
#if CONFIG_TAB5_CAMERA_MIRROR_X
    S.mx = true;
#endif
#if CONFIG_TAB5_CAMERA_MIRROR_Y
    S.my = true;
#endif
    nvs_handle_t h;
    if (nvs_open("tab5_cam", NVS_READONLY, &h) == ESP_OK) {
        int32_t v;
        if (nvs_get_i32(h, "orient", &v) == ESP_OK) {
            S.rot = v & 0x1ff;
            S.mx = v & 0x1000;
            S.my = v & 0x2000;
            ESP_LOGI(TAG, "orientation from NVS: rotation %d mirror_x %d mirror_y %d", S.rot, S.mx, S.my);
        }
        nvs_close(h);
    }
}

void tab5_camera_set_orientation(int rotation, bool mirror_x, bool mirror_y)
{
    ensure_mux();
    rotation = ((rotation % 360) + 360) % 360;
    rotation = rotation / 90 * 90;
    LOCK();
    orient_load();
    S.rot = rotation;
    S.mx = mirror_x;
    S.my = mirror_y;
    UNLOCK();
}

void tab5_camera_get_orientation(int *rotation, bool *mirror_x, bool *mirror_y)
{
    ensure_mux();
    LOCK();
    orient_load();
    if (rotation) {
        *rotation = S.rot;
    }
    if (mirror_x) {
        *mirror_x = S.mx;
    }
    if (mirror_y) {
        *mirror_y = S.my;
    }
    UNLOCK();
}

esp_err_t cam_orientation_save(void)
{
    int rot;
    bool mx, my;
    tab5_camera_get_orientation(&rot, &mx, &my);
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open("tab5_cam", NVS_READWRITE, &h), TAG, "nvs");
    esp_err_t e = nvs_set_i32(h, "orient", rot | (mx ? 0x1000 : 0) | (my ? 0x2000 : 0));
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

esp_err_t cam_orientation_forget(void)
{
    nvs_handle_t h;
    if (nvs_open("tab5_cam", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "orient");
        nvs_commit(h);
        nvs_close(h);
    }
    LOCK();
    S.orient_loaded = false;
    orient_load();
    UNLOCK();
    return ESP_OK;
}

/* ---- slots ---------------------------------------------------------------------- */

static void slot_unused(slot_t *s)   /* LOCK held; refs == 0 and not latest */
{
    if (s->v4l2_idx >= 0) {
        if (S.streaming && S.fd >= 0) {
            struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = s->v4l2_idx };
            ioctl(S.fd, VIDIOC_QBUF, &b);
        }
    } else if (s->dead) {
        free(s->buf);
        free(s);
    }
}

static void publish(slot_t *s, int64_t ts, bool injected)   /* LOCK held */
{
    slot_t *old = S.latest;
    S.latest = s;
    s->latest = true;
    S.seq++;
    S.latest_ts = ts;
    S.latest_injected = injected;
    if (old && old != s) {
        old->latest = false;
        if (old->refs == 0) {
            slot_unused(old);
        }
    }
}

static void retire_inj_slot(void)   /* LOCK held */
{
    slot_t *s = S.inj_slot;
    if (!s) {
        return;
    }
    S.inj_slot = NULL;
    s->dead = true;
    if (s->refs == 0 && !s->latest) {
        free(s->buf);
        free(s);
    }
}

/* Build the camera-size version of the injected picture (outside the lock). */
static slot_t *build_inj_slot(const uint16_t *src, int sw, int sh, int w, int h)
{
    slot_t *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->v4l2_idx = -1;
    s->len = (size_t)w * h * 2;
    s->buf = tab5_camera_alloc(s->len);
    if (!s->buf) {
        free(s);
        return NULL;
    }
    esp_err_t e;
    if (sw == w && sh == h) {
        memcpy(s->buf, src, s->len);
        esp_cache_msync(s->buf, cam_align_up(s->len), ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        e = ESP_OK;
    } else {
        e = tab5_camera_ppa(src, sw, sh, s->buf, w, h, 0, false, false);
    }
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "inject: scaling %dx%d -> %dx%d failed: %s", sw, sh, w, h, esp_err_to_name(e));
        free(s->buf);
        free(s);
        return NULL;
    }
    return s;
}

/* ---- capture task ----------------------------------------------------------------- */

/* Mean brightness; with rgb != NULL also the mean R G B (0..255, for awb.c's grey world). */
static int sample_luma(const uint16_t *px, int w, int h, float rgb[3])
{
    uint32_t sum = 0, n = 0, sr = 0, sg = 0, sb = 0;
    for (int y = 4; y < h; y += 16) {
        const uint16_t *row = px + (size_t)y * w;
        for (int x = 4; x < w; x += 16) {
            uint16_t p = row[x];
            uint32_t r = (p >> 8) & 0xF8, g = (p >> 3) & 0xFC, b = (p << 3) & 0xF8;
            sum += (r * 77 + g * 150 + b * 29) >> 8;
            sr += r;
            sg += g;
            sb += b;
            n++;
        }
    }
    if (rgb && n) {
        rgb[0] = (float)sr / n;
        rgb[1] = (float)sg / n;
        rgb[2] = (float)sb / n;
    }
    return n ? (int)(sum / n) : 0;
}

static void capture_task(void *arg)
{
    int fails = 0;
    while (!S.stop) {
        LOCK();
        if (S.inj_dirty) {
            /* built under the lock (once per new picture, ~50 ms) so inj_src cannot be freed meanwhile */
            S.inj_dirty = false;
            slot_t *ns = S.inj_src ? build_inj_slot(S.inj_src, S.inj_w, S.inj_h, S.w, S.h) : NULL;
            retire_inj_slot();
            S.inj_slot = ns;
        }
        UNLOCK();

        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(S.fd, VIDIOC_DQBUF, &b) != 0) {
            if (++fails == 10) {
                ESP_LOGW(TAG, "no frames from the camera for a while (all buffers held by consumers?)");
            }
            continue;
        }
        fails = 0;
        int64_t now = esp_timer_get_time();
        slot_t *s = &S.v4l2[b.index];
        LOCK();
        slot_t *inj = S.inj_slot;
        if (inj) {
            /* paced by the sensor, but deliver the test picture */
            UNLOCK();
            ioctl(S.fd, VIDIOC_QBUF, &b);
            LOCK();
            S.mean_luma = sample_luma(inj->buf, S.w, S.h, NULL);
            publish(inj, now, true);
        } else {
            UNLOCK();
            esp_cache_msync(s->buf, cam_align_up(s->len), ESP_CACHE_MSYNC_FLAG_DIR_M2C);
            float rgb[3];
            int luma = sample_luma(s->buf, S.w, S.h, rgb);
            cam_awb_feed_frame(rgb[0], rgb[1], rgb[2]);   /* real sensor frames only */
            LOCK();
            S.mean_luma = luma;
            publish(s, now, false);
        }
        S.frames++;
        S.fps_n++;
        if (now - S.fps_t0 >= 2000000) {
            S.fps = S.fps_n * 1e6f / (float)(now - S.fps_t0);
            S.fps_t0 = now;
            S.fps_n = 0;
        }
        UNLOCK();
    }
    xSemaphoreGive(S.task_done);
    vTaskSuspend(NULL);   /* PSRAM stack: tab5_camera_stop() deletes it with vTaskDeleteWithCaps() */
}

/* ---- start / stop ------------------------------------------------------------------ */

static const struct {
    int w, h;
} k_modes[] = { { 1280, 720 }, { 1600, 1200 }, { 1600, 900 } };

static esp_err_t select_mode(tab5_cam_mode_t mode)
{
    if ((int)mode < 0 || mode >= sizeof(k_modes) / sizeof(k_modes[0])) {
        return ESP_ERR_INVALID_ARG;
    }
    int best = -1;
    for (int i = 0; i < 16; i++) {
        struct v4l2_sensor_format_enum e = { .index = i };
        if (ioctl(S.fd, VIDIOC_ENUM_SENSOR_FMT, &e) != 0) {
            break;
        }
        if ((int)e.format.width == k_modes[mode].w && (int)e.format.height == k_modes[mode].h) {
            best = i;
            /* prefer RAW8 (cheaper) when both RAW8 and RAW10 exist */
            if (e.format.name && strstr(e.format.name, "RAW8")) {
                break;
            }
        }
    }
    if (best < 0) {
        ESP_LOGE(TAG, "sensor mode %dx%d not available (enable it in sdkconfig, see the camera section of the repo sdkconfig.defaults)",
                 k_modes[mode].w, k_modes[mode].h);
        note_fail("VIDIOC_ENUM_SENSOR_FMT", ESP_ERR_NOT_SUPPORTED);
        return ESP_ERR_NOT_SUPPORTED;
    }
    struct v4l2_sensor_format_enum e = { .index = best };
    ioctl(S.fd, VIDIOC_ENUM_SENSOR_FMT, &e);
    if (ioctl(S.fd, VIDIOC_S_SENSOR_FMT, &e.format) != 0) {
        note_fail("VIDIOC_S_SENSOR_FMT", ESP_FAIL);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "sensor mode %d: %s", best, e.format.name ? e.format.name : "?");
    return ESP_OK;
}

static void stream_close(void)
{
    if (S.fd < 0) {
        return;
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (S.streaming && ioctl(S.fd, VIDIOC_STREAMOFF, &type) != 0) {
        note_fail("VIDIOC_STREAMOFF", ESP_FAIL);
    }
    LOCK();
    S.streaming = false;
    UNLOCK();
    for (int i = 0; i < S.nbuf; i++) {
        if (S.v4l2[i].buf) {
            munmap(S.v4l2[i].buf, S.v4l2[i].len);
        }
    }
    struct v4l2_requestbuffers req = { .count = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (ioctl(S.fd, VIDIOC_REQBUFS, &req) != 0) {
        note_fail("VIDIOC_REQBUFS 0", ESP_FAIL);
    }
    if (close(S.fd) != 0) {
        note_fail("close", ESP_FAIL);
    }
    S.fd = -1;
    memset(S.v4l2, 0, sizeof(S.v4l2));
    S.nbuf = 0;
}

/*
 * Forget the white balance the auto-white-balance (IPA) left in the ISP from
 * the previous stream. Why: on ESP32-P4 below v3.0 the ISP has no separate
 * white-balance gain stage, so esp_video multiplies the red/blue gains into
 * the colour matrix (CCM). In a dim or strongly tinted scene the IPA asks for a
 * blue gain so high that one CCM entry goes past the hardware limit of 4.0
 * ("ISP_CCM: Matrix[2][2] value 6.2 is out of range"). While streaming that
 * only logs an error, but the gain stays stored, and the NEXT VIDIOC_STREAMON
 * re-applies it, fails, and the camera does not start again until a reboot
 * (demos: "Camera did not start (ESP_FAIL)" / "Camera not found").
 * Switching the stored white balance off before STREAMON makes the stream
 * start with a neutral matrix; the IPA sets fresh gains within a few frames.
 * Only used while colour matrix fitting (ccm_fit.c) is off: with fitting the
 * stored gains always fit, and resetting them is harmful (see stream_open).
 */
static void isp_wb_reset(void)
{
    int fd = open(ESP_VIDEO_ISP1_DEVICE_NAME, O_RDWR);
    if (fd < 0) {
        ESP_LOGW(TAG, "white balance reset: open %s failed (errno %d)", ESP_VIDEO_ISP1_DEVICE_NAME, errno);
        return;
    }
    esp_video_isp_wb_t wb = { .enable = false, .red_gain = 1.0f, .blue_gain = 1.0f };
    struct v4l2_ext_control c = { .id = V4L2_CID_USER_ESP_ISP_WB, .size = sizeof(wb), .p_u8 = (uint8_t *)&wb };
    struct v4l2_ext_controls cs = { .ctrl_class = V4L2_CTRL_CLASS_USER, .count = 1, .controls = &c };
    if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &cs) != 0) {
        ESP_LOGW(TAG, "white balance reset failed (errno %d)", errno);
    }
    close(fd);
}

static esp_err_t stream_open(const tab5_camera_config_t *cfg)
{
    if (!S.video_inited) {
        esp_err_t e = bsp_camera_start(NULL);   /* I2C, camera power, esp_video_init(): once per boot */
        if (e != ESP_OK) {
            note_fail("bsp_camera_start", e);
            return ESP_ERR_NOT_FOUND;
        }
        S.video_inited = true;
    }
    S.fd = open(BSP_CAMERA_DEVICE, O_RDONLY);
    if (S.fd < 0) {
        note_fail("open camera device", ESP_ERR_NOT_FOUND);
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = select_mode(cfg->mode);
    if (err != ESP_OK) {
        goto fail;
    }
    struct timeval tmo = { .tv_sec = 0, .tv_usec = 200000 };
    ioctl(S.fd, VIDIOC_S_DQBUF_TIMEOUT, &tmo);
    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    ioctl(S.fd, VIDIOC_G_FMT, &f);
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565;
    if (ioctl(S.fd, VIDIOC_S_FMT, &f) != 0) {
        err = ESP_FAIL;
        note_fail("VIDIOC_S_FMT RGB565", err);
        goto fail;
    }
    ioctl(S.fd, VIDIOC_G_FMT, &f);
    S.w = f.fmt.pix.width;
    S.h = f.fmt.pix.height;
    int n = cfg->buffers > 0 ? cfg->buffers : 3;
    if (n < 2) {
        n = 2;
    }
    if (n > MAX_V4L2) {
        n = MAX_V4L2;
    }
    struct v4l2_requestbuffers req = { .count = n, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (ioctl(S.fd, VIDIOC_REQBUFS, &req) != 0) {
        err = ESP_ERR_NO_MEM;
        note_fail("VIDIOC_REQBUFS (PSRAM full?)", err);
        goto fail;
    }
    S.nbuf = n;
    for (int i = 0; i < n; i++) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i };
        if (ioctl(S.fd, VIDIOC_QUERYBUF, &b) != 0) {
            err = ESP_FAIL;
            note_fail("VIDIOC_QUERYBUF", err);
            goto fail;
        }
        S.v4l2[i] = (slot_t) { .v4l2_idx = i, .len = b.length };
        S.v4l2[i].buf = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, S.fd, b.m.offset);
        if (!S.v4l2[i].buf || S.v4l2[i].buf == MAP_FAILED) {
            S.v4l2[i].buf = NULL;
            err = ESP_FAIL;
            note_fail("mmap", err);
            goto fail;
        }
        if (ioctl(S.fd, VIDIOC_QBUF, &b) != 0) {
            err = ESP_FAIL;
            note_fail("VIDIOC_QBUF", err);
            goto fail;
        }
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    /* With fitting on (ccm_fit.c) a stored white balance cannot block STREAMON, and it
     * must be KEPT: the IPA re-sends gains only when they change, so after a reset
     * a restarted camera in unchanged light stayed without white balance (yellow;
     * seen on the bench). Without fitting, reset as before. */
    cam_ccm_stats_t ccm;
    cam_ccm_get_stats(&ccm);
    if (!ccm.fit_on) {
        isp_wb_reset();   /* see above: else a stored out-of-range white balance blocks STREAMON */
    }
    cam_awb_stream_start();
    if (ioctl(S.fd, VIDIOC_STREAMON, &type) != 0) {
        err = ESP_FAIL;
        note_fail("VIDIOC_STREAMON", err);
        goto fail;
    }
    S.streaming = true;
    S.mode = cfg->mode;
    ESP_LOGI(TAG, "streaming %dx%d RGB565, %d buffers (%u KB PSRAM)", S.w, S.h, n,
             (unsigned)(n * S.v4l2[0].len / 1024));
    return ESP_OK;
fail:
    stream_close();
    return err;
}

esp_err_t tab5_camera_start(const tab5_camera_config_t *cfg_in)
{
    ensure_mux();
    tab5_camera_config_t cfg = TAB5_CAMERA_CONFIG_DEFAULT();
    if (cfg_in) {
        cfg = *cfg_in;
    }
    xSemaphoreTake(S.life, portMAX_DELAY);
    if (S.users > 0) {
        if (cfg.mode != S.mode) {
            ESP_LOGW(TAG, "camera already running at %dx%d; keeping that mode", S.w, S.h);
        }
        S.users++;
        xSemaphoreGive(S.life);
        return ESP_OK;
    }
    LOCK();
    orient_load();
    UNLOCK();
    S.starts++;
    int64_t t_open = esp_timer_get_time();
    esp_err_t err = stream_open(&cfg);
    if (err != ESP_OK) {
        S.start_fails++;
        ESP_LOGE(TAG, "camera start #%lu failed: %s", (unsigned long)S.starts, esp_err_to_name(err));
        xSemaphoreGive(S.life);
        return err;
    }
    ESP_LOGI(TAG, "camera start #%lu ok (%d ms)", (unsigned long)S.starts,
             (int)((esp_timer_get_time() - t_open) / 1000));
    LOCK();
    S.latest = NULL;
    S.stream_t0 = S.fps_t0 = esp_timer_get_time();
    S.frames = S.fps_n = 0;
    S.fps = 0;
    S.inj_dirty = S.inj_src != NULL;
    UNLOCK();
    S.stop = false;
    if (!S.task_done) {
        S.task_done = xSemaphoreCreateBinary();
    }
    /* stack in PSRAM: internal RAM is scarce (Wi-Fi/HTTPS need it); this task never touches flash */
    if (xTaskCreatePinnedToCoreWithCaps(capture_task, "tab5_cam", 4096, NULL, 6, &S.task, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        stream_close();
        xSemaphoreGive(S.life);
        return ESP_ERR_NO_MEM;
    }
    S.users = 1;
    xSemaphoreGive(S.life);
    return ESP_OK;
}

void tab5_camera_stop(void)
{
    ensure_mux();
    xSemaphoreTake(S.life, portMAX_DELAY);
    if (S.users == 0) {
        xSemaphoreGive(S.life);
        return;
    }
    if (--S.users > 0) {
        xSemaphoreGive(S.life);
        return;
    }
    S.stop = true;
    xSemaphoreTake(S.task_done, portMAX_DELAY);
    vTaskDeleteWithCaps(S.task);
    S.task = NULL;
    /* wait (max ~1 s) until consumers released their frames */
    for (int i = 0; i < 100; i++) {
        LOCK();
        int held = 0;
        for (int k = 0; k < S.nbuf; k++) {
            held += S.v4l2[k].refs;
        }
        UNLOCK();
        if (!held) {
            break;
        }
        if (i == 99) {
            ESP_LOGW(TAG, "stop: %d frame(s) still held by a consumer", held);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    LOCK();
    if (S.latest) {
        S.latest->latest = false;
        if (S.latest->v4l2_idx < 0 && S.latest->dead && S.latest->refs == 0) {
            free(S.latest->buf);
            free(S.latest);
        }
        S.latest = NULL;
    }
    retire_inj_slot();
    UNLOCK();
    stream_close();
    ESP_LOGI(TAG, "camera stopped, buffers freed");
    xSemaphoreGive(S.life);
}

/* For `cam stats`: one control of the camera device (exposure, gain), -1 if
 * not available. The ISP pipeline task sets these; reading is harmless. */
int cam_sensor_ctrl(uint32_t id)
{
    int v = -1;
    xSemaphoreTake(S.life, portMAX_DELAY);
    if (S.fd >= 0) {
        struct v4l2_ext_control c = { .id = id };
        struct v4l2_ext_controls cs = { .ctrl_class = V4L2_CTRL_ID2CLASS(id), .count = 1, .controls = &c };
        if (ioctl(S.fd, VIDIOC_G_EXT_CTRLS, &cs) == 0) {
            v = c.value;
        }
    }
    xSemaphoreGive(S.life);
    return v;
}

/* For `cam stats`: white-balance gains and colour matrix esp_video holds for the
 * ISP (what the auto white balance / IPA asked for; on P4 < v3 the ISP applies
 * matrix x gains, see ccm_fit.c). */
esp_err_t cam_isp_wb_ccm(float *red_gain, float *blue_gain, bool *wb_on, float ccm[3][3], bool *ccm_on)
{
    int fd = open(ESP_VIDEO_ISP1_DEVICE_NAME, O_RDWR);
    if (fd < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_video_isp_wb_t wb = { 0 };
    esp_video_isp_ccm_t cm = { 0 };
    struct v4l2_ext_control c[2] = {
        { .id = V4L2_CID_USER_ESP_ISP_WB, .size = sizeof(wb), .p_u8 = (uint8_t *)&wb },
        { .id = V4L2_CID_USER_ESP_ISP_CCM, .size = sizeof(cm), .p_u8 = (uint8_t *)&cm },
    };
    esp_err_t err = ESP_OK;
    for (int i = 0; i < 2; i++) {
        struct v4l2_ext_controls cs = { .ctrl_class = V4L2_CTRL_CLASS_USER, .count = 1, .controls = &c[i] };
        if (ioctl(fd, VIDIOC_G_EXT_CTRLS, &cs) != 0) {
            err = ESP_FAIL;
        }
    }
    close(fd);
    *red_gain = wb.red_gain;
    *blue_gain = wb.blue_gain;
    *wb_on = wb.enable;
    *ccm_on = cm.enable;
    memcpy(ccm, cm.matrix, sizeof(cm.matrix));
    return err;
}

bool tab5_camera_running(void)
{
    return S.users > 0;
}

bool tab5_camera_settled(void)
{
    return S.users > 0 && (esp_timer_get_time() - S.stream_t0) / 1000 >= SETTLE_MS;
}

/* ---- frames -------------------------------------------------------------------- */

esp_err_t tab5_camera_get_frame(tab5_cam_frame_t *f, uint32_t after_seq, int timeout_ms)
{
    ensure_mux();
    int64_t deadline = timeout_ms < 0 ? INT64_MAX : esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        LOCK();
        if (S.users == 0 || !S.streaming) {
            UNLOCK();
            return ESP_ERR_INVALID_STATE;
        }
        if (S.latest && S.seq > after_seq) {
            slot_t *s = S.latest;
            s->refs++;
            f->pixels = s->buf;
            f->width = S.w;
            f->height = S.h;
            f->stride = S.w;
            f->timestamp_us = S.latest_ts;
            f->seq = S.seq;
            f->injected = S.latest_injected;
            f->_slot = s;
            UNLOCK();
            return ESP_OK;
        }
        UNLOCK();
        if (esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(3));
    }
}

void tab5_camera_release_frame(tab5_cam_frame_t *f)
{
    if (!f || !f->_slot) {
        return;
    }
    slot_t *s = f->_slot;
    LOCK();
    if (--s->refs == 0 && !s->latest) {
        slot_unused(s);
    }
    UNLOCK();
    f->_slot = NULL;
    f->pixels = NULL;
}

void tab5_camera_get_status(tab5_camera_status_t *st)
{
    ensure_mux();
    memset(st, 0, sizeof(*st));
    LOCK();
    st->running = S.users > 0;
    st->users = S.users;
    st->width = S.users ? S.w : 0;
    st->height = S.users ? S.h : 0;
    st->fps = S.users ? S.fps : 0;
    st->mean_luma = S.mean_luma;
    st->injected = S.inj_src != NULL;
    st->frames = S.frames;
    st->starts = S.starts;
    st->start_fails = S.start_fails;
    st->last_error_step = S.last_step;
    st->last_error = S.last_err;
    UNLOCK();
    st->settled = tab5_camera_settled();
    st->preview_fps = cam_preview_best_fps();
}

/* ---- injection ---------------------------------------------------------------- */

esp_err_t tab5_camera_inject_jpeg(const uint8_t *jpg, size_t len, bool upright)
{
    ensure_mux();
    uint16_t *px;
    int w, h;
    ESP_RETURN_ON_ERROR(tab5_camera_jpeg_decode(jpg, len, &px, &w, &h), TAG, "inject: JPEG decode failed (baseline JPEG only)");
    if (upright) {
        /* The picture shows how the screen should look: undo the preview's
         * rotation+mirror. A rotation combined with exactly one mirror is its
         * own inverse; otherwise rotate back. */
        int rot;
        bool mx, my;
        tab5_camera_get_orientation(&rot, &mx, &my);
        int irot = (mx != my) ? rot : (360 - rot) % 360;
        bool swap = irot == 90 || irot == 270;
        int ow = swap ? h : w, oh = swap ? w : h;
        if (irot != 0 || mx || my) {
            uint16_t *t = tab5_camera_alloc((size_t)ow * oh * 2);
            if (!t) {
                free(px);
                return ESP_ERR_NO_MEM;
            }
            esp_err_t e = cam_ppa_private(px, w, h, t, ow, oh, irot, mx, my);   /* see img.c */
            free(px);
            if (e != ESP_OK) {
                free(t);
                return e;
            }
            px = t;
            w = ow;
            h = oh;
        }
    }
    LOCK();
    uint16_t *old = S.inj_src;
    S.inj_src = px;
    S.inj_w = w;
    S.inj_h = h;
    S.inj_dirty = true;
    UNLOCK();
    free(old);   /* the capture task only reads inj_src with the lock held */
    ESP_LOGI(TAG, "test picture injected (%dx%d)%s", w, h, S.users ? "" : ", used when the camera starts");
    return ESP_OK;
}

void tab5_camera_inject_clear(void)
{
    ensure_mux();
    LOCK();
    uint16_t *old = S.inj_src;
    S.inj_src = NULL;
    S.inj_dirty = false;
    retire_inj_slot();
    UNLOCK();
    free(old);
    ESP_LOGI(TAG, "back to the real camera");
}

bool tab5_camera_injected(void)
{
    return S.inj_src != NULL;
}
