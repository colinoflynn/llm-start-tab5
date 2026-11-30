/*
 * sys_info: "what is in this thing?" One scrolling page with the chip, memory,
 * board variant, Wi-Fi chip, software versions, the flash layout with usage
 * bars, and a quick speed test.
 *
 * Pattern shown here: start() builds the page from facts that are quick to
 * read; a background task gathers the slow ones (I2C scan, Wi-Fi chip, speed
 * test) and fills them in under tab5_lock(). stop() waits for that task.
 */
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "tab5.h"
#include "tab5_storage.h"
#include "info.h"

static const char *TAG = "sys_info";

static struct {
    lv_obj_t *chip, *mem, *board, *wifi, *sw, *bench, *bench_btn;
    lv_obj_t *part_bar[SI_MAX_PARTS], *part_lbl[SI_MAX_PARTS];
    lv_timer_t *timer;
    TaskHandle_t task;
    SemaphoreHandle_t done;
    volatile bool stop;
    volatile bool want_bench;
    si_info_t *info;            /* PSRAM */
} s;

static lv_obj_t *section(lv_obj_t *parent, const char *title)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 6, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *t = lv_label_create(card);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(t, lv_color_hex(0x40c4ff), 0);
    return card;
}

static lv_obj_t *body(lv_obj_t *card)
{
    lv_obj_t *l = lv_label_create(card);
    lv_obj_set_width(l, lv_pct(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_label_set_text(l, "...");
    return l;
}

static void fmt(uint64_t b, char *buf)
{
    tab5_storage_format_size(b, buf, 16);
}

static void show_chip(const si_info_t *in)
{
    char f[16], p[16];
    fmt(in->flash_bytes, f);
    fmt(in->psram_bytes, p);
    lv_label_set_text_fmt(s.chip,
                          "%s, revision v%d.%d (%s)\n"
                          "%d cores at %d MHz (RISC-V)\n"
                          "Flash %s, PSRAM %s\n"
                          "This firmware is built for chips %s",
                          in->chip, in->rev_major, in->rev_minor, in->rev_major >= 3 ? "v3 or newer" : "below v3",
                          in->cores, in->cpu_mhz, f, p, in->built_for_rev_ge_v3 ? "v3.0 and newer" : "below v3.0");
}

static void show_mem(void)
{
    char a[16], b[16], c[16], d[16];
    fmt(heap_caps_get_free_size(MALLOC_CAP_INTERNAL), a);
    fmt(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), b);
    fmt(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), c);
    fmt(heap_caps_get_free_size(MALLOC_CAP_SPIRAM), d);
    int64_t up = esp_timer_get_time() / 1000000;
    lv_label_set_text_fmt(s.mem,
                          "Internal RAM free: %s (lowest so far %s, biggest piece %s)\n"
                          "PSRAM free: %s\n"
                          "Up for %dh %02dm %02ds",
                          a, b, c, d, (int)(up / 3600), (int)(up / 60 % 60), (int)(up % 60));
}

static void show_parts(const si_info_t *in)
{
    for (int i = 0; i < in->n_parts && s.part_lbl[i]; i++) {
        const si_part_t *p = &in->parts[i];
        char sz[16], us[16] = "";
        fmt(p->size, sz);
        if (p->used >= 0) {
            fmt(p->used, us);
        }
        lv_label_set_text_fmt(s.part_lbl[i], "%s (%s %s) at 0x%06lx: %s%s%s", p->label, p->type, p->subtype,
                              (unsigned long)p->offset, p->used >= 0 ? us : sz, p->used >= 0 ? " used of " : "",
                              p->used >= 0 ? sz : "");
        lv_bar_set_value(s.part_bar[i], p->used >= 0 ? (int)(p->used * 1000 / p->size) : 0, LV_ANIM_OFF);
        /* grey track; blue = used. A track without a bar: usage not known */
        lv_obj_set_style_bg_color(s.part_bar[i], lv_color_hex(p->used >= 0 ? 0x455a64 : 0x263238), 0);
    }
}

static void show_slow(const si_info_t *in)
{
    show_parts(in);
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "Board version %d: panel %s, touch %s\nChips on the internal I2C bus:",
                     in->board_version, in->panel, in->touch);
    for (int i = 0; i < in->n_i2c && n < (int)sizeof(buf) - 48; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, "\n  0x%02x %s", in->i2c[i], si_i2c_name(in->i2c[i]));
    }
    lv_label_set_text(s.board, buf);
    lv_label_set_text_fmt(s.wifi,
                          "Wi-Fi chip: ESP32-C6, state %s\n"
                          "Firmware: %s\n"
                          "MAC (main chip): %s\n"
                          "MAC (Wi-Fi): %s",
                          in->wifi_state, in->wifi_fw[0] ? in->wifi_fw : "(Wi-Fi not started yet)",
                          in->mac_base, in->mac_wifi[0] ? in->mac_wifi : "-");
}

