/*
 * Board bring-up: display, touch and backlight, using the M5Stack Tab5 BSP
 * (espressif/m5stack_tab5). We call the BSP's building blocks ourselves instead
 * of bsp_display_start() so that we keep the panel and touch handles: the
 * screenshot service reads the real frame buffer, and the touch reader keeps
 * all fingers (LVGL only gets the first one) and lets tools inject taps.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_touch.h"
#include "driver/i2c_master.h"
#include "esp_lvgl_port.h"
#include "bsp/esp-bsp.h"
#include "bsp/display.h"
#include "bsp/touch.h"
#include "tab5.h"
#include "tab5_internal.h"

static const char *TAG = "tab5_board";

static lv_display_t *s_disp;
static lv_indev_t *s_indev;
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_touch_handle_t s_touch;
static int s_backlight = CONFIG_TAB5_BACKLIGHT_DEFAULT;  /* applied at boot by tab5_app_run */

/* ---- touch: real panel + injected gestures -------------------------------- */

static portMUX_TYPE s_touch_mux = portMUX_INITIALIZER_UNLOCKED;
static tab5_touch_point_t s_points[TAB5_TOUCH_MAX];
static int s_npoints;

typedef struct {
    bool active;
    int64_t t0_us;
    int x1, y1, x2, y2;
    int move_ms;     /* finger moves from (x1,y1) to (x2,y2) during this time */
    int hold_ms;     /* then stays down this long */
} inject_t;
static inject_t s_inject;
static volatile bool s_inject_done = true;

void tab5_touch_inject(int x1, int y1, int x2, int y2, int move_ms, int hold_ms)
{
    taskENTER_CRITICAL(&s_touch_mux);
    s_inject = (inject_t) {
        .active = true, .t0_us = esp_timer_get_time(),
        .x1 = x1, .y1 = y1, .x2 = x2, .y2 = y2, .move_ms = move_ms, .hold_ms = hold_ms,
    };
    s_inject_done = false;
    taskEXIT_CRITICAL(&s_touch_mux);
}

