/* Internal to tab5_core: not for demos. */
#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include "lvgl.h"

esp_err_t tab5_board_start(void);
void *tab5_board_framebuffer(void);           /* the panel's RGB565 frame buffer (720x1280) */
void tab5_touch_inject(int x1, int y1, int x2, int y2, int move_ms, int hold_ms);
bool tab5_touch_inject_busy(void);
void tab5_remote_start(void);
void tab5_rtc_init(void);                     /* sets the system clock from the RTC if valid */
void tab5_demo_sort(void);
void tab5_tz_init(void);
int tab5_remote_command_count(int *max);     /* registered commands; *max = table size */
void tab5_battery_start(void);                /* battery task, warnings, `battery` command */
void tab5_battery_menu_attach(lv_obj_t *menu);   /* battery indicator in the menu header */
