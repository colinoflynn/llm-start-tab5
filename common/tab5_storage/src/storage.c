/*
 * Tab5 storage: microSD card (SDMMC slot 0, 4-bit) and the internal FAT
 * partition "storage" (wear-levelled), see tab5_storage.h.
 *
 * Why not just bsp_sdcard_mount()? The BSP keeps the SD power regulator
 * claimed when mounting fails (no card), so a second attempt leaks it, and it
 * has no reference count for several demos. We use the BSP's pin and host
 * settings and do the mount here.
 *
 * The Wi-Fi chip (ESP32-C6) is on SDMMC slot 1 of the same controller; ESP-IDF
 * shares the controller between both slots, and mounting/unmounting the card
 * only touches slot 0.
 */
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "wear_levelling.h"
#include "sdmmc_cmd.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "driver/sdmmc_host.h"
#include "bsp/m5stack_tab5.h"
#include "tab5.h"
#include "tab5_storage.h"
#include "storage_internal.h"

static const char *TAG = "tab5_storage";

#define SD_LDO_CHANNEL 4      /* on-chip LDO VO4 powers the card slot's IO (as in the BSP) */

static SemaphoreHandle_t s_mutex;
static StaticSemaphore_t s_mutex_buf;

static sdmmc_card_t *s_card;
static sd_pwr_ctrl_handle_t s_sd_pwr;
static int s_sd_users;

static bool s_int_mounted;
static wl_handle_t s_wl = WL_INVALID_HANDLE;

static void lock(void)
{
    /* created on first use; the first caller is the start-up task, before any demo */
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateRecursiveMutexStatic(&s_mutex_buf);
    }
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGiveRecursive(s_mutex);
}

/* ---- microSD --------------------------------------------------------------------- */

esp_err_t tab5_storage_sd_mount(void)
{
    lock();
    if (s_card) {
        s_sd_users++;
        unlock();
        return ESP_OK;
    }
    int64_t t0 = esp_timer_get_time();
    sdmmc_host_t host;
    sdmmc_slot_config_t slot;
    bsp_sdcard_get_sdmmc_host(SDMMC_HOST_SLOT_0, &host);
    bsp_sdcard_sdmmc_get_slot(SDMMC_HOST_SLOT_0, &slot);

    sd_pwr_ctrl_ldo_config_t ldo = { .ldo_chan_id = SD_LDO_CHANNEL };
    esp_err_t err = sd_pwr_ctrl_new_on_chip_ldo(&ldo, &s_sd_pwr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD power regulator: %s", esp_err_to_name(err));
        unlock();
        return err;
    }
    host.pwr_ctrl_handle = s_sd_pwr;

    esp_vfs_fat_mount_config_t mcfg = {
        .format_if_mount_failed = false,      /* never erase someone's card */
        .max_files = 8,
        .allocation_unit_size = 16 * 1024,
        .disk_status_check_enable = true,     /* a pulled card gives errors, not hangs */
    };
    /* quieter: "no card" is a normal answer, not an error worth 10 red lines */
    esp_log_level_set("sdmmc_common", ESP_LOG_NONE);
    esp_log_level_set("sdmmc_sd", ESP_LOG_NONE);
    esp_log_level_set("vfs_fat_sdmmc", ESP_LOG_NONE);
    err = esp_vfs_fat_sdmmc_mount(TAB5_STORAGE_SD_PATH, &host, &slot, &mcfg, &s_card);
    esp_log_level_set("sdmmc_common", ESP_LOG_WARN);
    esp_log_level_set("sdmmc_sd", ESP_LOG_WARN);
    esp_log_level_set("vfs_fat_sdmmc", ESP_LOG_WARN);
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (err != ESP_OK) {
        s_card = NULL;
        sd_pwr_ctrl_del_on_chip_ldo(s_sd_pwr);
        s_sd_pwr = NULL;
        esp_err_t ret;
        if (err == ESP_FAIL) {
            /* the card answered but f_mount found no FAT file system */
            ret = ESP_ERR_NOT_SUPPORTED;
            ESP_LOGW(TAG, "SD card found but not FAT-formatted (exFAT cards over 32 GB need FAT32) (%d ms)", ms);
        } else if (err == ESP_ERR_TIMEOUT || err == ESP_ERR_INVALID_RESPONSE || err == ESP_ERR_INVALID_CRC
                   || err == ESP_ERR_NOT_FOUND || err == ESP_ERR_NOT_SUPPORTED) {
            ret = ESP_ERR_NOT_FOUND;
            ESP_LOGI(TAG, "no SD card (%s, %d ms)", esp_err_to_name(err), ms);
        } else {
            ret = err;
            ESP_LOGW(TAG, "SD card mount failed: %s (%d ms)", esp_err_to_name(err), ms);
        }
        unlock();
        return ret;
    }
    s_sd_users = 1;
    char d[80];
    tab5_storage_sd_describe(d, sizeof(d));
    ESP_LOGI(TAG, "mounted %s at %s (%d ms)", d, TAB5_STORAGE_SD_PATH, ms);
    unlock();
    return ESP_OK;
}

esp_err_t tab5_storage_sd_unmount(void)
{
    lock();
    if (!s_card || s_sd_users <= 0) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (--s_sd_users > 0) {
        unlock();
        return ESP_OK;
    }
    esp_err_t err = esp_vfs_fat_sdcard_unmount(TAB5_STORAGE_SD_PATH, s_card);
    s_card = NULL;
    if (s_sd_pwr) {
        sd_pwr_ctrl_del_on_chip_ldo(s_sd_pwr);
        s_sd_pwr = NULL;
    }
    ESP_LOGI(TAG, "SD card unmounted: safe to remove (%s)", esp_err_to_name(err));
    unlock();
    return err;
}

