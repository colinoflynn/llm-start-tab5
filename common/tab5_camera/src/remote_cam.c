/*
 * "cam" remote command (tools/camera.py talks to it over the USB cable):
 *   cam status                     running, size, fps, brightness, injected?
 *   cam inject SIZE [upright|raw]  then the PC sends SIZE bytes of JPEG (in acked chunks)
 *   cam real                       back to the real sensor
 *   cam grab [upright|raw] [Q]     current frame as JPEG (starts the camera briefly if off)
 *   cam orient [ROT MX MY [save]]  show / set preview orientation; "cam orient reset"
 *   cam start [MODE] | cam stop    hold the camera on from the PC (for tests)
 *   cam stats [reset]              colour check: mean R G B of the frame centre, the
 *                                  white-balance gains and colour matrix asked for and
 *                                  applied, refused matrix updates (see ccm_fit.c)
 *   cam ccm [off | fit [PCT]]      colour matrix fitting off (driver default) / on
 *   cam awb [own | ipa]            white balance: ours (awb.c, default on P4 < v3) or the IPA's
 *   cam matrix [own | ipa]         colour matrix: ours (moderate, fixed) or the IPA's per colour temperature
 *   cam wb                         one line: our gains, source, white patches, centre R G B (fast polling)
 *   cam light R G B [PCT] | off    whole screen one colour at PCT backlight (a light
 *                                  source for colour tests on a dark bench)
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
#include "linux/videodev2.h"
#include "lvgl.h"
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


/* Mean R G B (0..255) of a rectangle of an RGB565 frame, every 4th pixel. */
static void mean_rgb(const tab5_cam_frame_t *f, int x0, int y0, int x1, int y1, float out[3])
{
    uint64_t r = 0, g = 0, b = 0, n = 0;
    for (int y = y0; y < y1; y += 4) {
        const uint16_t *row = f->pixels + (size_t)y * f->stride;
        for (int x = x0; x < x1; x += 4) {
            uint16_t p = row[x];
            r += p >> 11;
            g += (p >> 5) & 0x3f;
            b += p & 0x1f;
            n++;
        }
    }
    if (!n) {
        out[0] = out[1] = out[2] = 0;
        return;
    }
    out[0] = r * 255.0f / 31 / n;
    out[1] = g * 255.0f / 63 / n;
    out[2] = b * 255.0f / 31 / n;
}

static void reply_matrix(const char *name, const float m[3][3], const char *tail)
{
    tab5_remote_reply("%s %.3f %.3f %.3f  %.3f %.3f %.3f  %.3f %.3f %.3f%s", name,
                      m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2], m[2][0], m[2][1], m[2][2], tail);
}

