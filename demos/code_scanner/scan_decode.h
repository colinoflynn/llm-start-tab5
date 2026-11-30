/*
 * scan_decode: find and read QR codes and shop barcodes in a greyscale image.
 * A thin C wrapper around zxing-cpp (C++), so the rest of the demo stays in C.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCAN_TEXT_MAX 512

typedef struct {
    char format[16];            /* "QRCode", "EAN-13", "UPC-A", "Code128", ... */
    char text[SCAN_TEXT_MAX];   /* what the code says (cut to fit) */
    bool is_1d;                 /* a line barcode (EAN, UPC, Code128...) */
    int x[4], y[4];             /* corners in the input image's pixels */
} scan_result_t;

/* What to look for in one call. */
enum {
    SCAN_QR       = 1 << 0,     /* QR codes in the image */
    SCAN_QR_HALF  = 1 << 1,     /* QR codes at half resolution (4x faster, misses tiny codes) */
    SCAN_1D       = 1 << 2,     /* barcodes with vertical bars (read along the rows) */
    SCAN_1D_ROT   = 1 << 3,     /* barcodes with horizontal bars (image turned 90 degrees) */
    SCAN_HARDER   = 1 << 4,     /* try much harder (rotated, small): ~1 s, not for a live loop */
};

/* grey: w x h bytes, one per pixel (0 black .. 255 white), rows `stride` bytes apart.
 * Fills up to `max` results, returns how many (0 = nothing found). Never throws. */
int scan_decode(const uint8_t *grey, int w, int h, int stride, int what, scan_result_t *out, int max);

#ifdef __cplusplus
}
#endif
