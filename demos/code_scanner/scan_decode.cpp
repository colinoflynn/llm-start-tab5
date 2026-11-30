/* zxing-cpp wrapper, see scan_decode.h. zxing-cpp is Apache-2.0 (third_party/). */
#include <cstdio>
#include <cstring>
#include <exception>
#include <new>
#include "esp_heap_caps.h"
#include "ReadBarcode.h"
#include "scan_decode.h"

/* zxing-cpp's operator new/delete are renamed to these (see CMakeLists.txt): its
 * many small allocations go to PSRAM and leave internal RAM to Wi-Fi. */
extern "C" void *scan_zx_new(size_t n)
{
    void *p = heap_caps_malloc_prefer(n ? n : 1, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!p)
        throw std::bad_alloc();
    return p;
}
extern "C" void *scan_zx_new_array(size_t n) { return scan_zx_new(n); }
extern "C" void scan_zx_delete(void *p) { heap_caps_free(p); }
extern "C" void scan_zx_delete_array(void *p) { heap_caps_free(p); }
extern "C" void scan_zx_delete_sized(void *p, size_t) { heap_caps_free(p); }

static void add(const ZXing::Barcode &b, bool is_1d, int rot, int w, int h, scan_result_t *out, int *n, int max)
{
    if (*n >= max || !b.isValid())
        return;
    std::string text = b.text();
    for (int i = 0; i < *n; i++)            /* same code found by two passes */
        if (!strcmp(out[i].text, text.c_str()))
            return;
    scan_result_t *r = &out[(*n)++];
    memset(r, 0, sizeof(*r));
    snprintf(r->format, sizeof(r->format), "%s", ZXing::ToString(b.format()).c_str());
    snprintf(r->text, sizeof(r->text), "%s", text.c_str());
    r->is_1d = is_1d;
    const auto &p = b.position();
    for (int i = 0; i < 4; i++) {
        int x = p[i].x, y = p[i].y;
        if (rot == 90) {                    /* view (x, y) = image (y, h - 1 - x) */
            int ox = y, oy = h - 1 - x;
            x = ox; y = oy;
        } else if (rot == 2) {              /* half-resolution view */
            x *= 2; y *= 2;
        }
        r->x[i] = x < 0 ? 0 : (x >= w ? w - 1 : x);
        r->y[i] = y < 0 ? 0 : (y >= h ? h - 1 : y);
    }
}

static void read(const ZXing::ImageView &iv, const char *formats, bool harder, bool is_1d, int rot,
                 int w, int h, scan_result_t *out, int *n, int max)
{
    ZXing::ReaderOptions o;
    o.setFormats(ZXing::BarcodeFormatsFromString(formats));
    o.setTryHarder(harder);
    o.setTryRotate(harder);
    o.setTryInvert(false);
    o.setTryDownscale(harder);
    o.setMaxNumberOfSymbols(max);
    for (auto &b : ZXing::ReadBarcodes(iv, o))
        add(b, is_1d, rot, w, h, out, n, max);
}

static const char *FMT_1D = "EAN13,EAN8,UPCA,UPCE,Code128,Code39,Code93,ITF,Codabar";

extern "C" int scan_decode(const uint8_t *grey, int w, int h, int stride, int what, scan_result_t *out, int max)
{
    int n = 0;
    try {
        ZXing::ImageView iv(grey, w, h, ZXing::ImageFormat::Lum, stride);
        if (what & SCAN_HARDER) {
            std::string f = std::string(FMT_1D) + ",QRCode";
            read(iv, f.c_str(), true, false, 0, w, h, out, &n, max);
            for (int i = 0; i < n; i++)
                out[i].is_1d = strcmp(out[i].format, "QRCode") != 0;
            return n;
        }
        if (what & SCAN_1D)
            read(iv, FMT_1D, false, true, 0, w, h, out, &n, max);
        if ((what & SCAN_1D_ROT) && n < max)
            read(iv.rotated(90), FMT_1D, false, true, 90, w, h, out, &n, max);
        if ((what & SCAN_QR) && n < max)
            read(iv, "QRCode", false, false, 0, w, h, out, &n, max);
        else if ((what & SCAN_QR_HALF) && n < max)
            read(iv.subsampled(2), "QRCode", false, false, 2, w, h, out, &n, max);
    } catch (const std::exception &e) {
        printf("scan_decode: zxing error: %s\n", e.what());
    } catch (...) {
        printf("scan_decode: zxing error\n");
    }
    return n;
}
