/*
 * "fs" remote command: list, copy and delete files on the Tab5 from the PC
 * over the USB cable (tools/files.py is the friendly front end).
 *
 *   fs                     mounts, sizes, free space
 *   fs ls PATH             one line per entry: "d|f <TAB> size <TAB> mtime <TAB> name"
 *   fs get PATH            "size N", the bytes as @t5:bin chunks (CRC each), "crc32 X"
 *   fs put PATH SIZE       device answers "ready CHUNK"; the PC then sends the file
 *                          raw, CHUNK bytes at a time, waiting for "ack TOTAL" after
 *                          each one; the device answers "ok SIZE CRC32" at the end.
 *                          Written to PATH.part first, renamed when complete.
 *   fs rm PATH             delete a file or an empty folder
 *   fs mkdir PATH          create a folder (and its parents)
 *   fs sd mount|unmount    keep the card mounted for the PC between commands
 *
 * Paths under /sdcard mount the card for the duration of one command if nobody
 * has it mounted (and unmount it again afterwards).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "driver/usb_serial_jtag.h"
#include "tab5.h"
#include "tab5_storage.h"
#include "storage_internal.h"

static const char *TAG = "tab5_fs";

#define CHUNK 4096                         /* downloads (fs get) */
#define IN_CHUNK TAB5_REMOTE_UPLOAD_CHUNK  /* uploads: below the USB receive buffer, acked */
#define PUT_TIMEOUT_MS 5000

static bool s_remote_holds_sd;   /* "fs sd mount" was sent */

static bool send_raw(const void *data, size_t len)
{
    return usb_serial_jtag_write_bytes(data, len, pdMS_TO_TICKS(2000)) == (int)len;
}

/* One @t5:bin frame (header + data in one write, like tab5_core's screenshot). */
static bool send_bin(uint8_t *frame, const uint8_t *data, size_t n)
{
    uint32_t crc = esp_rom_crc32_le(0, data, n);
    int h = snprintf((char *)frame, 64, "@t5:bin %u %08lx\n", (unsigned)n, (unsigned long)crc);
    memmove(frame + h, data, n);
    return send_raw(frame, h + n);
}

static bool is_sd_path(const char *p)
{
    size_t n = strlen(TAB5_STORAGE_SD_PATH);
    return strncmp(p, TAB5_STORAGE_SD_PATH, n) == 0 && (p[n] == 0 || p[n] == '/');
}

static bool is_internal_path(const char *p)
{
    size_t n = strlen(TAB5_STORAGE_INTERNAL_PATH);
    return strncmp(p, TAB5_STORAGE_INTERNAL_PATH, n) == 0 && (p[n] == 0 || p[n] == '/');
}

/* Make sure the file system for `path` is mounted. *temp_sd = true means the
 * caller must call tab5_storage_sd_unmount() when done. */
static bool prepare(const char *path, bool *temp_sd)
{
    *temp_sd = false;
    if (is_sd_path(path)) {
        esp_err_t err = tab5_storage_sd_mount();
        if (err != ESP_OK) {
            tab5_remote_reply("error no SD card usable (%s)", err == ESP_ERR_NOT_FOUND ? "no card"
                              : err == ESP_ERR_NOT_SUPPORTED ? "not FAT formatted" : esp_err_to_name(err));
            return false;
        }
        *temp_sd = true;
        return true;
    }
    if (is_internal_path(path)) {
        if (tab5_storage_internal_mount() != ESP_OK) {
            tab5_remote_reply("error internal storage not available");
            return false;
        }
        return true;
    }
    tab5_remote_reply("error path must start with %s or %s", TAB5_STORAGE_SD_PATH, TAB5_STORAGE_INTERNAL_PATH);
    return false;
}

static void done(bool temp_sd)
{
    if (temp_sd) {
        tab5_storage_sd_unmount();
    }
}

static void strip_slash(char *p)
{
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') {
        p[--n] = 0;
    }
}

static void fs_status(void)
{
    char sz1[16], sz2[16];
    uint64_t t, f;
    if (tab5_storage_internal_mount() == ESP_OK && tab5_storage_space(TAB5_STORAGE_INTERNAL_PATH, &t, &f) == ESP_OK) {
        tab5_storage_format_size(t, sz1, sizeof(sz1));
        tab5_storage_format_size(f, sz2, sizeof(sz2));
        tab5_remote_reply("internal %s total %llu free %llu (%s, %s free)", TAB5_STORAGE_INTERNAL_PATH,
                          (unsigned long long)t, (unsigned long long)f, sz1, sz2);
    } else {
        tab5_remote_reply("internal unavailable");
    }
    esp_err_t err = tab5_storage_sd_mount();
    if (err == ESP_OK) {
        char d[80];
        tab5_storage_sd_describe(d, sizeof(d));
        tab5_storage_space(TAB5_STORAGE_SD_PATH, &t, &f);
        tab5_storage_format_size(f, sz2, sizeof(sz2));
        tab5_remote_reply("sd %s total %llu free %llu (%s, %s free) users %d", TAB5_STORAGE_SD_PATH,
                          (unsigned long long)t, (unsigned long long)f, d, sz2, tab5_storage_sd_users() - 1);
        tab5_storage_sd_unmount();
    } else {
        tab5_remote_reply("sd none (%s)", err == ESP_ERR_NOT_FOUND ? "no card"
                          : err == ESP_ERR_NOT_SUPPORTED ? "card not FAT formatted" : esp_err_to_name(err));
    }
    tab5_remote_reply("best %s", tab5_storage_best_path() ? tab5_storage_best_path() : "-");
}

