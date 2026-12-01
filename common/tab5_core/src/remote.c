/*
 * Remote-control service on the USB serial port (the same port that carries
 * the log). tools/screenshot.py, tools/touch.py and tools/tab5.py talk to it.
 *
 * Protocol (text lines; everything else on the port is ordinary log output):
 *   host -> device:  "@t5 <command> [args]\n"
 *   device -> host:  zero or more "@t5:| <text>\n" lines, then "@t5:end <command>\n"
 *                    binary data comes as "@t5:bin <len> <crc32-hex>\n" + <len> raw bytes
 * Every device message is written with ONE driver call, so log text from other
 * tasks can appear between messages but never inside one.
 */
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "esp_app_desc.h"
#include "esp_rom_crc.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "tab5.h"
#include "tab5_internal.h"

static const char *TAG = "tab5_remote";

#define CHUNK 4096
#define MAX_CMDS 64

typedef struct {
    const char *name;
    const char *help;
    tab5_remote_cmd_fn fn;
} cmd_t;

static cmd_t s_cmds[MAX_CMDS];
static int s_ncmds;
static uint8_t *s_txbuf;      /* CHUNK + header, internal RAM */

static bool send_raw(const void *data, size_t len)
{
    return usb_serial_jtag_write_bytes(data, len, pdMS_TO_TICKS(1000)) == (int)len;
}

void tab5_remote_reply(const char *fmt, ...)
{
    char line[256];
    int n = snprintf(line, sizeof(line), "@t5:| ");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(line) - 2) {
        n = sizeof(line) - 2;
    }
    line[n++] = '\n';
    send_raw(line, n);
}

static bool send_bin(const uint8_t *data, size_t len)
{
    while (len) {
        size_t n = len > CHUNK ? CHUNK : len;
        uint32_t crc = esp_rom_crc32_le(0, data, n);
        int h = snprintf((char *)s_txbuf, 64, "@t5:bin %u %08lx\n", (unsigned)n, (unsigned long)crc);
        memcpy(s_txbuf + h, data, n);
        if (!send_raw(s_txbuf, h + n)) {
            return false;
        }
        data += n;
        len -= n;
    }
    return true;
}

void tab5_remote_add_command(const char *name, const char *help, tab5_remote_cmd_fn fn)
{
    if (s_ncmds < MAX_CMDS) {
        s_cmds[s_ncmds++] = (cmd_t) { name, help, fn };
    } else {
        ESP_LOGW("tab5_remote", "command table full (%d): '%s' not added; raise MAX_CMDS", MAX_CMDS, name);
    }
}

int tab5_remote_command_count(int *max)
{
    if (max) {
        *max = MAX_CMDS;
    }
    return s_ncmds;
}

int tab5_remote_split(char *args, char **argv, int max)
{
    int n = 0;
    char *r = args, *w = args;
    while (*r && n < max) {
        while (*r == ' ') {
            r++;
        }
        if (!*r) {
            break;
        }
        argv[n++] = w;
        bool quoted = false;
        while (*r && (quoted || *r != ' ')) {
            if (*r == '"') {
                quoted = !quoted;
                r++;
            } else if (*r == '\\' && r[1]) {
                *w++ = r[1];
                r += 2;
            } else {
                *w++ = *r++;
            }
        }
        if (*r) {
            r++;
        }
        *w++ = 0;
    }
    return n;
}

/* ---- screenshot ------------------------------------------------------------------ */

/* RLE over 16-bit pixels. Token = uint16 little-endian:
 *   0x8000 | (n-1): the next pixel repeats n times (n <= 32768)
 *   (n-1):          n literal pixels follow (n <= 32768)                        */
static size_t rle565(const uint16_t *px, size_t n, uint16_t *out)
{
    size_t o = 0, i = 0;
    while (i < n) {
        size_t run = 1;
        while (i + run < n && run < 32768 && px[i + run] == px[i]) {
            run++;
        }
        if (run >= 3) {
            out[o++] = 0x8000 | (uint16_t)(run - 1);
            out[o++] = px[i];
            i += run;
            continue;
        }
        size_t start = i, lit = 0;
        while (i < n && lit < 32768) {
            if (i + 2 < n && px[i] == px[i + 1] && px[i] == px[i + 2]) {
                break;
            }
            i++;
            lit++;
        }
        out[o++] = (uint16_t)(lit - 1);
        memcpy(&out[o], &px[start], lit * 2);
        o += lit;
    }
    return o * 2;
}