static void do_stats(bool reset)
{
    tab5_camera_status_t st;
    tab5_camera_get_status(&st);
    tab5_remote_reply("running %d settled %d injected %d mean_luma %d fps %.1f", st.running, st.settled,
                      st.injected, st.mean_luma, st.fps);
    if (st.running) {
        tab5_cam_frame_t f = { 0 };
        if (tab5_camera_get_frame(&f, 0, 1000) == ESP_OK) {
            float c[3], a[3];
            mean_rgb(&f, f.width / 3, f.height / 3, f.width * 2 / 3, f.height * 2 / 3, c);
            mean_rgb(&f, 0, 0, f.width, f.height, a);
            bool inj = f.injected;
            tab5_camera_release_frame(&f);
            tab5_remote_reply("centre_rgb %.1f %.1f %.1f rg %.3f bg %.3f%s", c[0], c[1], c[2],
                              c[1] > 0.5f ? c[0] / c[1] : 0, c[1] > 0.5f ? c[2] / c[1] : 0,
                              inj ? " (TEST PICTURE)" : "");
            tab5_remote_reply("frame_rgb %.1f %.1f %.1f rg %.3f bg %.3f", a[0], a[1], a[2],
                              a[1] > 0.5f ? a[0] / a[1] : 0, a[1] > 0.5f ? a[2] / a[1] : 0);
        } else {
            tab5_remote_reply("centre_rgb - (no frame)");
        }
        tab5_remote_reply("sensor gain_index %d", cam_sensor_ctrl(V4L2_CID_GAIN));
    }
    cam_ipa_seen_t ip;
    cam_ipa_get_seen(&ip);
    tab5_remote_reply("ipa runs %lu gain_updates %lu exposure_us %lu sensor_gain %.2f", (unsigned long)ip.runs,
                      (unsigned long)ip.gain_updates, (unsigned long)ip.exposure_us, ip.sensor_gain);
    tab5_remote_reply("awb_stats white_patches %lu raw_rg %.3f raw_bg %.3f raw_g %.1f ipa_gains %.3f %.3f sent %.3f %.3f",
                      (unsigned long)ip.awb_counted, ip.awb_rg, ip.awb_bg, ip.awb_g, ip.ipa_red_gain,
                      ip.ipa_blue_gain, ip.red_gain, ip.blue_gain);
    cam_awb_state_t aw;
    cam_awb_get(&aw);
    tab5_remote_reply("own_awb %d own_matrix %d source %s conf %.2f gains %.3f %.3f target %.3f %.3f "
                      "matrix_sat %.2f sends %lu %lu",
                      aw.own_awb, aw.own_ccm, aw.source, aw.conf, aw.red_gain, aw.blue_gain, aw.target_red,
                      aw.target_blue, aw.sat, (unsigned long)aw.sends, (unsigned long)aw.ccm_sends);
    float rg = 0, bg = 0, ccm[3][3] = { 0 };
    bool wb_on = false, ccm_on = false;
    if (cam_isp_wb_ccm(&rg, &bg, &wb_on, ccm, &ccm_on) == ESP_OK) {
        tab5_remote_reply("awb_gains on %d red %.3f blue %.3f", wb_on, rg, bg);
        reply_matrix("stored_ccm", ccm, ccm_on ? "" : " (off)");
    } else {
        tab5_remote_reply("awb_gains - (ISP device not available)");
    }
    cam_ccm_stats_t cs;
    cam_ccm_get_stats(&cs);
    tab5_remote_reply("ccm fit %d min_scale %d limit %.0f calls %lu over %lu fitted %lu rejected %lu worst %.2f last_err %s",
                      cs.fit_on, cs.min_scale_pct, cs.limit, (unsigned long)cs.calls, (unsigned long)cs.over,
                      (unsigned long)cs.fitted, (unsigned long)cs.rejected, cs.worst_max, esp_err_to_name(cs.last_err));
    char tail[48];
    snprintf(tail, sizeof(tail), " max %.2f", cs.requested_max);
    reply_matrix("ccm_requested", cs.requested, tail);
    snprintf(tail, sizeof(tail), " saturation %.2f brightness %.2f", cs.alpha, cs.scale);
    reply_matrix("ccm_applied", cs.applied, tail);
    if (reset) {
        cam_ccm_reset_counts();
        tab5_remote_reply("counts reset");
    }
}

/* One line for fast polling (convergence / stability measurements). */
static void do_wb_line(void)
{
    cam_awb_state_t a;
    cam_awb_get(&a);
    cam_ipa_seen_t ip;
    cam_ipa_get_seen(&ip);
    float c[3] = { 0 };
    tab5_cam_frame_t f = { 0 };
    if (tab5_camera_running() && tab5_camera_get_frame(&f, 0, 500) == ESP_OK) {
        mean_rgb(&f, f.width / 3, f.height / 3, f.width * 2 / 3, f.height * 2 / 3, c);
        tab5_camera_release_frame(&f);
    }
    int64_t t = a.stream_t0_us ? (esp_timer_get_time() - a.stream_t0_us) / 1000 : -1;
    tab5_remote_reply("wb t_ms %lld src %s gains %.3f %.3f ipa %.3f %.3f patches %lu raw %.3f %.3f "
                      "sgain %.1f sat %.2f centre %.1f %.1f %.1f rg %.3f bg %.3f settled_ms %lld",
                      (long long)t, a.source, a.red_gain, a.blue_gain, ip.ipa_red_gain, ip.ipa_blue_gain,
                      (unsigned long)ip.awb_counted, ip.awb_rg, ip.awb_bg, ip.sensor_gain, a.sat,
                      c[0], c[1], c[2], c[1] > 0.5f ? c[0] / c[1] : 0, c[1] > 0.5f ? c[2] / c[1] : 0,
                      (long long)(a.settled_us && a.stream_t0_us ? (a.settled_us - a.stream_t0_us) / 1000 : -1));
}

