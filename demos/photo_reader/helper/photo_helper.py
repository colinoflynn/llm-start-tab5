#!/usr/bin/env python3
"""Photo Reader local helper: answers the Tab5's photos from your own computer.

Run it on a computer on the same network as the Tab5 (Python 3.8+, nothing to install):

    python demos/photo_reader/helper/photo_helper.py            # real OCR if Tesseract is installed
    python demos/photo_reader/helper/photo_helper.py --mock     # canned answer + photo size/hash (tests)

It prints the line to run once so the Tab5 knows where to send photos, e.g.
    python tools/tab5.py photo helper http://192.168.1.20:8642

What it answers:
  POST /ask?mode=read|describe|ask&q=QUESTION   body: the JPEG   -> {"text": "..."}
       read: OCR with Tesseract (https://github.com/tesseract-ocr/tesseract, install it
       separately: macOS `brew install tesseract`, Windows: the UB Mannheim installer,
       Linux `sudo apt install tesseract-ocr`). describe/ask need a vision model: in
       this helper they return a note (or the mock text). Your Claude can extend
       answer() below to call anything you like.
  POST /v1/messages   a stand-in for the Claude Messages API, same request and reply
       shape, so the Tab5's Claude code path can be tested with no API key:
           python tools/tab5.py photo claude_url http://192.168.1.20:8642
           python tools/tab5.py photo key test-key           # any text; "bad-key" -> 401 error
       and back to the real API with `photo claude_url default`.
  GET  /   a small status page with the last photo and answer (open it in a browser).

Every received photo is also saved as last_photo.jpg next to this script (--save-dir).
Images stay on your computer: nothing here talks to the internet.
"""
import argparse
import base64
import hashlib
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

MAX_BODY = 20 * 1024 * 1024
STATE = {"last_text": "", "last_time": "", "last_info": "", "count": 0}


def jpeg_info(data):
    """Size, SHA-256 and pixel size of a JPEG (no image library needed)."""
    info = {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()[:16], "ok": False, "w": 0, "h": 0}
    if len(data) < 4 or data[:2] != b"\xff\xd8":
        return info
    info["ok"] = data[-2:] == b"\xff\xd9"
    i = 2
    while i + 9 < len(data):
        if data[i] != 0xFF:
            i += 1
            continue
        marker = data[i + 1]
        if marker in (0xC0, 0xC1, 0xC2):                      # start of frame: height, width
            info["h"] = int.from_bytes(data[i + 5:i + 7], "big")
            info["w"] = int.from_bytes(data[i + 7:i + 9], "big")
            break
        if marker in (0xD8, 0x01) or 0xD0 <= marker <= 0xD7:
            i += 2
            continue
        i += 2 + int.from_bytes(data[i + 2:i + 4], "big")
    return info


def describe_info(info):
    return f"{info['w']}x{info['h']} JPEG, {info['bytes']} bytes, sha256 {info['sha256']}" + \
        ("" if info["ok"] else " (NOT a complete JPEG!)")


def tesseract_ocr(jpeg, lang):
    exe = shutil.which("tesseract")
    if not exe:
        return None
    with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as f:
        f.write(jpeg)
        path = f.name
    try:
        r = subprocess.run([exe, path, "stdout", "-l", lang], capture_output=True, timeout=60)
        return r.stdout.decode("utf-8", "replace").strip() or "(Tesseract found no text)"
    finally:
        os.unlink(path)


def answer(jpeg, mode, question, args):
    """The text for one photo. Change this to plug in your own processing."""
    info = jpeg_info(jpeg)
    if args.mock:
        return (f"MOCK ANSWER (photo_helper.py --mock)\nmode: {mode}\n"
                + (f"question: {question}\n" if question else "")
                + f"photo: {describe_info(info)}")
    if mode == "read":
        text = tesseract_ocr(jpeg, args.lang)
        if text is None:
            return ("Tesseract is not installed on the helper computer, so it cannot read text.\n"
                    "Install it (see photo_helper.py) or run the helper with --mock to test.\n"
                    f"Photo received: {describe_info(info)}")
        return text
    return (f"The local helper only reads text (OCR). '{mode}' needs a vision model such as the "
            f"Claude API.\nPhoto received: {describe_info(info)}")


