#!/usr/bin/env python3
"""Make test codes for the Code Scanner demo: show them on a phone or laptop
screen (or print them) and hold them in front of the Tab5 camera.

    python -m pip install qrcode pillow python-barcode
    python demos/code_scanner/samples/make_samples.py            # writes PNGs next to this file
    python demos/code_scanner/samples/make_samples.py --camera DIR   # also 1280x720 "camera" JPEGs for tools/camera.py inject

Every image is generated here, so there are no licence questions about them.
The product barcode is a real product number (a jar of Nutella) so the
online product lookup has something to find.
"""
import argparse
import io
import os

import barcode
import qrcode
from barcode.writer import ImageWriter
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))

SAMPLES = [
    # file name, kind, data, caption
    ("qr_url", "qr", "https://github.com/espressif/esp-idf", "QR: a web address"),
    ("qr_wifi", "qr", "WIFI:T:WPA;S:Tab5-Demo;P:not-a-real-password;;", "QR: Wi-Fi network Tab5-Demo"),
    ("qr_text", "qr", "Hello from the Tab5 code scanner!", "QR: plain text"),
    ("ean13_product", "ean13", "301762042200", "EAN-13: a product (lookup online)"),
    ("upca", "upca", "03600029145", "UPC-A"),
    ("code128", "code128", "SHELF-A3-BOX-17", "Code 128: an inventory label"),
]


def make_code(kind, data, scale=1.0):
    if kind == "qr":
        q = qrcode.QRCode(box_size=int(10 * scale), border=4)
        q.add_data(data)
        q.make()
        return q.make_image().convert("RGB")
    b = barcode.get(kind, data, writer=ImageWriter())
    buf = io.BytesIO()
    b.write(buf, {"module_width": 0.33 * scale, "module_height": 18, "quiet_zone": 6.5,
                  "font_size": 10, "text_distance": 4, "dpi": 300})
    return Image.open(buf).convert("RGB")


def with_caption(img, caption):
    w = max(img.width, 600)
    out = Image.new("RGB", (w + 40, img.height + 90), "white")
    out.paste(img, ((out.width - img.width) // 2, 20))
    ImageDraw.Draw(out).text((20, img.height + 40), caption, fill="black")
    return out


def camera_scene(img, size=(1280, 720), angle=0, bg=(120, 115, 105)):
    """Put the code on a grey background like a camera picture (sensor is landscape).
    angle=90 turns it so it reads correctly on the Tab5 held upright (portrait)."""
    scene = Image.new("RGB", size, bg)
    if angle:
        img = img.rotate(angle, expand=True, fillcolor=bg)
    f = min(1.0, 0.8 * size[0] / img.width, 0.8 * size[1] / img.height)
    if f < 1.0:
        img = img.resize((int(img.width * f), int(img.height * f)), Image.LANCZOS)
    scene.paste(img, ((size[0] - img.width) // 2, (size[1] - img.height) // 2))
    return scene


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=HERE, help="folder for the PNGs")
    ap.add_argument("--camera", help="also write camera-sized test JPEGs (baseline, 1280x720) here")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    for name, kind, data, caption in SAMPLES:
        code = make_code(kind, data)
        with_caption(code, caption).save(os.path.join(a.out, name + ".png"), optimize=True)
        print(name + ".png", "-", caption)
        if a.camera:
            os.makedirs(a.camera, exist_ok=True)
            small = make_code(kind, data, 0.5)
            # The Tab5 camera is mounted sideways: a code that looks upright on the
            # portrait screen is turned by 90 degrees in the camera picture.
            camera_scene(small, angle=90).save(os.path.join(a.camera, name + ".jpg"), quality=90,
                                                progressive=False, subsampling=2)


if __name__ == "__main__":
    main()
