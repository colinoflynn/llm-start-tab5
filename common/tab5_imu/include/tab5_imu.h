/*
 * Tab5 motion sensor (IMU = accelerometer + gyroscope, Bosch BMI270 chip).
 *
 * Call tab5_imu_start() when your demo opens, tab5_imu_read() as often as you
 * like (it never waits), tab5_imu_stop() when your demo closes. Several demos
 * may start/stop it; the sensor runs while at least one of them wants it.
 *
 * All values use SCREEN axes (the screen held upright in portrait, as the UI
 * is drawn):
 *   +x points to the right edge of the screen
 *   +y points to the bottom edge of the screen (same direction as LVGL's y)
 *   +z points out of the screen, toward your face
 * Lying flat on a table, screen up, you read about (0, 0, +1) g (the sensor
 * feels the table pushing up). Rotation rates use the right-hand rule about
 * the same directions: gz > 0 = turning counter-clockwise as you look at it.
 *
 * Testing without the board in your hand: the remote command `imu` (see
 * `python tools/tab5.py imu help`) can replace the sensor with made-up values:
 *   imu inject AX AY AZ [GX GY GZ]   use these values until `imu real`
 *   imu play tilt|shake|spin|rotate   run a short scripted motion
 *   imu real                          back to the real sensor
 *   imu status                        what is running and the latest sample
 *   imu on / imu off                  start / stop the sensor without a demo
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float ax, ay, az;      /* acceleration in g, in SCREEN axes: +x = right edge of the
                              portrait screen, +y = bottom edge, +z = out of the screen
                              toward the viewer */
    float gx, gy, gz;      /* rotation rate in deg/s, same axes */
    float tilt_x, tilt_y;  /* convenience: -1..+1, how far the tablet is tilted right (+x) /
                              toward the bottom edge (+y); 0,0 = lying flat, screen up */
    int64_t t_us;          /* esp_timer time of the sample */
} tab5_imu_sample_t;

/* Start reading the sensor rate_hz times per second (clamped to 10..400;
 * the first caller's rate wins while others keep it running). Refcounted:
 * every successful start needs one stop. Safe to call from several demos. */
esp_err_t tab5_imu_start(int rate_hz);
void      tab5_imu_stop(void);

/* Copy the latest sample into *out. Never blocks. Returns false if there is
 * no sample yet (not started, or the first reading has not arrived). */
bool      tab5_imu_read(tab5_imu_sample_t *out);

#ifdef __cplusplus
}
#endif
