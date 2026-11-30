# tab5_storage: where files go

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

One helper so every demo saves files the same way. Header: `include/tab5_storage.h`.
Add `tab5_storage` to `REQUIRES` in your demo's `CMakeLists.txt`.

Two places, used with ordinary C file calls (`fopen`, `fprintf`, `fread`, `opendir`,
`stat`, `unlink`, `rename`, `mkdir`):

| Path | What | Size | Always there? |
| --- | --- | --- | --- |
| `/storage` | internal flash (partition `storage` in `partitions.csv`) | 3.8 MB usable | yes |
| `/sdcard` | the microSD card | the card | only with a FAT32 card inserted |

- `/storage` is formatted automatically the first time (blank boards), mounted in the
  background right after boot, and stays mounted. It is wear-levelled, so writing small
  files now and then (settings, logs, a few photos) is fine. Flashing new firmware keeps
  it; `idf.py erase-flash` wipes it.
- `/sdcard` is mounted on request and reference-counted: several demos can use the card
  at the same time, and it is unmounted (safe to pull out) when the last one lets go.
  The card is never formatted by this code.

## API

```c
#include "tab5_storage.h"

esp_err_t   tab5_storage_sd_mount(void);     // +1 user. ESP_OK, ESP_ERR_NOT_FOUND (no card),
                                             // ESP_ERR_NOT_SUPPORTED (not FAT: exFAT/unformatted)
esp_err_t   tab5_storage_sd_unmount(void);   // -1 user; at 0 the card is unmounted
bool        tab5_storage_sd_mounted(void);
int         tab5_storage_sd_users(void);
void        tab5_storage_sd_describe(char *buf, size_t len);   // "SD 'SD16G' 14.8 GB SDHC/SDXC 40 MHz"

esp_err_t   tab5_storage_internal_mount(void);   // cheap if already mounted
bool        tab5_storage_internal_mounted(void);

const char *tab5_storage_best_path(void);   // "/sdcard" if mounted, else "/storage", else NULL
esp_err_t   tab5_storage_space(const char *path, uint64_t *total, uint64_t *free_bytes);
esp_err_t   tab5_storage_mkdirs(const char *path, bool path_is_file);
void        tab5_storage_format_size(uint64_t bytes, char *buf, size_t len);   // "4.1 MB"
```

Typical demo (camera snapshots, voice recordings, settings):

```c
static bool s_have_sd;

static void my_task(void *arg)               // not in an LVGL callback: mounting can take ~1 s
{
    s_have_sd = tab5_storage_sd_mount() == ESP_OK;
    const char *base = tab5_storage_best_path();      // "/sdcard" or "/storage"
    char path[128];
    snprintf(path, sizeof(path), "%s/camera/IMG_%04d.jpg", base, n);
    tab5_storage_mkdirs(path, true);                  // creates <base>/camera
    FILE *f = fopen(path, "wb");
    fwrite(jpeg, 1, len, f);
    fclose(f);                                        // data is safe after fclose()
}

static void my_stop(void)
{
    /* ...stop the task, close every file first... */
    if (s_have_sd) tab5_storage_sd_unmount();
}
```

Suggested folders, so demos do not trip over each other: `<base>/<demo_name>/...`
(e.g. `/sdcard/camera/`, `/sdcard/voice/`, `/storage/status_board/config.json`).

## Things to know

- **Mount from a task, not from an LVGL event handler.** Without a card the attempt
  takes a moment (the Tab5 has no card-detect switch; "no card" means "the card did not
  answer"). Measured on the bench: see the `no SD card (... ms)` log line.
- **Cards over 32 GB come formatted as exFAT**, which ESP-IDF cannot read. Reformat
  them as FAT32 on a PC (on Windows use a tool such as "FAT32 Format"; macOS Disk
  Utility "MS-DOS (FAT)"). `tab5_storage_sd_mount()` then returns ESP_ERR_NOT_SUPPORTED.
- **Write to `/storage` only from a task whose stack is in internal RAM** (a normal
  `xTaskCreate...`, not `...WithCaps(MALLOC_CAP_SPIRAM)`): while the internal flash is
  written, the PSRAM cache is off, and a task with its stack in PSRAM crashes there.
- **Long file names need `CONFIG_FATFS_LFN_HEAP=y` in every firmware that writes**: a
  build without it creates 8.3 names (`CAMERA`, `IMG_00~1.JPG`), seen on the bench.
- At most 8 files open at once per card / per internal area.
- `/storage` holds 3.8 MB: fine for settings, logs and a few photos, not for video.
- Close files before `tab5_storage_sd_unmount()`. Pulling the card out while a file
  is open for writing can lose that file (and in rare cases damage the card's
  file system); unmount first, or at least `fclose()`.
- The SD card and the Wi-Fi chip share the chip's SD controller (two slots). That is
  supported by ESP-IDF; both work at the same time.

## From the PC: `tools/files.py`

The `fs` remote command (part of this helper) copies files over the USB cable, so the
card can stay in the Tab5:

```
python tools/files.py info                       # storage present, free space
python tools/files.py ls /sdcard
python tools/files.py get /sdcard/camera/IMG_0001.jpg
python tools/files.py put settings.json /storage/status_board/settings.json
python tools/files.py put song.wav /sdcard/      # keeps the file name
python tools/files.py rm /storage/old.txt
python tools/files.py mkdir /sdcard/sounds
```

Speed on the bench (internal flash): about 800 KB/s from the Tab5, about 65 KB/s to
the Tab5 (writing flash is the slow part). Uploads go to `NAME.part` first and are
renamed when complete, so a broken transfer never leaves half a file under the real name.

Raw protocol (for other tools): `fs info`, `fs ls PATH`, `fs get PATH`,
`fs put PATH SIZE`, `fs rm PATH`, `fs mkdir PATH`, `fs sd mount|unmount`; see the comment
at the top of `src/remote_fs.c`.
