/*
 * sys_info: gathering the facts about this Tab5, and the `sysinfo` remote
 * command that prints them as JSON (one JSON document over several reply
 * lines, so `python tools/tab5.py sysinfo > info.json` gives a valid file).
 */
#include <string.h>
#include <stdio.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_chip_info.h"
#include "esp_system.h"
#include "esp_idf_version.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "esp_flash.h"
#include "esp_partition.h"
#include "esp_image_format.h"
#include "nvs.h"
#include "hal/efuse_hal.h"
#include "driver/i2c_master.h"
#include "bsp/m5stack_tab5.h"
#include "esp_hosted.h"
#include "esp_wifi.h"
#include "tab5.h"
#include "tab5_wifi.h"
#include "tab5_storage.h"
#include "info.h"

static si_bench_t s_bench;

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external pin";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_PANIC:     return "crash (panic)";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "wake from deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout (low power)";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB (flash/reset tool)";
    case ESP_RST_JTAG:      return "JTAG";
    case ESP_RST_EFUSE:     return "efuse error";
    case ESP_RST_PWR_GLITCH: return "power glitch";
    case ESP_RST_CPU_LOCKUP: return "CPU lock-up";
    default:                return "unknown";
    }
}

const char *si_i2c_name(uint8_t a)
{
    switch (a) {
    case 0x14: case 0x5D: return "GT911 touch";
    case 0x55: return "ST712x touch";
    case 0x32: return "RX8130 clock (RTC)";
    case 0x43: return "PI4IOE5V6408 IO expander 1";
    case 0x44: return "PI4IOE5V6408 IO expander 2";
    case 0x10: case 0x11: return "ES8388 audio codec (speaker)";
    case 0x40: return "ES7210 microphone ADC";
    case 0x41: return "INA226 battery/power monitor";
    case 0x68: case 0x69: return "BMI270 motion sensor";
    case 0x36: return "SC2356 camera";
    default:   return "?";
    }
}

static void fmt_mac(char *buf, const uint8_t *m)
{
    sprintf(buf, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* Same test the BSP does at boot: which touch chip answers, and for ST712x
 * its firmware byte (1 = ST7121 panel, 3 = ST7123 panel). */
static void detect_board(si_info_t *info)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    info->board_version = 0;
    strcpy(info->panel, "unknown");
    strcpy(info->touch, "unknown");
    if (!bus) {
        return;
    }
    if (i2c_master_probe(bus, 0x55, 50) == ESP_OK) {
        i2c_device_config_t cfg = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x55,
                                    .scl_speed_hz = 400000 };
        i2c_master_dev_handle_t dev;
        uint8_t fw = 0, reg[2] = { 0, 0 };
        if (i2c_master_bus_add_device(bus, &cfg, &dev) == ESP_OK) {
            i2c_master_transmit_receive(dev, reg, 2, &fw, 1, 100);
            i2c_master_bus_rm_device(dev);
        }
        if (fw == 1) {
            info->board_version = 3;
            strcpy(info->panel, "ST7121");
        } else if (fw == 3) {
            info->board_version = 2;
            strcpy(info->panel, "ST7123");
        } else {
            strcpy(info->panel, "ST712x (unknown)");
        }
        snprintf(info->touch, sizeof(info->touch), "ST712x (firmware %u)", fw);
    } else if (i2c_master_probe(bus, 0x14, 50) == ESP_OK || i2c_master_probe(bus, 0x5D, 50) == ESP_OK) {
        info->board_version = 1;
        strcpy(info->panel, "ILI9881C");
        strcpy(info->touch, "GT911");
    }
}

static void scan_i2c(si_info_t *info)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    info->n_i2c = 0;
    for (int a = 0x08; bus && a < 0x78 && info->n_i2c < SI_MAX_I2C; a++) {
        if (i2c_master_probe(bus, a, 20) == ESP_OK) {
            info->i2c[info->n_i2c++] = a;
        }
    }
}