static lv_obj_t *s_light;
static int s_light_prev_bl = -1;

static void do_light(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "off") == 0) {
        if (tab5_lock(2000)) {
            if (s_light) {
                lv_obj_delete(s_light);
                s_light = NULL;
            }
            tab5_unlock();
        }
        if (s_light_prev_bl >= 0) {
            tab5_backlight_set(s_light_prev_bl);
            s_light_prev_bl = -1;
        }
        tab5_remote_reply("light off");
        return;
    }
    if (argc < 4) {
        tab5_remote_reply("error usage: cam light R G B [BACKLIGHT_PCT] | off");
        return;
    }
    int r = atoi(argv[1]), g = atoi(argv[2]), b = atoi(argv[3]);
    int pct = argc >= 5 ? atoi(argv[4]) : 100;
    if (!tab5_lock(2000)) {
        tab5_remote_reply("error display busy");
        return;
    }
    if (!s_light) {
        s_light = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(s_light);
        lv_obj_set_size(s_light, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_opa(s_light, LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_light, LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_set_style_bg_color(s_light, lv_color_make(r, g, b), 0);
    tab5_unlock();
    if (s_light_prev_bl < 0) {
        s_light_prev_bl = tab5_backlight_get();
    }
    tab5_backlight_set(pct);
    tab5_remote_reply("light %d %d %d backlight %d", r, g, b, pct);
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
    } else if (strcmp(sub, "stats") == 0) {
        do_stats(argc >= 2 && strcmp(argv[1], "reset") == 0);
    } else if (strcmp(sub, "ccm") == 0) {
        if (argc >= 2) {
            bool on = strcmp(argv[1], "off") != 0;
            cam_ccm_stats_t cs;
            cam_ccm_get_stats(&cs);
            cam_ccm_set(on, argc >= 3 ? atoi(argv[2]) : cs.min_scale_pct);
        }
        cam_ccm_stats_t cs;
        cam_ccm_get_stats(&cs);
        tab5_remote_reply("ccm fit %d min_scale %d", cs.fit_on, cs.min_scale_pct);
    } else if (strcmp(sub, "awb") == 0 || strcmp(sub, "matrix") == 0) {
        if (argc >= 2) {
            int own = strcmp(argv[1], "ipa") != 0;   /* own | patch | ipa */
            if (strcmp(sub, "awb") == 0) {
                cam_awb_set_mode(own, -1);
            } else {
                cam_awb_set_mode(-1, own);
            }
        }
        cam_awb_state_t a;
        cam_awb_get(&a);
        tab5_remote_reply("awb %s matrix %s", a.own_awb ? "own" : "ipa", a.own_ccm ? "own" : "ipa");
    } else if (strcmp(sub, "wb") == 0) {
        do_wb_line();
    } else if (strcmp(sub, "light") == 0) {
        do_light(argc, argv);
    } else {
        tab5_remote_reply("error usage: cam status | inject SIZE [upright|raw] | real | grab [upright|raw] [Q] | "
                          "orient [ROT MX MY [save]] | orient reset | start [MODE] | stop | stats [reset] | "
                          "ccm [off|fit [PCT]] | awb [own|ipa] | matrix [own|ipa] | wb | light R G B [PCT]|off");
    }
    free(line);
}

__attribute__((constructor)) static void cam_remote_ctor(void)
{
    tab5_remote_add_command("cam", "status | inject SIZE [raw] | real | grab [raw] [Q] | orient ... | start | stop | stats | ccm | awb | matrix | wb | light",
                            cmd_cam);
}
