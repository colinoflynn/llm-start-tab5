/* sys_info: collecting the facts (info.c), shared by the screen and the
 * `sysinfo` remote command. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct {
    char label[17];
    char type[12];      /* "app" / "data" */
    char subtype[12];   /* "factory", "nvs", "fat", ... */
    uint32_t offset, size;
    int64_t used;       /* bytes in use, -1 = unknown */
} si_part_t;

#define SI_MAX_PARTS 12
#define SI_MAX_I2C 24

typedef struct {
    /* chip */
    char chip[16];
    int rev_major, rev_minor;
    int cores, cpu_mhz;
    bool built_for_rev_ge_v3;   /* how this firmware was built */
    uint32_t flash_bytes, psram_bytes;
    /* memory now */
    uint32_t heap_int_free, heap_int_min, heap_int_largest, heap_psram_free, heap_psram_total;
    /* board */
    int board_version;          /* 1 ILI9881C+GT911, 2 ST7123, 3 ST7121, 0 unknown */
    char panel[24], touch[32];
    uint8_t i2c[SI_MAX_I2C];
    int n_i2c;
    /* Wi-Fi co-processor */
    char wifi_state[16];
    char wifi_fw[24];           /* "" if the Wi-Fi chip is not started */
    char mac_base[18], mac_wifi[18];
    /* software */
    char idf[32], app[32], app_version[32], build[32], elf_sha[17];
    int64_t uptime_ms;
    char reset_reason[24];
    /* partitions */
    si_part_t parts[SI_MAX_PARTS];
    int n_parts;
} si_info_t;

typedef struct {
    bool done;
    float int_mops;        /* million integer loop steps per second, one core */
    float float_mflops;    /* million float multiply-adds per second, one core */
    float psram_mbps;      /* memcpy PSRAM -> PSRAM, MB/s */
    float sram_mbps;       /* memcpy internal RAM -> internal RAM, MB/s */
} si_bench_t;

/* Fill everything except the slow parts (I2C scan, Wi-Fi details) when quick=true.
 * Safe from any task, but not from LVGL callbacks when quick=false. */
void si_collect(si_info_t *info, bool quick);
/* Runs ~0.5 s on the calling core. Result also kept for later si_bench_last(). */
void si_bench_run(si_bench_t *out);
const si_bench_t *si_bench_last(void);
const char *si_i2c_name(uint8_t addr);
void si_register_remote(void);