static void collect_parts(si_info_t *info)
{
    info->n_parts = 0;
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it && info->n_parts < SI_MAX_PARTS; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        si_part_t *o = &info->parts[info->n_parts++];
        snprintf(o->label, sizeof(o->label), "%s", p->label);
        o->offset = p->address;
        o->size = p->size;
        o->used = -1;
        if (p->type == ESP_PARTITION_TYPE_APP) {
            strcpy(o->type, "app");
            snprintf(o->subtype, sizeof(o->subtype), p->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY ? "factory" : "ota");
            esp_partition_pos_t pos = { .offset = p->address, .size = p->size };
            esp_image_metadata_t md;
            if (esp_image_get_metadata(&pos, &md) == ESP_OK) {
                o->used = md.image_len;
            }
        } else {
            strcpy(o->type, "data");
            switch (p->subtype) {
            case ESP_PARTITION_SUBTYPE_DATA_NVS: {
                strcpy(o->subtype, "nvs");
                nvs_stats_t st;
                if (nvs_get_stats(p->label, &st) == ESP_OK && st.total_entries) {
                    o->used = (int64_t)p->size * st.used_entries / st.total_entries;
                }
                break;
            }
            case ESP_PARTITION_SUBTYPE_DATA_PHY: strcpy(o->subtype, "phy"); break;
            case ESP_PARTITION_SUBTYPE_DATA_FAT: {
                strcpy(o->subtype, "fat");
                uint64_t t, f;
                if (strcmp(p->label, "storage") == 0 && tab5_storage_internal_mounted()
                    && tab5_storage_space(TAB5_STORAGE_INTERNAL_PATH, &t, &f) == ESP_OK && t) {
                    /* FAT size is a bit smaller than the partition (wear-levelling) */
                    o->used = (int64_t)((double)(t - f) / t * p->size);
                }
                break;
            }
            default: snprintf(o->subtype, sizeof(o->subtype), "0x%02x", p->subtype); break;
            }
        }
    }
    esp_partition_iterator_release(it);
}

void si_collect(si_info_t *info, bool quick)
{
    memset(info, 0, sizeof(*info));
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    snprintf(info->chip, sizeof(info->chip), "%s", ci.model == CHIP_ESP32P4 ? "ESP32-P4" : "ESP32-?");
    uint32_t rev = efuse_hal_chip_revision();
    info->rev_major = rev / 100;
    info->rev_minor = rev % 100;
    info->cores = ci.cores;
    info->cpu_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
#if CONFIG_ESP32P4_SELECTS_REV_LESS_V3
    info->built_for_rev_ge_v3 = false;
#else
    info->built_for_rev_ge_v3 = true;
#endif
    esp_flash_get_physical_size(NULL, &info->flash_bytes);
    info->psram_bytes = esp_psram_get_size();

    info->heap_int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    info->heap_int_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    info->heap_int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    info->heap_psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    info->heap_psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

    uint8_t mac[6];
    if (esp_efuse_mac_get_default(mac) == ESP_OK) {
        fmt_mac(info->mac_base, mac);
    }
    tab5_wifi_state_t ws = tab5_wifi_state();
    snprintf(info->wifi_state, sizeof(info->wifi_state), "%s", tab5_wifi_state_name(ws));

    snprintf(info->idf, sizeof(info->idf), "%s", esp_get_idf_version());
    const esp_app_desc_t *app = esp_app_get_description();
    snprintf(info->app, sizeof(info->app), "%s", app->project_name);
    snprintf(info->app_version, sizeof(info->app_version), "%s", app->version);
    snprintf(info->build, sizeof(info->build), "%s %s", app->date, app->time);
    esp_app_get_elf_sha256(info->elf_sha, sizeof(info->elf_sha));
    info->uptime_ms = esp_timer_get_time() / 1000;
    snprintf(info->reset_reason, sizeof(info->reset_reason), "%s", reset_name(esp_reset_reason()));

    collect_parts(info);
    if (quick) {
        return;
    }
    /* Hold the display lock while probing: the LVGL task polls the touch chip on
     * the same bus, and probing while it does gives false answers. */
    tab5_lock(-1);
    detect_board(info);
    scan_i2c(info);
    tab5_unlock();
    /* The C6 is only reachable once the Wi-Fi helper has started it
     * (state is not OFF); never start it from here. */
    if (ws != TAB5_WIFI_OFF) {
        esp_hosted_coprocessor_fwver_t v = { 0 };
        if (esp_hosted_get_coprocessor_fwversion(&v) == 0) {
            snprintf(info->wifi_fw, sizeof(info->wifi_fw), "ESP-Hosted %lu.%lu.%lu", (unsigned long)v.major1,
                     (unsigned long)v.minor1, (unsigned long)v.patch1);
        }
        if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
            fmt_mac(info->mac_wifi, mac);
        }
    }
}

