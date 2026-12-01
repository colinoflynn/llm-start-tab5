/*
 * The app framework: demo registry, the menu ("tour"), and switching between
 * the menu and a demo (start/stop) from one framework task.
 */
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "tab5.h"
#include "tab5_internal.h"

static const char *TAG = "tab5_app";

/* ---- registry --------------------------------------------------------------- */

static tab5_demo_t *s_demos;
static int s_ndemos;

void tab5_demo_add(tab5_demo_t *demo)
{
    demo->next = s_demos;
    s_demos = demo;
    s_ndemos++;
}

static int demo_cmp(const tab5_demo_t *a, const tab5_demo_t *b)
{
    if (a->order != b->order) {
        return a->order < b->order ? -1 : 1;
    }
    return strcasecmp(a->title ? a->title : a->name, b->title ? b->title : b->name);
}

void tab5_demo_sort(void)
{
    /* insertion sort of a short linked list */
    tab5_demo_t *sorted = NULL;
    while (s_demos) {
        tab5_demo_t *d = s_demos;
        s_demos = d->next;
        tab5_demo_t **pp = &sorted;
        while (*pp && demo_cmp(*pp, d) <= 0) {
            pp = &(*pp)->next;
        }
        d->next = *pp;
        *pp = d;
    }
    s_demos = sorted;
}

tab5_demo_t *tab5_demo_first(void)
{
    return s_demos;
}

int tab5_demo_count(void)
{
    return s_ndemos;
}

tab5_demo_t *tab5_demo_find(const char *name)
{
    for (tab5_demo_t *d = s_demos; d; d = d->next) {
        if (strcmp(d->name, name) == 0) {
            return d;
        }
    }
    return NULL;
}

/* ---- heap ------------------------------------------------------------------- */

