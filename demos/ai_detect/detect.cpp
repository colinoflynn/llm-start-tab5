/* esp-dl wrapper, see detect.h. */
#include <cstdio>
#include <exception>
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "dl_image_define.hpp"
#include "pedestrian_detect.hpp"
#include "human_face_detect.hpp"
#include "cat_detect.hpp"
#include "detect.h"

static dl::detect::DetectWrapper *s_model[DETECT_MODEL_COUNT];

extern "C" bool detect_model_available(detect_model_t m)
{
    /* a model is only in the firmware if its CONFIG_FLASH_... option is on (sdkconfig.defaults) */
    switch (m) {
#if CONFIG_FLASH_PEDESTRIAN_DETECT_PICO_S8_V1
    case DETECT_PERSON: return true;
#endif
#if CONFIG_FLASH_ESPDET_PICO_224_224_FACE
    case DETECT_FACE: return true;
#endif
#if CONFIG_FLASH_ESPDET_PICO_224_224_CAT
    case DETECT_CAT: return true;
#endif
    default: return false;
    }
}

extern "C" const char *detect_model_name(detect_model_t m)
{
    static const char *names[] = {"person", "face", "cat"};
    return (unsigned)m < DETECT_MODEL_COUNT ? names[m] : "?";
}

static dl::detect::DetectWrapper *model(detect_model_t m)
{
    if (!s_model[m]) {
        switch (m) {
        case DETECT_PERSON: s_model[m] = new PedestrianDetect(); break;
        /* NOT the default model: the default (MSR+MNP) found nothing on the Tab5 */
        case DETECT_FACE:   s_model[m] = new HumanFaceDetect(HumanFaceDetect::ESPDET_PICO_224_224_FACE); break;
        case DETECT_CAT:    s_model[m] = new CatDetect(); break;
        default: break;
        }
    }
    return s_model[m];
}

extern "C" int detect_run(detect_model_t m, const uint16_t *rgb565, int w, int h, detect_box_t *out, int max)
{
    if ((unsigned)m >= DETECT_MODEL_COUNT || !detect_model_available(m))
        return -1;
    try {
        dl::image::img_t img = {.data = (void *)rgb565, .width = (uint16_t)w, .height = (uint16_t)h,
                                .pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565LE};
        bool first = !s_model[m];
        size_t in0 = heap_caps_get_free_size(MALLOC_CAP_INTERNAL), ps0 = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        auto &res = model(m)->run(img);    /* the first run loads the model */
        if (first)
            ESP_LOGI("ai_detect", "model %s loaded: uses %d KB internal RAM, %d KB PSRAM", detect_model_name(m),
                     (int)(in0 - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024,
                     (int)(ps0 - heap_caps_get_free_size(MALLOC_CAP_SPIRAM)) / 1024);
        int n = 0;
        for (auto &r : res) {
            if (n >= max)
                break;
            out[n].x1 = r.box[0]; out[n].y1 = r.box[1];
            out[n].x2 = r.box[2]; out[n].y2 = r.box[3];
            out[n].score = r.score;
            n++;
        }
        return n;
    } catch (const std::exception &e) {
        printf("detect: %s\n", e.what());
    } catch (...) {
        printf("detect: error\n");
    }
    return -1;
}

extern "C" void detect_unload_all(void)
{
    for (auto &p : s_model) {
        delete p;
        p = nullptr;
    }
}