/* ---- benchmark ---------------------------------------------------------------- */

static float mbps(size_t bytes, int64_t us)
{
    return us > 0 ? (float)bytes / us : 0;   /* bytes per microsecond = MB/s */
}

void si_bench_run(si_bench_t *out)
{
    si_bench_t b = { 0 };
    /* integer: a small pseudo-random generator, 20 million steps */
    const uint32_t N = 20 * 1000 * 1000;
    volatile uint32_t sink;
    uint32_t x = 2463534242u, acc = 0;
    int64_t t0 = esp_timer_get_time();
    for (uint32_t i = 0; i < N; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        acc += x * 2654435761u;
    }
    int64_t t1 = esp_timer_get_time();
    sink = acc;
    (void)sink;
    b.int_mops = (float)N / (t1 - t0);

    /* float: 4 independent multiply-add chains */
    const uint32_t M = 5 * 1000 * 1000;
    float a0 = 1.0f, a1 = 1.1f, a2 = 1.2f, a3 = 1.3f;
    const float k = 0.999999f, c = 0.000001f;
    t0 = esp_timer_get_time();
    for (uint32_t i = 0; i < M; i++) {
        a0 = a0 * k + c;
        a1 = a1 * k + c;
        a2 = a2 * k + c;
        a3 = a3 * k + c;
    }
    t1 = esp_timer_get_time();
    volatile float fs = a0 + a1 + a2 + a3;
    (void)fs;
    b.float_mflops = (float)M * 4 / (t1 - t0);

    /* memory copy speed */
    const size_t PS = 1024 * 1024, IS = 16 * 1024;
    uint8_t *p1 = heap_caps_malloc(PS, MALLOC_CAP_SPIRAM), *p2 = heap_caps_malloc(PS, MALLOC_CAP_SPIRAM);
    if (p1 && p2) {
        memset(p1, 1, PS);
        t0 = esp_timer_get_time();
        for (int i = 0; i < 8; i++) {
            memcpy(p2, p1, PS);
        }
        b.psram_mbps = mbps(8 * PS, esp_timer_get_time() - t0);
    }
    heap_caps_free(p1);
    heap_caps_free(p2);
    uint8_t *i1 = heap_caps_malloc(IS, MALLOC_CAP_INTERNAL), *i2 = heap_caps_malloc(IS, MALLOC_CAP_INTERNAL);
    if (i1 && i2) {
        memset(i1, 1, IS);
        t0 = esp_timer_get_time();
        for (int i = 0; i < 256; i++) {
            memcpy(i2, i1, IS);
        }
        b.sram_mbps = mbps(256 * IS, esp_timer_get_time() - t0);
    }
    heap_caps_free(i1);
    heap_caps_free(i2);
    b.done = true;
    s_bench = b;
    if (out) {
        *out = b;
    }
}

const si_bench_t *si_bench_last(void)
{
    return &s_bench;
}

/* ---- remote command: sysinfo -------------------------------------------------- */

#define R tab5_remote_reply