static void cmd_shot(const char *args)
{
    int scale = atoi(args);
    if (scale < 1 || scale > 8) {
        scale = 1;
    }
    const int W = TAB5_SCREEN_W, H = TAB5_SCREEN_H;
    int w = W / scale, h = H / scale;
    size_t npx = (size_t)w * h;
    uint16_t *img = heap_caps_malloc(npx * 2, MALLOC_CAP_SPIRAM);
    uint16_t *rle = heap_caps_malloc(npx * 2 + 4096, MALLOC_CAP_SPIRAM);
    if (!img || !rle) {
        tab5_remote_reply("error out of memory");
        goto out;
    }

    int64_t t0 = esp_timer_get_time();
    if (!tab5_lock(2000)) {
        tab5_remote_reply("error display busy");
        goto out;
    }
    uint16_t *fb = tab5_board_framebuffer();
    if (fb) {
        esp_cache_msync(fb, (size_t)W * H * 2, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
        if (scale == 1) {
            memcpy(img, fb, npx * 2);
        } else {
            for (int y = 0; y < h; y++) {
                const uint16_t *src = fb + (size_t)y * scale * W;
                uint16_t *dst = img + (size_t)y * w;
                for (int x = 0; x < w; x++) {
                    dst[x] = src[x * scale];
                }
            }
        }
    }
    tab5_unlock();
    int64_t t1 = esp_timer_get_time();
    if (!fb) {
        tab5_remote_reply("error no frame buffer");
        goto out;
    }

    size_t clen = rle565(img, npx, rle);
    tab5_remote_reply("shot %d %d rle565 %u paused_ms %d", w, h, (unsigned)clen, (int)((t1 - t0) / 1000));
    if (!send_bin((uint8_t *)rle, clen)) {
        ESP_LOGW(TAG, "screenshot transfer failed");
    }
out:
    free(img);
    free(rle);
}

/* ---- touch injection ------------------------------------------------------------- */

static void wait_inject(void)
{
    vTaskDelay(pdMS_TO_TICKS(20));
    while (tab5_touch_inject_busy()) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(60));   /* let LVGL process the release */
}

static void cmd_tap(const char *args)
{
    int x, y, ms = 120;
    if (sscanf(args, "%d %d %d", &x, &y, &ms) < 2) {
        tab5_remote_reply("error usage: tap X Y [HOLD_MS]");
        return;
    }
    tab5_touch_inject(x, y, x, y, 0, ms);
    wait_inject();
    tab5_remote_reply("tapped %d %d", x, y);
}

static void cmd_drag(const char *args)
{
    int x1, y1, x2, y2, ms = 400;
    if (sscanf(args, "%d %d %d %d %d", &x1, &y1, &x2, &y2, &ms) < 4) {
        tab5_remote_reply("error usage: drag X1 Y1 X2 Y2 [MS]");
        return;
    }
    tab5_touch_inject(x1, y1, x2, y2, ms, 60);
    wait_inject();
    tab5_remote_reply("dragged %d %d -> %d %d", x1, y1, x2, y2);
}

/* ---- misc -------------------------------------------------------------------------- */

