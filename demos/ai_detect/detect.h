/*
 * detect: run one of Espressif's small object-detection networks (esp-dl) on a
 * camera picture. A C wrapper so the demo itself stays in C.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DETECT_PERSON,      /* pedestrian_detect: whole people, standing/walking */
    DETECT_FACE,        /* human_face_detect, ESPDet-Pico 224 model */
    DETECT_CAT,         /* cat_detect */
    DETECT_MODEL_COUNT
} detect_model_t;

typedef struct {
    int x1, y1, x2, y2;     /* box in input-image pixels */
    float score;            /* 0..1, how sure the network is */
} detect_box_t;

const char *detect_model_name(detect_model_t m);    /* "person", "face", "cat" */
/* Is this model compiled into the firmware? (see sdkconfig.defaults) */
bool detect_model_available(detect_model_t m);

/* Run model m on an RGB565 image (camera layout, w x h). The model loads on its
 * first use (~0.3 s, ~0.8 MB PSRAM). Fills up to max boxes, returns the count, or
 * -1 on error. Only one task may call this at a time. */
int detect_run(detect_model_t m, const uint16_t *rgb565, int w, int h, detect_box_t *out, int max);

/* Free every loaded model (call from stop()). */
void detect_unload_all(void);

#ifdef __cplusplus
}
#endif