void tab5_log_heap(const char *label)
{
    ESP_LOGI("tab5_heap", "%s: internal free %u (min %u, largest block %u), dma free %u (largest %u), psram free %u",
             label,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

/* ---- menu and demo screens ---------------------------------------------------- */

/* Menu heading. The tagline is the small grey line under the title; "" = no line. */
#define TAB5_MENU_TITLE   "Tab5 Tour"
#define TAB5_MENU_TAGLINE "See colinoflynn/llm-start-tab5 to get started"

#define COLOR_BG      0x0f1419
#define COLOR_TILE    0x1d2630
#define COLOR_TILE_PR 0x2c3a48
#define COLOR_ACCENT  0x3ea6ff
#define COLOR_MUTED   0x9aa7b4
#define COLOR_FAINT   0x6b7884

typedef enum { REQ_LAUNCH, REQ_BACK } req_type_t;
typedef struct {
    req_type_t type;
    char name[48];
} req_t;

static QueueHandle_t s_queue;
static lv_obj_t *s_menu;            /* menu screen (kept while a demo runs) */
static lv_obj_t *s_demo_scr;        /* current demo screen */
static tab5_demo_t *s_current;
static bool s_single;               /* only one demo linked in: no menu, no back */

const tab5_demo_t *tab5_demo_current(void)
{
    return s_current;
}

void tab5_demo_launch(const char *name)
{
    req_t r = { .type = REQ_LAUNCH };
    strlcpy(r.name, name, sizeof(r.name));
    xQueueSend(s_queue, &r, pdMS_TO_TICKS(100));
}

void tab5_demo_back(void)
{
    req_t r = { .type = REQ_BACK };
    xQueueSend(s_queue, &r, pdMS_TO_TICKS(100));
}

static void tile_clicked(lv_event_t *e)
{
    tab5_demo_t *d = lv_event_get_user_data(e);
    tab5_demo_launch(d->name);
}

static void back_clicked(lv_event_t *e)
{
    tab5_demo_back();
}

static void build_menu(void)
{
    s_menu = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_menu, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_pad_all(s_menu, 0, 0);
    lv_obj_remove_flag(s_menu, LV_OBJ_FLAG_SCROLLABLE);

    bool tagline = TAB5_MENU_TAGLINE[0] != 0;
    lv_obj_t *title = lv_label_create(s_menu);
    lv_label_set_text(title, TAB5_MENU_TITLE);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_set_pos(title, 24, tagline ? 18 : 28);

    if (tagline) {                         /* fits above the tiles: they start at y 140 either way */
        lv_obj_t *tag = lv_label_create(s_menu);
        lv_label_set_text(tag, TAB5_MENU_TAGLINE);
        lv_obj_set_style_text_font(tag, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(tag, lv_color_hex(COLOR_FAINT), 0);
        lv_obj_set_pos(tag, 26, 76);
    }
    tab5_battery_menu_attach(s_menu);      /* top right, hidden without a battery */

    lv_obj_t *sub = lv_label_create(s_menu);
    lv_label_set_text_fmt(sub, "%d demos. Tap one to open it, Back returns here.", s_ndemos);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(COLOR_MUTED), 0);
    lv_obj_set_pos(sub, 26, tagline ? 102 : 92);

    lv_obj_t *list = lv_obj_create(s_menu);
    lv_obj_set_size(list, TAB5_SCREEN_W, TAB5_SCREEN_H - 140);
    lv_obj_set_pos(list, 0, 140);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_radius(list, 0, 0);
    lv_obj_set_style_pad_hor(list, 16, 0);
    lv_obj_set_style_pad_ver(list, 8, 0);
    lv_obj_set_style_pad_row(list, 16, 0);
    lv_obj_set_style_pad_column(list, 8, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    const char *last_group = "";
    for (tab5_demo_t *d = s_demos; d; d = d->next) {
        const char *group = d->group ? d->group : "Your demos";
        if (strcmp(group, last_group) != 0) {
            last_group = group;
            lv_obj_t *h = lv_label_create(list);
            lv_label_set_text(h, group);
            lv_obj_set_width(h, lv_pct(100));
            lv_obj_set_style_text_font(h, &lv_font_montserrat_24, 0);
            lv_obj_set_style_text_color(h, lv_color_hex(COLOR_ACCENT), 0);
            lv_obj_set_style_pad_top(h, d == s_demos ? 0 : 12, 0);
            lv_obj_add_flag(h, LV_OBJ_FLAG_FLEX_IN_NEW_TRACK);
        }
        lv_obj_t *tile = lv_obj_create(list);
        lv_obj_set_size(tile, 340, 230);
        lv_obj_set_style_bg_color(tile, lv_color_hex(COLOR_TILE), 0);
        lv_obj_set_style_bg_color(tile, lv_color_hex(COLOR_TILE_PR), LV_STATE_PRESSED);
        lv_obj_set_style_border_width(tile, 0, 0);
        lv_obj_set_style_radius(tile, 18, 0);
        lv_obj_set_style_pad_all(tile, 20, 0);
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tile, tile_clicked, LV_EVENT_CLICKED, d);

        lv_obj_t *icon = lv_label_create(tile);
        lv_label_set_text(icon, d->icon ? d->icon : LV_SYMBOL_PLAY);
        lv_obj_set_style_text_font(icon, &lv_font_montserrat_32, 0);
        lv_obj_set_style_text_color(icon, lv_color_hex(COLOR_ACCENT), 0);

        lv_obj_t *t = lv_label_create(tile);
        lv_label_set_text(t, d->title ? d->title : d->name);
        lv_obj_set_width(t, lv_pct(100));
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(t, &lv_font_montserrat_28, 0);
        lv_obj_set_style_text_color(t, lv_color_white(), 0);
        lv_obj_set_pos(t, 0, 52);

        lv_obj_t *desc = lv_label_create(tile);
        lv_label_set_text(desc, d->description ? d->description : "");
        lv_obj_set_width(desc, lv_pct(100));
        lv_obj_set_height(desc, 84);
        lv_label_set_long_mode(desc, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(desc, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(desc, lv_color_hex(COLOR_MUTED), 0);
        lv_obj_set_pos(desc, 0, 96);
    }
}

/* Called with the lock held. Creates the demo screen and starts the demo. */
static void open_demo(tab5_demo_t *d)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr, lv_color_hex(COLOR_BG), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *content = lv_obj_create(scr);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(content, 0, 0);
    lv_obj_set_style_radius(content, 0, 0);
    lv_obj_set_style_pad_all(content, 0, 0);
    lv_obj_set_style_text_color(content, lv_color_white(), 0);

    if (s_single) {
        lv_obj_set_size(content, TAB5_SCREEN_W, TAB5_SCREEN_H);
        lv_obj_set_pos(content, 0, 0);
    } else {
        lv_obj_t *bar = lv_obj_create(scr);
        lv_obj_set_size(bar, TAB5_SCREEN_W, TAB5_TOPBAR_H);
        lv_obj_set_pos(bar, 0, 0);
        lv_obj_set_style_bg_color(bar, lv_color_hex(COLOR_TILE), 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_style_radius(bar, 0, 0);
        lv_obj_set_style_pad_all(bar, 0, 0);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *back = lv_button_create(bar);
        lv_obj_set_size(back, 170, 64);
        lv_obj_align(back, LV_ALIGN_LEFT_MID, 8, 0);
        lv_obj_set_ext_click_area(back, 8);
        lv_obj_add_event_cb(back, back_clicked, LV_EVENT_CLICKED, NULL);
        lv_obj_t *bl = lv_label_create(back);
        lv_label_set_text(bl, LV_SYMBOL_LEFT "  Back");
        lv_obj_set_style_text_font(bl, &lv_font_montserrat_28, 0);
        lv_obj_center(bl);

        lv_obj_t *title = lv_label_create(bar);
        lv_label_set_text(title, d->title ? d->title : d->name);
        lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
        lv_obj_set_style_text_color(title, lv_color_white(), 0);
        lv_obj_set_width(title, TAB5_SCREEN_W - 380);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(title, LV_ALIGN_CENTER, 0, 0);

        lv_obj_set_size(content, TAB5_SCREEN_W, TAB5_SCREEN_H - TAB5_TOPBAR_H);
        lv_obj_set_pos(content, 0, TAB5_TOPBAR_H);
    }

    s_demo_scr = scr;
    s_current = d;
    lv_screen_load(scr);
    d->start(content);
}

static void do_back(void)
{
    if (!s_current || s_single) {
        return;
    }
    tab5_demo_t *d = s_current;
    ESP_LOGI(TAG, "stopping demo '%s'", d->name);
    /* 1. show the menu, so LVGL stops drawing the demo screen;
     * 2. demo stop() (lock NOT held): it may free buffers its objects use;
     * 3. delete the demo screen and all its objects. */
    tab5_lock(-1);
    lv_screen_load(s_menu);
    tab5_unlock();
    if (d->stop) {
        d->stop();
    }
    tab5_lock(-1);
    lv_obj_delete(s_demo_scr);
    s_demo_scr = NULL;
    s_current = NULL;
    tab5_unlock();
    vTaskDelay(pdMS_TO_TICKS(50));       /* let LVGL redraw the menu */
    char label[80];
    snprintf(label, sizeof(label), "after stop %s", d->name);
    tab5_log_heap(label);
}

static void do_launch(const char *name)
{
    tab5_demo_t *d = tab5_demo_find(name);
    if (!d) {
        ESP_LOGW(TAG, "no demo called '%s'", name);
        return;
    }
    if (s_current == d) {
        return;
    }
    if (s_current) {
        do_back();
    }
    char label[80];
    snprintf(label, sizeof(label), "before start %s", d->name);
    tab5_log_heap(label);
    ESP_LOGI(TAG, "starting demo '%s'", d->name);
    tab5_lock(-1);
    open_demo(d);
    tab5_unlock();
}

#define MAX_HOOKS 32
static void (*s_hooks[MAX_HOOKS])(void);
static int s_nhooks;

void tab5_app_on_start(void (*fn)(void))
{
    if (s_nhooks < MAX_HOOKS) {
        s_hooks[s_nhooks++] = fn;
    } else {
        /* runs in a constructor, before logging is fully up: still printed at boot */
        ESP_EARLY_LOGW(TAG, "start-up hook table full (%d): hook %p not added; raise MAX_HOOKS in app.c",
                       MAX_HOOKS, fn);
    }
}

static void hooks_task(void *arg)
{
    for (int i = 0; i < s_nhooks; i++) {
        s_hooks[i]();
    }
    int max_cmds;
    int ncmds = tab5_remote_command_count(&max_cmds);
    ESP_LOGI(TAG, "start-up hooks done: %d of %d hook slots, %d of %d remote commands", s_nhooks, MAX_HOOKS,
             ncmds, max_cmds);
    vTaskDelete(NULL);
}

static void app_task(void *arg)
{
    req_t r;
    for (;;) {
        if (xQueueReceive(s_queue, &r, portMAX_DELAY)) {
            if (r.type == REQ_LAUNCH) {
                do_launch(r.name);
            } else {
                do_back();
            }
        }
    }
}

void tab5_app_run(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    tab5_demo_sort();
    s_single = (s_ndemos == 1);
    s_queue = xQueueCreate(8, sizeof(req_t));

    ESP_ERROR_CHECK(tab5_board_start());
    tab5_rtc_init();                     /* reads UTC: before the time zone is set */
    tab5_tz_init();
    tab5_remote_start();
    tab5_battery_start();

    tab5_lock(-1);
    if (s_single) {
        open_demo(s_demos);
    } else {
        build_menu();
        lv_screen_load(s_menu);
    }
    tab5_unlock();
    vTaskDelay(pdMS_TO_TICKS(30));       /* first frame before the backlight comes on */
    tab5_backlight_set(CONFIG_TAB5_BACKLIGHT_DEFAULT);

    xTaskCreatePinnedToCore(app_task, "tab5_app", 6144, NULL, 3, NULL, tskNO_AFFINITY);
    if (s_nhooks) {
        xTaskCreatePinnedToCore(hooks_task, "tab5_hooks", 6144, NULL, 2, NULL, 0);
    }
    ESP_LOGI(TAG, "ready: %d demo(s)%s", s_ndemos, s_single ? " (standalone)" : "");
    for (tab5_demo_t *d = s_demos; d; d = d->next) {
        ESP_LOGI(TAG, "  demo '%s': %s", d->name, d->title ? d->title : "");
    }
    tab5_log_heap("boot");
}
