/*
 * "cam" remote command (tools/camera.py talks to it over the USB cable):
 *   cam status                     running, size, fps, brightness, injected?
 *   cam inject SIZE [upright|raw]  then the PC sends SIZE bytes of JPEG (in acked chunks)
 *   cam real                       back to the real sensor
 *   cam grab [upright|raw] [Q]     current frame as JPEG (starts the camera briefly if off)
 *   cam orient [ROT MX MY [save]]  show / set preview orientation; "cam orient reset"
 *   cam start [MODE] | cam stop    hold the camera on from the PC (for tests)
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "driver/usb_serial_jtag.h"
#include "tab5.h"
#include "tab5_camera.h"
#include "cam_internal.h"

esp_err_t cam_orientation_save(void);
esp_err_t cam_orientation_forget(void);

#define CHUNK 4096
/* Upload chunk: must stay below the USB serial driver's receive buffer (see
 * tab5.h): its interrupt DROPS bytes when that buffer is full, which happens
 * as soon as this (low priority) task is held up by busier tasks. */
#define IN_CHUNK TAB5_REMOTE_UPLOAD_CHUNK
#define MAX_INJECT (4 * 1024 * 1024)

static int s_remote_users;   /* cam start/stop from the PC */

static bool send_bin(const uint8_t *data, size_t len)
{
    uint8_t *buf = heap_caps_malloc(CHUNK + 64, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return false;
    }
    bool ok = true;
    while (len && ok) {
        size_t n = len > CHUNK ? CHUNK : len;
        uint32_t crc = esp_rom_crc32_le(0, data, n);
        int h = snprintf((char *)buf, 64, "@t5:bin %u %08lx\n", (unsigned)n, (unsigned long)crc);
        memcpy(buf + h, data, n);
        ok = usb_serial_jtag_write_bytes(buf, h + n, pdMS_TO_TICKS(2000)) == (int)(h + n);
        data += n;
        len -= n;
    }
    free(buf);
    return ok;
}

static void do_status(void)
{
    tab5_camera_status_t st;
    tab5_camera_get_status(&st);
    int rot;
    bool mx, my;
    tab5_camera_get_orientation(&rot, &mx, &my);
    tab5_remote_reply("running %d", st.running);
    tab5_remote_reply("users %d", st.users);
    tab5_remote_reply("size %d %d", st.width, st.height);
    tab5_remote_reply("fps %.1f", st.fps);
    tab5_remote_reply("preview_fps %.1f", st.preview_fps);
    tab5_remote_reply("mean_luma %d", st.mean_luma);
    tab5_remote_reply("settled %d", st.settled);
    tab5_remote_reply("injected %d", st.injected);
    tab5_remote_reply("frames %lu", (unsigned long)st.frames);
    tab5_remote_reply("starts %lu failed %lu", (unsigned long)st.starts, (unsigned long)st.start_fails);
    tab5_remote_reply("last_error %s %s", st.last_error_step ? st.last_error_step : "-",
                      st.last_error_step ? esp_err_to_name(st.last_error) : "-");
    tab5_remote_reply("orientation %d %d %d", rot, mx, my);
}

static void do_inject(long size, bool upright)
{
    if (size <= 0 || size > MAX_INJECT) {
        tab5_remote_reply("error size must be 1..%d bytes", MAX_INJECT);
        return;
    }
    uint8_t *buf = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (!buf) {
        tab5_remote_reply("error out of memory");
        return;
    }
    tab5_remote_reply("ready %d", IN_CHUNK);
    long got = 0;
    while (got < size) {
        size_t want = size - got > IN_CHUNK ? IN_CHUNK : (size_t)(size - got);
        size_t have = 0;
        while (have < want) {
            int r = usb_serial_jtag_read_bytes(buf + got + have, want - have, pdMS_TO_TICKS(5000));
            if (r <= 0) {
                break;
            }
            have += r;
        }
        if (have < want) {
            tab5_remote_reply("error timeout: got %ld of %ld bytes", got + (long)have, size);
            free(buf);
            return;
        }
        got += have;
        tab5_remote_reply("ack %ld", got);
    }
    uint32_t crc = esp_rom_crc32_le(0, buf, size);
    esp_err_t e = tab5_camera_inject_jpeg(buf, size, upright);
    free(buf);
    if (e != ESP_OK) {
        tab5_remote_reply("error could not use the picture: %s (baseline JPEG needed)", esp_err_to_name(e));
        return;
    }
    tab5_remote_reply("ok %ld %08lx", size, (unsigned long)crc);
}