static void fs_ls(char *path)
{
    strip_slash(path);
    if (strcmp(path, "/") == 0) {
        tab5_remote_reply("d\t0\t0\t%s", TAB5_STORAGE_SD_PATH + 1);
        tab5_remote_reply("d\t0\t0\t%s", TAB5_STORAGE_INTERNAL_PATH + 1);
        return;
    }
    bool temp;
    if (!prepare(path, &temp)) {
        return;
    }
    DIR *d = opendir(path);
    if (!d) {
        tab5_remote_reply("error cannot open folder %s (%s)", path, strerror(errno));
        done(temp);
        return;
    }
    char *full = malloc(512);
    struct dirent *e;
    int count = 0;
    while (full && (e = readdir(d)) != NULL) {
        snprintf(full, 512, "%s/%s", path, e->d_name);
        struct stat st = { 0 };
        stat(full, &st);
        bool dir = e->d_type == DT_DIR || S_ISDIR(st.st_mode);
        tab5_remote_reply("%c\t%lu\t%lld\t%s", dir ? 'd' : 'f', dir ? 0UL : (unsigned long)st.st_size,
                          (long long)st.st_mtime, e->d_name);
        count++;
    }
    closedir(d);
    free(full);
    uint64_t t = 0, f = 0;
    tab5_storage_space(path, &t, &f);
    tab5_remote_reply("total %d entries, %llu bytes free of %llu", count, (unsigned long long)f,
                      (unsigned long long)t);
    done(temp);
}

static void fs_get(char *path)
{
    bool temp;
    if (!prepare(path, &temp)) {
        return;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        tab5_remote_reply("error cannot open %s (%s)", path, strerror(errno));
        done(temp);
        return;
    }
    struct stat st;
    fstat(fileno(f), &st);
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    uint8_t *frame = heap_caps_malloc(CHUNK + 64, MALLOC_CAP_SPIRAM);
    if (!buf || !frame) {
        tab5_remote_reply("error out of memory");
        goto out;
    }
    tab5_remote_reply("size %lu", (unsigned long)st.st_size);
    uint32_t crc = 0;
    size_t total = 0, n;
    while ((n = fread(buf, 1, CHUNK, f)) > 0) {
        crc = esp_rom_crc32_le(crc, buf, n);
        if (!send_bin(frame, buf, n)) {
            ESP_LOGW(TAG, "get %s: USB write failed", path);
            break;
        }
        total += n;
    }
    tab5_remote_reply("crc32 %08lx bytes %u", (unsigned long)crc, (unsigned)total);
out:
    fclose(f);
    free(buf);
    free(frame);
    done(temp);
}