def claude_standin(handler, body, args):
    """Check a request like the Claude Messages API would, answer in its shape."""
    def error(status, etype, msg):
        handler.reply(status, {"type": "error", "error": {"type": etype, "message": msg},
                               "request_id": "req_standin_%d" % int(time.time())},
                      extra={"request-id": "req_standin_%d" % int(time.time())})

    key = handler.headers.get("x-api-key") or ""
    auth = handler.headers.get("authorization") or ""
    if not key and not auth.lower().startswith("bearer "):
        return error(401, "authentication_error", "x-api-key header is required")
    if key == "bad-key":
        return error(401, "authentication_error", "invalid x-api-key (stand-in test)")
    if not handler.headers.get("anthropic-version"):
        return error(400, "invalid_request_error", "anthropic-version header is required")
    if "application/json" not in (handler.headers.get("content-type") or ""):
        return error(400, "invalid_request_error", "content-type must be application/json")
    try:
        req = json.loads(body)
    except ValueError as e:
        return error(400, "invalid_request_error", f"body is not valid JSON: {e}")
    for field in ("model", "max_tokens", "messages"):
        if field not in req:
            return error(400, "invalid_request_error", f"{field}: Field required")
    for bad in ("temperature", "top_p", "top_k"):
        if bad in req:
            return error(400, "invalid_request_error", f"{bad} is not accepted in API version 2026-10-21")
    images, texts = [], []
    for msg in req["messages"]:
        content = msg.get("content")
        blocks = [{"type": "text", "text": content}] if isinstance(content, str) else content
        for b in blocks or []:
            if b.get("type") == "image":
                src = b.get("source", {})
                if src.get("type") != "base64" or src.get("media_type") not in (
                        "image/jpeg", "image/png", "image/gif", "image/webp"):
                    return error(400, "invalid_request_error", "image source must be base64 jpeg/png/gif/webp")
                try:
                    images.append(base64.b64decode(src.get("data", ""), validate=True))
                except ValueError as e:
                    return error(400, "invalid_request_error", f"image data is not valid base64: {e}")
            elif b.get("type") == "text":
                texts.append(b.get("text", ""))
    if not images:
        return error(400, "invalid_request_error", "no image in the request")
    if len(images[0]) > 10 * 1024 * 1024 * 3 // 4:
        return error(413, "request_too_large", "image over 10 MB (base64)")
    jpeg = images[0]
    STATE["last_jpeg"] = jpeg
    prompt = texts[-1] if texts else ""
    mode = "read" if prompt.startswith("Transcribe") else "describe" if prompt.startswith("Describe") else "ask"
    text = answer(jpeg, mode, prompt if mode == "ask" else "", args)
    text = (f"[Claude API stand-in, model {req['model']}, version {handler.headers.get('anthropic-version')}]\n"
            + text)
    handler.save_and_log(jpeg, mode, text)
    handler.reply(200, {
        "id": "msg_standin_%d" % STATE["count"], "type": "message", "role": "assistant", "model": req["model"],
        "content": [{"type": "thinking", "thinking": "(stand-in: skipped by clients)", "signature": "x"},
                    {"type": "text", "text": text}],
        "stop_reason": "end_turn", "stop_sequence": None,
        "usage": {"input_tokens": 1200, "output_tokens": len(text) // 4},
    }, extra={"request-id": "req_standin_%d" % STATE["count"]})


class Handler(BaseHTTPRequestHandler):
    server_version = "photo_helper/1"
    args = None

    def log_message(self, fmt, *a):
        sys.stderr.write("%s %s\n" % (time.strftime("%H:%M:%S"), fmt % a))

    def reply(self, status, obj, extra=None, ctype="application/json"):
        data = obj if isinstance(obj, bytes) else json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def read_body(self):
        n = int(self.headers.get("content-length") or 0)
        if n <= 0 or n > MAX_BODY:
            return None
        data = b""
        while len(data) < n:
            chunk = self.rfile.read(n - len(data))
            if not chunk:
                break
            data += chunk
        return data

    def save_and_log(self, jpeg, mode, text):
        STATE["count"] += 1
        STATE["last_text"] = text
        STATE["last_time"] = time.strftime("%H:%M:%S")
        STATE["last_info"] = describe_info(jpeg_info(jpeg))
        STATE["last_jpeg"] = jpeg
        if self.args.save_dir:
            with open(os.path.join(self.args.save_dir, "last_photo.jpg"), "wb") as f:
                f.write(jpeg)
        print(f"--- photo #{STATE['count']} from {self.client_address[0]}: {STATE['last_info']}, mode {mode}")
        print(text)
        sys.stdout.flush()

    def do_POST(self):
        url = urllib.parse.urlparse(self.path)
        body = self.read_body()
        time.sleep(self.args.delay)
        if body is None:
            return self.reply(400, {"error": "empty or too large body"})
        if url.path == "/v1/messages":
            return claude_standin(self, body, self.args)
        if url.path == "/ask":
            q = urllib.parse.parse_qs(url.query)
            mode = q.get("mode", ["read"])[0]
            question = q.get("q", [""])[0]
            if body[:2] != b"\xff\xd8":
                return self.reply(400, {"error": "body is not a JPEG"})
            text = answer(body, mode, question, self.args)
            self.save_and_log(body, mode, text)
            return self.reply(200, {"text": text, "bytes": len(body), "sha256": jpeg_info(body)["sha256"]})
        self.reply(404, {"error": "unknown path " + url.path})

    def do_GET(self):
        if self.path.startswith("/last.jpg") and STATE.get("last_jpeg"):
            return self.reply(200, STATE["last_jpeg"], ctype="image/jpeg")
        if self.path in ("/", "/index.html"):
            import html
            page = (f"<!doctype html><meta charset=utf-8><meta http-equiv=refresh content=5>"
                    f"<title>Photo helper</title><body style='font-family:sans-serif;max-width:50em'>"
                    f"<h2>Photo Reader helper</h2><p>{STATE['count']} photo(s). Last: {STATE['last_time']} "
                    f"{html.escape(STATE['last_info'])}</p><pre style='white-space:pre-wrap'>"
                    f"{html.escape(STATE['last_text'])}</pre>"
                    + ("<img src='/last.jpg' style='max-width:100%'>" if STATE.get("last_jpeg") else ""))
            return self.reply(200, page.encode(), ctype="text/html; charset=utf-8")
        self.reply(404, {"error": "not found"})


def lan_addresses():
    """This computer's LAN addresses (best guess: the one used to reach the internet)."""
    addrs = []
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("192.0.2.1", 80))        # no packet is sent (UDP connect only picks a route)
        addrs.append(s.getsockname()[0])
        s.close()
    except OSError:
        pass
    try:
        for a in socket.gethostbyname_ex(socket.gethostname())[2]:
            if not a.startswith("127.") and a not in addrs:
                addrs.append(a)
    except OSError:
        pass
    return addrs or ["127.0.0.1"]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=8642)
    ap.add_argument("--bind", default="0.0.0.0", help="address to listen on (default: all)")
    ap.add_argument("--mock", action="store_true", help="answer with canned text + photo size/hash (tests)")
    ap.add_argument("--lang", default="eng", help="Tesseract language(s), e.g. eng+deu")
    ap.add_argument("--delay", type=float, default=0, help="wait this many seconds before answering (tests)")
    ap.add_argument("--save-dir", default=os.path.dirname(os.path.abspath(__file__)),
                    help="where last_photo.jpg goes ('' = do not save)")
    args = ap.parse_args()
    Handler.args = args
    srv = ThreadingHTTPServer((args.bind, args.port), Handler)
    mode = "MOCK answers" if args.mock else ("Tesseract OCR" if shutil.which("tesseract")
                                             else "no Tesseract found: 'read' will explain how to install it")
    print(f"Photo helper listening on port {args.port} ({mode}).")
    print("Tell the Tab5 where to send photos (Tab5 on USB, from the tab5-starter folder):")
    for a in lan_addresses():
        print(f"    python tools/tab5.py photo helper http://{a}:{args.port}")
    print(f"Status page: http://localhost:{args.port}/   Stop with Ctrl+C.")
    sys.stdout.flush()
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
