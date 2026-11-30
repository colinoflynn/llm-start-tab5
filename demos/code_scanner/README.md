# Code Scanner

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

Point the Tab5's camera at a **QR code** or a **shop barcode** and it reads it,
beeps, outlines it in green, and does something useful with it:

| what the code holds | what you see |
|---|---|
| a web address (`https://...`) | the address in large letters |
| a Wi-Fi network (the QR code phones show under "share Wi-Fi") | network name + **Join this network** button; the Tab5 connects and remembers it |
| a product barcode (EAN-13, EAN-8, UPC-A, UPC-E) | name, brand, size and picture from [Open Food Facts](https://world.openfoodfacts.org) (needs Wi-Fi) |
| anything else (text, Code 128 / Code 39 labels...) | the text |

Below the card is a **history** of the last 20 reads; tap one to see its card again.
Reading the same code again within 3 s does not count twice.

## Try

1. `python demos/code_scanner/samples/make_samples.py` is already done for you: the
   PNGs in [`samples/`](samples/) are test codes (a link, a Wi-Fi network, text, a
   product barcode, UPC-A, Code 128). Open one on a phone or laptop screen and hold
   it in the frame, 15-30 cm from the camera.
2. Any product from the kitchen: the barcode on the back. Food products are most
   likely to be found online.
3. Your own Wi-Fi: on most phones, Settings > Wi-Fi > (your network) > Share shows
   a QR code. Scan it and press **Join this network**.

Hold barcodes **level** (bars upright or lying flat, both work), fill most of the
frame, and keep still for a moment. Glare on glossy packaging is the usual problem.

## How it works

- `tab5_camera` delivers camera frames (1280x720) and shows the live preview; the
  scanning frame and the green outline are drawn into the preview picture.
- A task cuts the part of the frame inside the scanning frame out at **full
  resolution** and converts it to grey (`tab5_camera_grey_crop`). Full resolution
  matters for barcodes: scaling the picture down blurs the thin bars until they
  cannot be read (measured: barcodes fail at half size, QR codes do not).
- [zxing-cpp](https://github.com/zxing-cpp/zxing-cpp) (`scan_decode.cpp`) looks for
  barcodes along the rows and along the columns (so bars may point either way) and
  for QR codes at half resolution (4x fewer pixels to search), with every third scan
  at full resolution so small QR codes are found too.
- `scan_content.c` decides what a code means (web address, `WIFI:` QR, product
  number); `scan_lookup.c` asks Open Food Facts and decodes the product picture with
  the P4's hardware JPEG decoder.

### Being polite to Open Food Facts
It is a free, volunteer-run database. The demo asks once per product (answers are
remembered while the demo is open), at most one request every 2 s, only for the
fields it shows, and identifies itself with a generic `User-Agent`
(`Tab5StarterCodeScanner/1.0`). If you build something that scans a lot, read their
[API rules](https://openfoodfacts.github.io/openfoodfacts-server/api/) and put your
own app name and contact into `USER_AGENT` in `scan_lookup.c`.

## Speed

Measured on the bench Tab5 (camera 1280x720, live preview running, Wi-Fi on):

| step | time |
|---|---|
| cut the scanning frame out (400x600 camera pixels) and make it grey | 23-46 ms |
| look for barcodes along rows + columns, and QR (half / every 3rd scan full resolution) | 70-110 ms, up to ~190 ms with a code in view |
| **scans per second** | **7-9** (4-5 while a code is being decoded and the result shown) |
| preview | 13-22 frames/s (capped at 15 in this demo) |

zxing-cpp alone on whole 1280x720 test pictures (no preview running): EAN-13 along the rows
9 ms, along the columns 69 ms (reading down columns is slower: memory access), QR at
640x360 ~50-80 ms. Barcodes fail when the picture is scaled down; QR codes do not.

## Hardware used

Camera (SC202CS via `common/tab5_camera`), speaker for the beep (`common/tab5_audio`),
Wi-Fi for product lookups and joining networks (`common/tab5_wifi`, `common/tab5_net`).

## Testing without touching the board

```
python tools/tab5.py launch code_scanner
python demos/code_scanner/samples/make_samples.py --camera /tmp/codes   # camera-sized test pictures
python tools/camera.py inject /tmp/codes/qr_url.jpg     # the camera now "sees" this picture
python tools/tab5.py scan history                       # what was read
python tools/camera.py inject /tmp/codes/ean13_product.jpg
python tools/tab5.py scan history                       # ... with the product name once looked up
python tools/screenshot.py -o scanner.png
python tools/camera.py real                             # back to the real camera
```

Other remote commands (`python tools/tab5.py scan ...`):

| command | what it does |
|---|---|
| `scan status` | scans per second, time for grey conversion and decoding |
| `scan history` | the history list as text |
| `scan result FORMAT TEXT` | act as if the camera had read TEXT, e.g. `scan result QRCode "WIFI:T:WPA;S:MyNet;P:secret;;"` or `scan result EAN-13 3017620422003` |
| `scan show N` | show history entry N on the card |
| `scan clear` | forget the last code, so reading it again counts |

A "[TEST PICTURE]" note shows in the preview while a test picture replaces the camera.

## Build notes

- zxing-cpp 3.2.0 (Apache-2.0, licence text in `third_party/`) is downloaded by
  `CMakeLists.txt` on the first build (checked against a fixed SHA-256) and patched
  in the build folder: no copy of it lives in this repo. Offline:
  `idf.py ... -DZXING_CPP_TARBALL=/path/zxing-cpp-3.2.0.tar.gz`.
- It needs C++ exceptions (`CONFIG_COMPILER_CXX_EXCEPTIONS=y`, in the repo's `sdkconfig.defaults`).
- Memory: zxing-cpp makes many small, short-lived allocations, which would normally go
  to the scarce internal RAM that Wi-Fi needs. `CMakeLists.txt` therefore links a copy of
  the library whose `operator new/delete` are renamed to functions in `scan_decode.cpp`
  that use PSRAM. The scan and network tasks also keep their stacks in PSRAM, and
  HTTPS buffers go to PSRAM (`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`).
- Flash cost: about 0.45 MB for zxing-cpp plus ~0.35 MB of the C++ library
  (shared with other C++ demos).
- [quirc](https://github.com/dlbeer/quirc) (ISC licence, 17 KB) is a smaller
  QR-only alternative if you ever drop barcodes; it was slower than zxing-cpp here
  and needs a 64 KB stack.

## Ideas to ask your Claude for next

- "Make an inventory counter: every scan of a Code 128 label adds one to a count per label, saved on the SD card as CSV."
- "Library check-out: scan a member card QR, then book barcodes, and POST the list to my server."
- "Scan to trigger a webhook: when a QR code says `hook:lights-on`, send an HTTP POST to my Home Assistant."
- "Show a QR code on the screen too, so the Tab5 can hand a link to a phone."
- "Keep the product history across reboots and show the total calories scanned today."