bool tab5_storage_sd_mounted(void)
{
    return s_card != NULL;
}

int tab5_storage_sd_users(void)
{
    return s_sd_users;
}

void tab5_storage_sd_describe(char *buf, size_t len)
{
    lock();
    if (!s_card) {
        buf[0] = 0;
        unlock();
        return;
    }
    char size[16];
    tab5_storage_format_size((uint64_t)s_card->csd.capacity * s_card->csd.sector_size, size, sizeof(size));
    const char *type = s_card->is_mmc ? "MMC" : (s_card->ocr & (1 << 30)) ? "SDHC/SDXC" : "SDSC";
    snprintf(buf, len, "SD '%s' %s %s %d MHz", s_card->cid.name, size, type,
             (int)(s_card->real_freq_khz / 1000));
    unlock();
}

bool tab5_storage_sd_card_cid(char *name, size_t len)
{
    lock();
    bool ok = s_card != NULL;
    if (ok) {
        snprintf(name, len, "%s", s_card->cid.name);
    }
    unlock();
    return ok;
}

/* ---- internal flash ----------------------------------------------------------------- */

esp_err_t tab5_storage_internal_mount(void)
{
    lock();
    if (s_int_mounted) {
        unlock();
        return ESP_OK;
    }
    int64_t t0 = esp_timer_get_time();
    esp_vfs_fat_mount_config_t mcfg = {
        .format_if_mount_failed = true,   /* blank on a fresh board: format once */
        .max_files = 8,
        .allocation_unit_size = 4096,
    };
    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(TAB5_STORAGE_INTERNAL_PATH, "storage", &mcfg, &s_wl);
    if (err == ESP_OK) {
        s_int_mounted = true;
        uint64_t total = 0, fr = 0;
        esp_vfs_fat_info(TAB5_STORAGE_INTERNAL_PATH, &total, &fr);
        ESP_LOGI(TAG, "internal storage at %s: %u KB free of %u KB (%d ms)", TAB5_STORAGE_INTERNAL_PATH,
                 (unsigned)(fr / 1024), (unsigned)(total / 1024), (int)((esp_timer_get_time() - t0) / 1000));
    } else {
        ESP_LOGE(TAG, "internal storage mount failed: %s (is there a 'storage' fat partition?)",
                 esp_err_to_name(err));
    }
    unlock();
    return err;
}

bool tab5_storage_internal_mounted(void)
{
    return s_int_mounted;
}

const char *tab5_storage_best_path(void)
{
    if (s_card) {
        return TAB5_STORAGE_SD_PATH;
    }
    if (tab5_storage_internal_mount() == ESP_OK) {
        return TAB5_STORAGE_INTERNAL_PATH;
    }
    return NULL;
}

/* ---- helpers -------------------------------------------------------------------- */

esp_err_t tab5_storage_space(const char *path, uint64_t *total_bytes, uint64_t *free_bytes)
{
    const char *base = NULL;
    if (strncmp(path, TAB5_STORAGE_SD_PATH, strlen(TAB5_STORAGE_SD_PATH)) == 0) {
        base = TAB5_STORAGE_SD_PATH;
    } else if (strncmp(path, TAB5_STORAGE_INTERNAL_PATH, strlen(TAB5_STORAGE_INTERNAL_PATH)) == 0) {
        base = TAB5_STORAGE_INTERNAL_PATH;
    } else {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t t = 0, f = 0;
    lock();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if ((base[1] == 's' && base[2] == 'd') ? s_card != NULL : s_int_mounted) {
        err = esp_vfs_fat_info(base, &t, &f);
    }
    unlock();
    if (total_bytes) {
        *total_bytes = t;
    }
    if (free_bytes) {
        *free_bytes = f;
    }
    return err;
}

esp_err_t tab5_storage_mkdirs(const char *path, bool path_is_file)
{
    char tmp[256];
    size_t n = strlen(path);
    if (n >= sizeof(tmp)) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(tmp, path, n + 1);
    if (path_is_file) {
        char *slash = strrchr(tmp, '/');
        if (!slash || slash == tmp) {
            return ESP_OK;
        }
        *slash = 0;
    }
    /* skip the mount point itself ("/sdcard", "/storage") */
    char *p = strchr(tmp + 1, '/');
    while (p) {
        *p = 0;
        if (mkdir(tmp, 0775) != 0 && errno != EEXIST) {
            struct stat st;
            if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
                return ESP_FAIL;
            }
        }
        *p = '/';
        p = strchr(p + 1, '/');
    }
    if (mkdir(tmp, 0775) != 0 && errno != EEXIST) {
        struct stat st;
        if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

void tab5_storage_format_size(uint64_t b, char *buf, size_t len)
{
    if (b < 1024) {
        snprintf(buf, len, "%u B", (unsigned)b);
    } else if (b < 1024 * 1024) {
        snprintf(buf, len, "%.1f KB", b / 1024.0);
    } else if (b < 1024ULL * 1024 * 1024) {
        snprintf(buf, len, "%.1f MB", b / (1024.0 * 1024));
    } else {
        snprintf(buf, len, "%.1f GB", b / (1024.0 * 1024 * 1024));
    }
}

/* ---- start-up ------------------------------------------------------------------ */

static void on_start(void)
{
    tab5_storage_internal_mount();
}

__attribute__((constructor)) static void tab5_storage_register(void)
{
    s_mutex = xSemaphoreCreateRecursiveMutexStatic(&s_mutex_buf);
    tab5_storage_remote_register();
    tab5_app_on_start(on_start);
}