bool tab5_touch_inject_busy(void)
{
    return !s_inject_done;
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    tab5_touch_point_t pts[TAB5_TOUCH_MAX];
    int n = 0;

    taskENTER_CRITICAL(&s_touch_mux);
    inject_t inj = s_inject;
    taskEXIT_CRITICAL(&s_touch_mux);

    if (inj.active) {
        int t = (int)((esp_timer_get_time() - inj.t0_us) / 1000);
        if (t < inj.move_ms + inj.hold_ms) {
            int x = inj.x2, y = inj.y2;
            if (t < inj.move_ms && inj.move_ms > 0) {
                x = inj.x1 + (inj.x2 - inj.x1) * t / inj.move_ms;
                y = inj.y1 + (inj.y2 - inj.y1) * t / inj.move_ms;
            }
            pts[0] = (tab5_touch_point_t) { .x = x, .y = y, .id = 0 };
            n = 1;
        } else {
            /* Report one "released" read, then hand back to the real panel. */
            taskENTER_CRITICAL(&s_touch_mux);
            s_inject.active = false;
            taskEXIT_CRITICAL(&s_touch_mux);
            s_inject_done = true;
        }
    } else if (s_touch) {
        esp_lcd_touch_point_data_t raw[TAB5_TOUCH_MAX];
        uint8_t cnt = 0;
        if (esp_lcd_touch_read_data(s_touch) == ESP_OK &&
                esp_lcd_touch_get_data(s_touch, raw, &cnt, TAB5_TOUCH_MAX) == ESP_OK) {
            for (int i = 0; i < cnt && i < TAB5_TOUCH_MAX; i++) {
                pts[i] = (tab5_touch_point_t) { .x = raw[i].x, .y = raw[i].y, .id = raw[i].track_id };
            }
            n = cnt > TAB5_TOUCH_MAX ? TAB5_TOUCH_MAX : cnt;
        }
    }

    taskENTER_CRITICAL(&s_touch_mux);
    memcpy(s_points, pts, sizeof(pts[0]) * n);
    s_npoints = n;
    taskEXIT_CRITICAL(&s_touch_mux);

    if (n > 0) {
        data->point.x = pts[0].x;
        data->point.y = pts[0].y;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

int tab5_touch_read(tab5_touch_point_t *points, int max)
{
    taskENTER_CRITICAL(&s_touch_mux);
    int n = s_npoints < max ? s_npoints : max;
    memcpy(points, s_points, sizeof(points[0]) * n);
    int total = s_npoints;
    taskEXIT_CRITICAL(&s_touch_mux);
    return n < total ? n : total;
}

/* ---- display -------------------------------------------------------------- */

/* The BSP picks a slower DSI lane rate for the ST7121 panel variant inside
 * bsp_display_start(); we mirror that check here (same probe as the BSP:
 * the ST712x touch chip at I2C 0x55 reports firmware version 1 on ST7121). */
static bool board_is_st7121(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (i2c_master_probe(bus, 0x55, 100) != ESP_OK) {
        return false;
    }
    i2c_master_dev_handle_t dev;
    i2c_device_config_t cfg = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x55, .scl_speed_hz = 100000 };
    if (i2c_master_bus_add_device(bus, &cfg, &dev) != ESP_OK) {
        return false;
    }
    uint8_t reg[2] = { 0, 0 }, ver = 0;
    esp_err_t err = i2c_master_transmit_receive(dev, reg, 2, &ver, 1, 100);
    i2c_master_bus_rm_device(dev);
    return err == ESP_OK && ver == 1;
}

esp_err_t tab5_board_start(void)
{
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "I2C init failed");

    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 4;
    port_cfg.task_stack = 12 * 1024;
    port_cfg.task_affinity = 1;          /* LVGL on core 1, Wi-Fi and the rest mostly on core 0 */
    port_cfg.timer_period_ms = 5;
    port_cfg.task_max_sleep_ms = 100;
    ESP_RETURN_ON_ERROR(lvgl_port_init(&port_cfg), TAG, "LVGL port init failed");

    /* bsp_display_start() uses a slower DSI lane rate on the ST7121 panel
     * variant; detect it the same way the BSP does (touch chip at 0x55 reports
     * firmware 1). The panel and touch power must be on for the probe. */
    bsp_feature_enable(BSP_FEATURE_LCD, true);
    bsp_feature_enable(BSP_FEATURE_TOUCH, true);
    vTaskDelay(pdMS_TO_TICKS(500));
    bool st7121 = board_is_st7121();
    ESP_LOGI(TAG, "panel variant: %s", st7121 ? "ST7121 (DSI 965 Mbps)" : "ILI9881C or ST7123");

    /* bsp_display_new_with_handles() runs the BSP's own board-variant detection
     * (ILI9881C+GT911 / ST7123 / ST7121) and picks the right panel driver. */
    bsp_display_config_t disp_cfg = {
        .dsi_bus = { .phy_clk_src = 0, .lane_bit_rate_mbps = st7121 ? 965 : BSP_LCD_MIPI_DSI_LANE_BITRATE_MBPS },
    };
    bsp_lcd_handles_t h;
    ESP_RETURN_ON_ERROR(bsp_display_new_with_handles(&disp_cfg, &h), TAG, "display init failed");
    s_panel = h.panel;
    esp_lcd_panel_disp_on_off(s_panel, true);

    const lvgl_port_display_cfg_t lv_cfg = {
        .io_handle = h.io,
        .panel_handle = h.panel,
        .buffer_size = TAB5_SCREEN_W * CONFIG_TAB5_DRAW_BUF_LINES,
        .double_buffer = true,
        .hres = TAB5_SCREEN_W,
        .vres = TAB5_SCREEN_H,
        .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .rotation = { .swap_xy = false, .mirror_x = false, .mirror_y = false },
        .flags = { .buff_dma = true, .buff_spiram = false, .sw_rotate = false },
    };
    const lvgl_port_display_dsi_cfg_t dsi_cfg = { .flags = { .avoid_tearing = false } };
    s_disp = lvgl_port_add_disp_dsi(&lv_cfg, &dsi_cfg);
    ESP_RETURN_ON_FALSE(s_disp, ESP_FAIL, TAG, "LVGL display add failed");

    ESP_RETURN_ON_ERROR(bsp_touch_new(NULL, &s_touch), TAG, "touch init failed");

    lvgl_port_lock(0);
    s_indev = lv_indev_create();
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, touch_read_cb);
    lv_indev_set_display(s_indev, s_disp);
    lvgl_port_unlock();

    ESP_LOGI(TAG, "display %dx%d, draw buffers 2 x %d lines, touch ready",
             TAB5_SCREEN_W, TAB5_SCREEN_H, CONFIG_TAB5_DRAW_BUF_LINES);
    return ESP_OK;
}

void *tab5_board_framebuffer(void)
{
    void *fb = NULL;
    if (s_panel) {
        esp_lcd_dpi_panel_get_frame_buffer(s_panel, 1, &fb);
    }
    return fb;
}

bool tab5_lock(int timeout_ms)
{
    return lvgl_port_lock(timeout_ms < 0 ? 0 : (timeout_ms == 0 ? 1 : timeout_ms));
}

void tab5_unlock(void)
{
    lvgl_port_unlock();
}

esp_err_t tab5_backlight_set(int percent)
{
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    esp_err_t err = bsp_display_brightness_set(percent);
    if (err == ESP_OK) {
        s_backlight = percent;
    }
    return err;
}

int tab5_backlight_get(void)
{
    return s_backlight;
}

lv_display_t *tab5_display(void)
{
    return s_disp;
}

lv_indev_t *tab5_touch_indev(void)
{
    return s_indev;
}
