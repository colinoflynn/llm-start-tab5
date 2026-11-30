/*
 * scan_lookup: look a product barcode up in Open Food Facts
 * (https://world.openfoodfacts.org, a free, open food-product database).
 * Blocking (network): call from a task, never from an LVGL callback.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    bool found;             /* the database knows this product */
    char name[96];
    char brand[64];
    char quantity[32];
    char nutriscore[4];     /* "a".."e" or "" */
    uint16_t *image;        /* small front picture, RGB565 (PSRAM) or NULL */
    int image_w, image_h;
    char error[64];         /* why it failed (no Wi-Fi, timeout...) */
} product_t;

/* gtin: 8 or 13 digits. Returns ESP_OK when the server answered (found or not). */
esp_err_t lookup_product(const char *gtin, product_t *p);
void product_free(product_t *p);
