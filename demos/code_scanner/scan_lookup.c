/* See scan_lookup.h.
 *
 * Being polite to a free service (https://openfoodfacts.github.io/openfoodfacts-server/api/):
 *  - one request per product (the demo remembers answers), at most one every 2 s;
 *  - ask only for the fields we show (`fields=`), not the whole record;
 *  - send a User-Agent that names the app (generic: no personal details).
 */
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/jpeg_decode.h"
#include "tab5_net.h"
#include "scan_lookup.h"

static const char *TAG = "code_scanner";
#define USER_AGENT "User-Agent: Tab5StarterCodeScanner/1.0 (ESP32-P4 demo)"
#define MIN_GAP_US (2 * 1000 * 1000)
#define MAX_IMAGE_BYTES (120 * 1024)

static int64_t s_last_request;

static void be_polite(void)
{
    int64_t wait = s_last_request + MIN_GAP_US - esp_timer_get_time();
    if (s_last_request && wait > 0)
        vTaskDelay(pdMS_TO_TICKS(wait / 1000 + 1));
    s_last_request = esp_timer_get_time();
}

/* Decode a (baseline) JPEG with the P4's hardware decoder into tight RGB565. */
static uint16_t *jpeg_to_rgb565(const uint8_t *jpg, size_t len, int *w, int *h)
{
    jpeg_decode_picture_info_t info;
    if (jpeg_decoder_get_info(jpg, len, &info) != ESP_OK || info.width == 0 || info.width > 800 || info.height > 800)
        return NULL;
    int pad = (info.sample_method == JPEG_DOWN_SAMPLING_YUV444 || info.sample_method == JPEG_DOWN_SAMPLING_GRAY) ? 8 : 16;
    int pw = (info.width + pad - 1) / pad * pad, ph = (info.height + pad - 1) / pad * pad;
    jpeg_decoder_handle_t dec = NULL;
    jpeg_decode_engine_cfg_t ec = {.timeout_ms = 500};
    if (jpeg_new_decoder_engine(&ec, &dec) != ESP_OK)
        return NULL;
    jpeg_decode_memory_alloc_cfg_t ic = {.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER};
    jpeg_decode_memory_alloc_cfg_t oc = {.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
    size_t icap = 0, ocap = 0;
    uint8_t *in = jpeg_alloc_decoder_mem(len, &ic, &icap);
    uint8_t *out = jpeg_alloc_decoder_mem((size_t)pw * ph * 2, &oc, &ocap);
    uint16_t *res = NULL;
    if (in && out) {
        memcpy(in, jpg, len);
        jpeg_decode_cfg_t dc = {
            .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
            .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,   /* = the screen's RGB565 byte order */
            .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
        };
        uint32_t n = 0;
        if (jpeg_decoder_process(dec, &dc, in, len, out, ocap, &n) == ESP_OK) {
            res = heap_caps_malloc((size_t)info.width * info.height * 2, MALLOC_CAP_SPIRAM);
            if (res) {
                esp_cache_msync(out, ocap, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
                for (uint32_t y = 0; y < info.height; y++)
                    memcpy(res + y * info.width, out + (size_t)y * pw * 2, info.width * 2);
                *w = info.width;
                *h = info.height;
            }
        } else {
            ESP_LOGW(TAG, "product picture: not a baseline JPEG the hardware can decode");
        }
    }
    free(in);
    free(out);
    jpeg_del_decoder_engine(dec);
    return res;
}

esp_err_t lookup_product(const char *gtin, product_t *p)
{
    memset(p, 0, sizeof(*p));
    char url[200];
    snprintf(url, sizeof(url), "https://world.openfoodfacts.org/api/v2/product/%s.json"
             "?fields=product_name,brands,quantity,nutriscore_grade,image_front_small_url", gtin);
    be_polite();
    tab5_net_request_t req = {.url = url, .headers = USER_AGENT, .timeout_ms = 15000, .max_reply = 8 * 1024};
    tab5_net_reply_t r;
    int st = tab5_net_request(&req, &r);
    if (st < 0) {
        snprintf(p->error, sizeof(p->error), "%s", r.error);
        tab5_net_reply_free(&r);
        return ESP_FAIL;
    }
    cJSON *j = r.body ? cJSON_Parse(r.body) : NULL;
    tab5_net_reply_free(&r);
    if (!j) {
        snprintf(p->error, sizeof(p->error), "server answered %d", st);
        return st == 404 ? ESP_OK : ESP_FAIL;      /* 404 + JSON = unknown product */
    }
    char img_url[256] = "";
    p->found = tab5_json_number(j, "status", 0) == 1;
    tab5_json_text(j, "product.product_name", p->name, sizeof(p->name));
    tab5_json_text(j, "product.brands", p->brand, sizeof(p->brand));
    tab5_json_text(j, "product.quantity", p->quantity, sizeof(p->quantity));
    tab5_json_text(j, "product.nutriscore_grade", p->nutriscore, sizeof(p->nutriscore));
    tab5_json_text(j, "product.image_front_small_url", img_url, sizeof(img_url));
    cJSON_Delete(j);
    if (strlen(p->nutriscore) > 1)            /* "unknown", "not-applicable" */
        p->nutriscore[0] = 0;

    if (p->found && img_url[0]) {             /* small picture (~200 px, a few KB) */
        be_polite();
        tab5_net_request_t ir = {.url = img_url, .headers = USER_AGENT, .timeout_ms = 15000,
                                 .max_reply = MAX_IMAGE_BYTES};
        tab5_net_reply_t rr;
        if (tab5_net_request(&ir, &rr) == 200 && !rr.truncated && rr.len > 0)
            p->image = jpeg_to_rgb565((const uint8_t *)rr.body, rr.len, &p->image_w, &p->image_h);
        tab5_net_reply_free(&rr);
    }
    return ESP_OK;
}

void product_free(product_t *p)
{
    free(p->image);
    p->image = NULL;
}