static void cmd_sysinfo(const char *args)
{
    si_info_t *in = heap_caps_calloc(1, sizeof(si_info_t), MALLOC_CAP_SPIRAM);
    if (!in) {
        R("error out of memory");
        return;
    }
    si_collect(in, false);
    if (!s_bench.done || strstr(args, "bench")) {
        si_bench_run(NULL);
    }
    R("{");
    R("  \"chip\": \"%s\",", in->chip);
    R("  \"chip_revision\": \"v%d.%d\", \"chip_rev_major\": %d, \"chip_rev_minor\": %d,", in->rev_major,
      in->rev_minor, in->rev_major, in->rev_minor);
    R("  \"chip_rev_ge_v3\": %s, \"firmware_built_for_rev_ge_v3\": %s,", in->rev_major >= 3 ? "true" : "false",
      in->built_for_rev_ge_v3 ? "true" : "false");
    R("  \"cores\": %d, \"cpu_mhz\": %d,", in->cores, in->cpu_mhz);
    R("  \"flash_bytes\": %lu, \"psram_bytes\": %lu,", (unsigned long)in->flash_bytes, (unsigned long)in->psram_bytes);
    R("  \"heap_internal_free\": %lu, \"heap_internal_min\": %lu, \"heap_internal_largest\": %lu,",
      (unsigned long)in->heap_int_free, (unsigned long)in->heap_int_min, (unsigned long)in->heap_int_largest);
    R("  \"heap_psram_free\": %lu, \"heap_psram_total\": %lu,", (unsigned long)in->heap_psram_free,
      (unsigned long)in->heap_psram_total);
    R("  \"board_version\": %d, \"panel\": \"%s\", \"touch\": \"%s\",", in->board_version, in->panel, in->touch);
    R("  \"wifi_chip\": \"ESP32-C6\", \"wifi_state\": \"%s\", \"wifi_fw\": %s%s%s,", in->wifi_state,
      in->wifi_fw[0] ? "\"" : "", in->wifi_fw[0] ? in->wifi_fw : "null", in->wifi_fw[0] ? "\"" : "");
    R("  \"mac_base\": \"%s\", \"mac_wifi\": %s%s%s,", in->mac_base, in->mac_wifi[0] ? "\"" : "",
      in->mac_wifi[0] ? in->mac_wifi : "null", in->mac_wifi[0] ? "\"" : "");
    R("  \"idf_version\": \"%s\", \"app\": \"%s\", \"app_version\": \"%s\",", in->idf, in->app, in->app_version);
    R("  \"build_time\": \"%s\", \"elf_sha256\": \"%s\",", in->build, in->elf_sha);
    R("  \"uptime_ms\": %lld, \"reset_reason\": \"%s\",", (long long)in->uptime_ms, in->reset_reason);
    R("  \"i2c_devices\": [");
    for (int i = 0; i < in->n_i2c; i++) {
        R("    {\"addr\": \"0x%02x\", \"probably\": \"%s\"}%s", in->i2c[i], si_i2c_name(in->i2c[i]),
          i + 1 < in->n_i2c ? "," : "");
    }
    R("  ],");
    R("  \"partitions\": [");
    for (int i = 0; i < in->n_parts; i++) {
        si_part_t *p = &in->parts[i];
        R("    {\"label\": \"%s\", \"type\": \"%s\", \"subtype\": \"%s\", \"offset\": %lu, \"size\": %lu, \"used\": %lld}%s",
          p->label, p->type, p->subtype, (unsigned long)p->offset, (unsigned long)p->size, (long long)p->used,
          i + 1 < in->n_parts ? "," : "");
    }
    R("  ],");
    R("  \"bench_int_mops\": %.1f, \"bench_float_mflops\": %.1f,", s_bench.int_mops, s_bench.float_mflops);
    R("  \"bench_psram_copy_mbps\": %.1f, \"bench_sram_copy_mbps\": %.1f", s_bench.psram_mbps, s_bench.sram_mbps);
    R("}");
    heap_caps_free(in);
}

void si_register_remote(void)
{
    tab5_remote_add_command("sysinfo", "[bench] chip, memory, board, partitions as JSON (for setup scripts)", cmd_sysinfo);
}
