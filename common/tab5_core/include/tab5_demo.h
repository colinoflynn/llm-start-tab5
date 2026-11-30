/*
 * Demo registration: how a demo tells the tour (and its own standalone build)
 * that it exists. Every demo has exactly one TAB5_DEMO(...) line.
 *
 *   static void my_start(lv_obj_t *screen) { ...build the UI inside `screen`... }
 *   static void my_stop(void)              { ...free what start() made... }
 *
 *   TAB5_DEMO(my_demo,
 *             .title       = "My demo",
 *             .description = "One line shown on the menu tile",
 *             .start       = my_start,
 *             .stop        = my_stop);
 *
 * Lifecycle (the framework guarantees this, a demo must follow it):
 *   start(screen): called with the display lock HELD (from the framework task).
 *       `screen` is an empty full-size container (720 x 1200 below the top bar,
 *       or 720 x 1280 in a standalone build). Create your objects as children of
 *       it. Return quickly (< ~100 ms); do slow work in your own task or timer.
 *   stop(): called with the display lock NOT held, from the framework task, when
 *       the user presses Back. By then the menu is already on screen, so your
 *       objects still exist but are no longer drawn. Stop your tasks (and wait
 *       for them), delete your lv_timers (take the lock for LVGL calls:
 *       tab5_lock(-1) ... tab5_unlock()), unregister callbacks (Wi-Fi etc.),
 *       free your memory (canvas buffers too). After stop() returns, the
 *       framework deletes `screen` and everything in it, so you do not need to
 *       delete your LVGL objects.
 *   start/stop may be called many times in one boot: no "first time only" state
 *   unless it is deliberate (e.g. a driver you keep installed), and reset all
 *   static variables in start().
 */
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tab5_demo {
    const char *name;        /* id, same as the folder name (set by TAB5_DEMO) */
    const char *title;       /* shown big on the menu tile and in the top bar */
    const char *description; /* one line on the menu tile */
    const char *icon;        /* optional: an LV_SYMBOL_... string for the tile */
    int order;               /* optional: lower sorts earlier in the menu (default 0, then by title) */
    const char *group;       /* optional: menu section heading, e.g. "Camera and AI". Demos are
                              * sorted by order, and a heading is drawn each time the group
                              * changes; demos without a group appear under "Your demos". */
    void (*start)(lv_obj_t *screen);
    void (*stop)(void);
    struct tab5_demo *next;  /* internal, leave unset */
} tab5_demo_t;

/* Internal: called by TAB5_DEMO's constructor before app_main runs. */
void tab5_demo_add(tab5_demo_t *demo);

/* Registers a demo. `id` must be the demo's folder name (a C identifier). */
#define TAB5_DEMO(id, ...)                                                    \
    static tab5_demo_t tab5_demo_##id = { .name = #id, __VA_ARGS__ };         \
    __attribute__((constructor)) static void tab5_demo_ctor_##id(void)        \
    {                                                                         \
        tab5_demo_add(&tab5_demo_##id);                                       \
    }

/* All registered demos, sorted (order, then title). Valid after app start. */
tab5_demo_t *tab5_demo_first(void);
int tab5_demo_count(void);
tab5_demo_t *tab5_demo_find(const char *name);

/* The demo currently on screen, or NULL when the menu is shown. */
const tab5_demo_t *tab5_demo_current(void);

/* Ask the framework to open a demo / go back to the menu. Safe from any task
 * (including LVGL event callbacks); the switch happens shortly after. */
void tab5_demo_launch(const char *name);
void tab5_demo_back(void);

#ifdef __cplusplus
}
#endif