static void fs_put(char *path, long size)
{
    if (size < 0) {
        tab5_remote_reply("error usage: fs put PATH SIZE");
        return;
    }
    bool temp;
    if (!prepare(path, &temp)) {
        return;
    }
    char *part = malloc(strlen(path) + 6);
    uint8_t *buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    if (!part || !buf) {
        tab5_remote_reply("error out of memory");
        free(part);
        free(buf);
        done(temp);
        return;
    }
    sprintf(part, "%s.part", path);
    uint64_t fr = 0;
    tab5_storage_space(path, NULL, &fr);
    FILE *f = NULL;
    if ((uint64_t)size + 65536 > fr) {
        tab5_remote_reply("error not enough space (%ld bytes needed, %llu free)", size, (unsigned long long)fr);
        goto out;
    }
    tab5_storage_mkdirs(path, true);
    f = fopen(part, "wb");
    if (!f) {
        tab5_remote_reply("error cannot create %s (%s)", part, strerror(errno));
        goto out;
    }
    tab5_remote_reply("ready %d", IN_CHUNK);
    uint32_t crc = 0;
    long got = 0;
    bool ok = true;
    while (got < size) {
        size_t want = size - got > IN_CHUNK ? IN_CHUNK : (size_t)(size - got);
        size_t have = 0;
        while (have < want) {
            int r = usb_serial_jtag_read_bytes(buf + have, want - have, pdMS_TO_TICKS(PUT_TIMEOUT_MS));
            if (r <= 0) {
                break;
            }
            have += r;
        }
        if (have < want) {
            tab5_remote_reply("error timeout: got %ld of %ld bytes", got + (long)have, size);
            ok = false;
            break;
        }
        if (fwrite(buf, 1, have, f) != have) {
            tab5_remote_reply("error write failed after %ld bytes (%s)", got, strerror(errno));
            ok = false;
            /* swallow the rest so it is not read as commands */
            long rest = size - got - have;
            while (rest > 0) {
                int r = usb_serial_jtag_read_bytes(buf, rest > CHUNK ? CHUNK : rest, pdMS_TO_TICKS(1000));
                if (r <= 0) {
                    break;
                }
                rest -= r;
            }
            break;
        }
        crc = esp_rom_crc32_le(crc, buf, have);
        got += have;
        tab5_remote_reply("ack %ld", got);
    }
    if (ok) {
        fflush(f);
        fsync(fileno(f));
    }
    fclose(f);
    f = NULL;
    if (!ok) {
        unlink(part);
        goto out;
    }
    unlink(path);   /* FAT rename does not replace */
    if (rename(part, path) != 0) {
        tab5_remote_reply("error rename failed (%s)", strerror(errno));
        unlink(part);
        goto out;
    }
    ESP_LOGI(TAG, "received %s (%ld bytes)", path, size);
    tab5_remote_reply("ok %ld %08lx", size, (unsigned long)crc);
out:
    free(part);
    free(buf);
    done(temp);
}

static void fs_rm(char *path)
{
    bool temp;
    if (!prepare(path, &temp)) {
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        tab5_remote_reply("error %s does not exist", path);
    } else if (S_ISDIR(st.st_mode) ? rmdir(path) == 0 : unlink(path) == 0) {
        tab5_remote_reply("deleted %s", path);
    } else {
        tab5_remote_reply("error cannot delete %s (%s)", path, strerror(errno));
    }
    done(temp);
}

static void fs_mkdir(char *path)
{
    bool temp;
    if (!prepare(path, &temp)) {
        return;
    }
    if (tab5_storage_mkdirs(path, false) == ESP_OK) {
        tab5_remote_reply("created %s", path);
    } else {
        tab5_remote_reply("error cannot create %s", path);
    }
    done(temp);
}

static void fs_sd(const char *what)
{
    if (strcmp(what, "mount") == 0) {
        if (!s_remote_holds_sd) {
            esp_err_t err = tab5_storage_sd_mount();
            if (err != ESP_OK) {
                tab5_remote_reply("error %s", err == ESP_ERR_NOT_FOUND ? "no SD card" : esp_err_to_name(err));
                return;
            }
            s_remote_holds_sd = true;
        }
        tab5_remote_reply("sd mounted, users %d", tab5_storage_sd_users());
    } else if (strcmp(what, "unmount") == 0) {
        if (s_remote_holds_sd) {
            tab5_storage_sd_unmount();
            s_remote_holds_sd = false;
        }
        tab5_remote_reply("sd %s", tab5_storage_sd_mounted() ? "still mounted (a demo uses it)" : "unmounted, safe to remove");
    } else {
        tab5_remote_reply("error usage: fs sd mount|unmount");
    }
}

static void cmd_fs(const char *args)
{
    char *line = malloc(512);
    if (!line) {
        tab5_remote_reply("error out of memory");
        return;
    }
    snprintf(line, 512, "%s", args);
    char *argv[4];
    int argc = tab5_remote_split(line, argv, 4);
    const char *sub = argc ? argv[0] : "info";
    if (strcmp(sub, "info") == 0) {
        fs_status();
    } else if (argc >= 2 && strcmp(sub, "ls") == 0) {
        fs_ls(argv[1]);
    } else if (argc >= 2 && strcmp(sub, "get") == 0) {
        fs_get(argv[1]);
    } else if (argc >= 3 && strcmp(sub, "put") == 0) {
        fs_put(argv[1], strtol(argv[2], NULL, 10));
    } else if (argc >= 2 && strcmp(sub, "rm") == 0) {
        fs_rm(argv[1]);
    } else if (argc >= 2 && strcmp(sub, "mkdir") == 0) {
        fs_mkdir(argv[1]);
    } else if (argc >= 2 && strcmp(sub, "sd") == 0) {
        fs_sd(argv[1]);
    } else {
        tab5_remote_reply("error usage: fs [info] | ls PATH | get PATH | put PATH SIZE | rm PATH | mkdir PATH | sd mount|unmount");
    }
    free(line);
}

void tab5_storage_remote_register(void)
{
    tab5_remote_add_command("fs", "info | ls PATH | get PATH | put PATH SIZE | rm PATH | mkdir PATH | sd mount|unmount", cmd_fs);
}
