/*
 * scan_content: what does a scanned code mean? A web address, a Wi-Fi network,
 * a product number, or just text.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    CONTENT_TEXT,       /* anything else */
    CONTENT_URL,        /* http:// or https:// */
    CONTENT_WIFI,       /* "WIFI:T:WPA;S:name;P:password;;" (what phones show to share Wi-Fi) */
    CONTENT_PRODUCT,    /* EAN-13 / EAN-8 / UPC-A / UPC-E: a shop product number */
} content_kind_t;

typedef struct {
    content_kind_t kind;
    char ssid[33];          /* CONTENT_WIFI */
    char password[65];      /* CONTENT_WIFI ("" for an open network) */
    char security[8];       /* CONTENT_WIFI: "WPA", "WEP", "nopass" */
    bool hidden;            /* CONTENT_WIFI */
    char product[16];       /* CONTENT_PRODUCT: digits as GTIN-13 (UPC-A gets a leading 0) */
} content_t;

/* format: as scan_result_t.format; text: what the code says. */
void content_parse(const char *format, const char *text, content_t *out);
const char *content_kind_name(content_kind_t k);