static void do_grab(bool upright, int q)
{
    bool temp = false;
    if (!tab5_camera_running()) {
        if (tab5_camera_start(NULL) != ESP_OK) {
            tab5_remote_reply("error camera did not start");
            return;
        }
        temp = true;
    }
    tab5_cam_frame_t f = { 0 };
    esp_err_t e = ESP_OK;
    /* if we just switched it on, wait for auto exposure */
    int64_t t_end = esp_timer_get_time() + 3000000;
    do {
        if (f.pixels) {
            tab5_camera_release_frame(&f);
        }
        e = tab5_camera_get_frame(&f, f.seq, 1000);
    } while (e == ESP_OK && !tab5_camera_settled() && esp_timer_get_time() < t_end);
    if (e != ESP_OK) {
        tab5_remote_reply("error no frame: %s", esp_err_to_name(e));
        goto out;
    }
    uint8_t *j = NULL;
    size_t n = 0;
    int64_t t0 = esp_timer_get_time();
    e = tab5_camera_jpeg_encode(&f, q, upright, &j, &n);
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    int w = f.width, h = f.height, rot = 0;
    if (upright) {
        tab5_camera_get_orientation(&rot, NULL, NULL);
        if (rot == 90 || rot == 270) {
            w = f.height;
            h = f.width;
        }
    }
    bool inj = f.injected;
    tab5_camera_release_frame(&f);
    if (e != ESP_OK) {
        tab5_remote_reply("error JPEG encode failed: %s", esp_err_to_name(e));
        goto out;
    }
    tab5_remote_reply("jpeg %d %d %u %08lx encode_ms %d injected %d", w, h, (unsigned)n,
                      (unsigned long)esp_rom_crc32_le(0, j, n), ms, inj);
    send_bin(j, n);
    free(j);
out:
    if (f.pixels) {
        tab5_camera_release_frame(&f);
    }
    if (temp) {
        tab5_camera_stop();
    }
}

static void cmd_cam(const char *args)
{
    char *line = strdup(args ? args : "");
    char *argv[6];
    int argc = line ? tab5_remote_split(line, argv, 6) : 0;
    const char *sub = argc ? argv[0] : "status";
    if (strcmp(sub, "status") == 0) {
        do_status();
    } else if (strcmp(sub, "inject") == 0 && argc >= 2) {
        do_inject(strtol(argv[1], NULL, 10), !(argc >= 3 && strcmp(argv[2], "raw") == 0));
    } else if (strcmp(sub, "real") == 0) {
        tab5_camera_inject_clear();
        tab5_remote_reply("real camera");
    } else if (strcmp(sub, "grab") == 0) {
        bool upright = true;
        int q = 80;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "raw") == 0) {
                upright = false;
            } else if (strcmp(argv[i], "upright") == 0) {
                upright = true;
            } else {
                q = atoi(argv[i]);
            }
        }
        do_grab(upright, q);
    } else if (strcmp(sub, "orient") == 0) {
        if (argc >= 2 && strcmp(argv[1], "reset") == 0) {
            cam_orientation_forget();
        } else if (argc >= 4) {
            tab5_camera_set_orientation(atoi(argv[1]), atoi(argv[2]) != 0, atoi(argv[3]) != 0);
            if (argc >= 5 && strcmp(argv[4], "save") == 0) {
                tab5_remote_reply(cam_orientation_save() == ESP_OK ? "saved" : "error save failed");
            }
        }
        int rot;
        bool mx, my;
        tab5_camera_get_orientation(&rot, &mx, &my);
        tab5_remote_reply("orientation %d %d %d", rot, mx, my);
    } else if (strcmp(sub, "start") == 0) {
        tab5_camera_config_t c = TAB5_CAMERA_CONFIG_DEFAULT();
        if (argc >= 2) {
            c.mode = (tab5_cam_mode_t)atoi(argv[1]);
        }
        esp_err_t e = tab5_camera_start(&c);
        if (e == ESP_OK) {
            s_remote_users++;
        }
        tab5_remote_reply(e == ESP_OK ? "started" : "error start failed: %s", esp_err_to_name(e));
    } else if (strcmp(sub, "stop") == 0) {
        if (s_remote_users > 0) {
            s_remote_users--;
            tab5_camera_stop();
            tab5_remote_reply("stopped");
        } else {
            tab5_remote_reply("error the PC holds no camera user (cam start first)");
        }
    } else {
        tab5_remote_reply("error usage: cam status | inject SIZE [upright|raw] | real | grab [upright|raw] [Q] | "
                          "orient [ROT MX MY [save]] | orient reset | start [MODE] | stop");
    }
    free(line);
}

__attribute__((constructor)) static void cam_remote_ctor(void)
{
    tab5_remote_add_command("cam", "status | inject SIZE [raw] | real | grab [raw] [Q] | orient ... | start | stop", cmd_cam);
}