static void show_bench(void)
{
    const si_bench_t *b = si_bench_last();
    if (!b->done) {
        lv_label_set_text(s.bench, "Measuring...");
        return;
    }
    lv_label_set_text_fmt(s.bench,
                          "Integer: %.1f million steps/s (one core)\n"
                          "Float: %.1f million multiply-adds/s\n"
                          "Copy in internal RAM: %.0f MB/s\n"
                          "Copy in PSRAM: %.0f MB/s",
                          b->int_mops, b->float_mflops, b->sram_mbps, b->psram_mbps);
}

static void every_second(lv_timer_t *t)
{
    show_mem();
}

static void bench_clicked(lv_event_t *e)
{
    s.want_bench = true;
    lv_label_set_text(s.bench, "Measuring...");
}

static void worker(void *arg)
{
    tab5_storage_internal_mount();   /* so its usage can be shown (normally already mounted) */
    si_collect(s.info, false);
    if (tab5_lock(-1)) {
        if (!s.stop) {
            show_slow(s.info);
        }
        tab5_unlock();
    }
    bool first = !si_bench_last()->done;
    while (!s.stop) {
        if (first || s.want_bench) {
            first = false;
            s.want_bench = false;
            si_bench_run(NULL);
            ESP_LOGI(TAG, "bench: int %.1f Msteps/s, float %.1f MFLOPS, sram %.0f MB/s, psram %.0f MB/s",
                     si_bench_last()->int_mops, si_bench_last()->float_mflops, si_bench_last()->sram_mbps,
                     si_bench_last()->psram_mbps);
            tab5_lock(-1);
            if (!s.stop) {
                show_bench();
            }
            tab5_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    xSemaphoreGive(s.done);
    vTaskDelete(NULL);
}

static void sys_info_start(lv_obj_t *screen)
{
    memset(&s, 0, sizeof(s));
    s.info = heap_caps_calloc(1, sizeof(si_info_t), MALLOC_CAP_SPIRAM);
    s.done = xSemaphoreCreateBinary();
    si_collect(s.info, true);

    lv_obj_t *col = lv_obj_create(screen);
    lv_obj_set_size(col, lv_pct(100), lv_pct(100));
    lv_obj_set_style_pad_all(col, 12, 0);
    lv_obj_set_style_border_width(col, 0, 0);
    lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 12, 0);

    s.chip = body(section(col, "Chip"));
    show_chip(s.info);
    s.mem = body(section(col, "Memory"));
    show_mem();
    s.board = body(section(col, "Board"));
    lv_label_set_text(s.board, "Looking...");
    s.wifi = body(section(col, "Wi-Fi chip and addresses"));
    lv_label_set_text(s.wifi, "Looking...");

    lv_obj_t *sw = section(col, "Software");
    s.sw = body(sw);
    lv_label_set_text_fmt(s.sw, "ESP-IDF %s\nFirmware '%s' %s, built %s\nLast restart: %s", s.info->idf,
                          s.info->app, s.info->app_version, s.info->build, s.info->reset_reason);

    lv_obj_t *pc = section(col, "Flash layout (partitions)");
    for (int i = 0; i < s.info->n_parts; i++) {
        s.part_lbl[i] = lv_label_create(pc);
        lv_obj_set_style_text_font(s.part_lbl[i], &lv_font_montserrat_20, 0);
        s.part_bar[i] = lv_bar_create(pc);
        lv_obj_set_size(s.part_bar[i], lv_pct(100), 14);
        lv_bar_set_range(s.part_bar[i], 0, 1000);
        lv_obj_set_style_bg_opa(s.part_bar[i], LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(s.part_bar[i], lv_color_hex(0x40c4ff), LV_PART_INDICATOR);
    }
    show_parts(s.info);

    lv_obj_t *bc = section(col, "Speed test");
    s.bench = body(bc);
    show_bench();
    s.bench_btn = lv_button_create(bc);
    lv_obj_set_size(s.bench_btn, 260, 70);
    lv_obj_add_event_cb(s.bench_btn, bench_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(s.bench_btn);
    lv_label_set_text(bl, LV_SYMBOL_REFRESH " Run again");
    lv_obj_center(bl);

    s.timer = lv_timer_create(every_second, 1000, NULL);
    /* Low priority, so the speed test does not stop the screen or the USB tools.
     * Core 0: probing the I2C bus from core 1 gave false answers (every odd
     * address "found") on the bench board; from core 0 it is reliable. */
    xTaskCreatePinnedToCore(worker, "sys_info", 4096, NULL, 1, &s.task, 0);
}

static void sys_info_stop(void)
{
    s.stop = true;
    xSemaphoreTake(s.done, portMAX_DELAY);   /* worker has exited */
    vSemaphoreDelete(s.done);
    tab5_lock(-1);
    lv_timer_delete(s.timer);
    tab5_unlock();
    heap_caps_free(s.info);
}

__attribute__((constructor)) static void sys_info_register_remote(void)
{
    si_register_remote();
}

TAB5_DEMO(sys_info,
          .title = "System Info",
          .description = "Chip, memory, board variant, flash layout, speed test.",
          .icon = LV_SYMBOL_SETTINGS,
          .order = 520,
          .group = "Board and files",
          .start = sys_info_start,
          .stop = sys_info_stop);
