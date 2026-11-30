/*
 * Tab5 storage: one answer to "where do I save a file?".
 *
 * Two places, both used with plain C file calls (fopen, fprintf, fread,
 * opendir, stat, unlink, ...):
 *
 *   /storage   internal flash (3.9 MB, the "storage" partition). Always there.
 *              Formatted automatically the first time it is used. Wear-levelled,
 *              so writing a small file now and then is fine. Survives reboots and
 *              re-flashing the firmware (but not `idf.py erase-flash`).
 *   /sdcard    the microSD card, if one is inserted and FAT32-formatted.
 *              Big files (photos, recordings) belong here.
 *
 * Typical use in a demo (from your own task, NOT from an LVGL callback: mounting
 * a card can take up to a second):
 *
 *   bool have_sd = tab5_storage_sd_mount() == ESP_OK;   // in start/task
 *   const char *dir = tab5_storage_best_path();          // "/sdcard" or "/storage"
 *   char path[96];
 *   snprintf(path, sizeof(path), "%s/my_demo/log.txt", dir);
 *   tab5_storage_mkdirs(path, true);                     // creates /…/my_demo
 *   FILE *f = fopen(path, "a"); fprintf(f, "hello\n"); fclose(f);
 *   ...
 *   if (have_sd) tab5_storage_sd_unmount();              // in stop(), files closed
 *
 * The SD card is reference-counted: every successful tab5_storage_sd_mount()
 * needs one tab5_storage_sd_unmount(); the card is really unmounted (safe to
 * pull out) only when the last user lets go. All functions are thread-safe.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TAB5_STORAGE_SD_PATH       "/sdcard"
#define TAB5_STORAGE_INTERNAL_PATH "/storage"

/* Mount the microSD card (or add one more user if it is already mounted).
 * Returns ESP_OK, or:
 *   ESP_ERR_NOT_FOUND      no card in the slot (the Tab5 has no card-detect
 *                          switch, so "no card" means "the card did not answer")
 *   ESP_ERR_NOT_SUPPORTED  a card is there but has no FAT file system the Tab5
 *                          can read (unformatted, or exFAT: cards over 32 GB come
 *                          exFAT-formatted; reformat them as FAT32 on a PC)
 *   other                  hardware / driver error (see the log)
 * Never formats the card by itself. Blocks for up to ~1 s. */
esp_err_t tab5_storage_sd_mount(void);

/* Drop one user. At zero, the card is unmounted and powered down. */
esp_err_t tab5_storage_sd_unmount(void);

/* Is the card mounted right now (by anyone)? How many users hold it? */
bool tab5_storage_sd_mounted(void);
int tab5_storage_sd_users(void);

/* Card description for display, e.g. "SD 'SD16G' 15.9 GB SDHC 40 MHz".
 * Empty string if not mounted. */
void tab5_storage_sd_describe(char *buf, size_t len);

/* Mount the internal flash area at /storage (formats it on first use; that
 * takes a few seconds once). Stays mounted until reboot; calling it again is
 * cheap. The framework calls it in the background right after boot, so it is
 * normally ready before any demo opens. */
esp_err_t tab5_storage_internal_mount(void);
bool tab5_storage_internal_mounted(void);

/* Where to put files: "/sdcard" if the card is mounted, else "/storage"
 * (mounted on demand), else NULL if neither works. Does not mount the card:
 * call tab5_storage_sd_mount() first if you want the card when there is one. */
const char *tab5_storage_best_path(void);

/* Size and free space of the file system that contains `path`
 * (e.g. "/sdcard" or "/storage/foo.txt"). Either pointer may be NULL. */
esp_err_t tab5_storage_space(const char *path, uint64_t *total_bytes, uint64_t *free_bytes);

/* Create every missing folder in `path`. If `path_is_file` is true the last
 * part is a file name and is not created. E.g.
 * tab5_storage_mkdirs("/sdcard/camera/2026/a.jpg", true). */
esp_err_t tab5_storage_mkdirs(const char *path, bool path_is_file);

/* Format a size for people: "512 B", "12.3 KB", "4.1 MB", "15.9 GB". */
void tab5_storage_format_size(uint64_t bytes, char *buf, size_t len);

#ifdef __cplusplus
}
#endif