static void cmd_info(const char *args)
{
    const tab5_demo_t *cur = tab5_demo_current();
    const esp_app_desc_t *app = esp_app_get_description();
    char sha[17];
    esp_app_get_elf_sha256(sha, sizeof(sha));
    tab5_remote_reply("app %s", app->project_name);
    tab5_remote_reply("elf_sha256 %s", sha);
    tab5_remote_reply("uptime_ms %lld", esp_timer_get_time() / 1000);
    tab5_remote_reply("screen %d %d", TAB5_SCREEN_W, TAB5_SCREEN_H);
    tab5_remote_reply("demo %s", cur ? cur->name : "-");
    tab5_remote_reply("heap_internal %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    tab5_remote_reply("heap_internal_min %u", (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    tab5_remote_reply("heap_internal_largest %u", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    /* DMA-capable internal RAM: what drivers, HTTPS (AES DMA) and the display need */
    tab5_remote_reply("heap_dma %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    tab5_remote_reply("heap_dma_min %u", (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    tab5_remote_reply("heap_dma_largest %u", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    tab5_remote_reply("heap_psram %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    tab5_remote_reply("heap_psram_min %u", (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    tab5_remote_reply("backlight %d", tab5_backlight_get());
    tab5_remote_reply("board_version %d (%s)", tab5_board_version(), tab5_board_panel_name());
    tab5_remote_reply("refresh_hz %.1f", tab5_display_refresh_hz());
    tab5_remote_reply("remote_cmds %d of %d", s_ncmds, MAX_CMDS);
}

static void cmd_demos(const char *args)
{
    for (tab5_demo_t *d = tab5_demo_first(); d; d = d->next) {
        tab5_remote_reply("%s\t%s\t%s", d->name, d->title ? d->title : "", d->description ? d->description : "");
    }
}

static void cmd_launch(const char *args)
{
    if (!tab5_demo_find(args)) {
        tab5_remote_reply("error no demo '%s'", args);
        return;
    }
    tab5_demo_launch(args);
    vTaskDelay(pdMS_TO_TICKS(300));
    tab5_remote_reply("launched %s", args);
}

static void cmd_back(const char *args)
{
    tab5_demo_back();
    vTaskDelay(pdMS_TO_TICKS(300));
    tab5_remote_reply("back");
}

/* "texts": every visible label of the current screen, one per line (tests use
 * it to catch error messages on screen, e.g. "Camera did not start"). */
#define TEXTS_MAX 64
#define TEXT_LEN 200

static int collect_texts(lv_obj_t *obj, char (*out)[TEXT_LEN], int n)
{
    if (!obj || n >= TEXTS_MAX || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        return n;
    }
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char *t = lv_label_get_text(obj);
        if (t && *t) {
            int k = 0;
            for (; *t && k < TEXT_LEN - 1; t++) {
                out[n][k++] = (*t == '\n' || *t == '\r') ? '|' : *t;
            }
            out[n][k] = 0;
            n++;
        }
    }
    uint32_t cnt = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < cnt && n < TEXTS_MAX; i++) {
        n = collect_texts(lv_obj_get_child(obj, i), out, n);
    }
    return n;
}

static void cmd_texts(const char *args)
{
    char (*t)[TEXT_LEN] = heap_caps_malloc(TEXTS_MAX * TEXT_LEN, MALLOC_CAP_SPIRAM);
    if (!t) {
        tab5_remote_reply("error out of memory");
        return;
    }
    if (!tab5_lock(2000)) {
        free(t);
        tab5_remote_reply("error display busy");
        return;
    }
    /* top layer first (warnings, pop-ups): a full menu alone fills the 64 slots */
    int n = collect_texts(lv_layer_top(), t, 0);
    n = collect_texts(lv_screen_active(), t, n);
    tab5_unlock();
    for (int i = 0; i < n; i++) {
        tab5_remote_reply("text %s", t[i]);
    }
    tab5_remote_reply("texts %d", n);
    free(t);
}

static void cmd_help(const char *args)
{
    for (int i = 0; i < s_ncmds; i++) {
        tab5_remote_reply("%-8s %s", s_cmds[i].name, s_cmds[i].help);
    }
}

/* ---- task -------------------------------------------------------------------------- */

static void handle_line(char *line)
{
    char *p = strstr(line, "@t5 ");
    if (!p) {
        return;
    }
    p += 4;
    while (*p == ' ') {
        p++;
    }
    char *args = p;
    while (*args && *args != ' ') {
        args++;
    }
    size_t cmdlen = args - p;
    while (*args == ' ') {
        args++;
    }
    char cmd[24];
    if (cmdlen == 0 || cmdlen >= sizeof(cmd)) {
        return;
    }
    memcpy(cmd, p, cmdlen);
    cmd[cmdlen] = 0;
    bool found = false;
    for (int i = 0; i < s_ncmds; i++) {
        if (strcmp(s_cmds[i].name, cmd) == 0) {
            s_cmds[i].fn(args);
            found = true;
            break;
        }
    }
    if (!found) {
        tab5_remote_reply("error unknown command '%s' (try: help)", cmd);
    }
    char end[48];
    int n = snprintf(end, sizeof(end), "@t5:end %s\n", cmd);
    send_raw(end, n);
}

static void remote_task(void *arg)
{
    static char line[512];
    size_t len = 0;
    uint8_t buf[64];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), portMAX_DELAY);
        for (int i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n' || c == '\r') {
                line[len] = 0;
                if (len) {
                    handle_line(line);
                }
                len = 0;
            } else if (len < sizeof(line) - 1) {
                line[len++] = c;
            }
        }
    }
}

void tab5_remote_start(void)
{
#if CONFIG_TAB5_REMOTE_ENABLE
    /* rx: the driver's interrupt DROPS bytes when this buffer is full, so uploads
     * (fs put, cam inject) send chunks smaller than it and wait for an ack. */
    usb_serial_jtag_driver_config_t cfg = { .tx_buffer_size = 16384, .rx_buffer_size = TAB5_REMOTE_RX_BUFFER };
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "USB serial driver install failed: remote control off");
        return;
    }
    usb_serial_jtag_vfs_use_driver();
    s_txbuf = heap_caps_malloc(CHUNK + 64, MALLOC_CAP_INTERNAL);

    tab5_remote_add_command("help", "list commands", cmd_help);
    tab5_remote_add_command("info", "uptime, current demo, free memory", cmd_info);
    tab5_remote_add_command("shot", "[SCALE] screenshot (used by tools/screenshot.py)", cmd_shot);
    tab5_remote_add_command("tap", "X Y [HOLD_MS] tap the screen", cmd_tap);
    tab5_remote_add_command("drag", "X1 Y1 X2 Y2 [MS] drag a finger", cmd_drag);
    tab5_remote_add_command("demos", "list demos", cmd_demos);
    tab5_remote_add_command("launch", "NAME open a demo", cmd_launch);
    tab5_remote_add_command("back", "stop the demo, back to the menu", cmd_back);
    tab5_remote_add_command("texts", "visible text labels of the current screen", cmd_texts);
    xTaskCreatePinnedToCore(remote_task, "tab5_remote", 6144, NULL, 2, NULL, 0);
    ESP_LOGI(TAG, "remote control ready on USB serial (send \"@t5 help\")");
#endif
}
