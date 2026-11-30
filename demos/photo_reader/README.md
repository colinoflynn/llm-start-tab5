# Photo Reader

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

Point the Tab5 at something, tap **Capture**, get text back:

- **Read text**: copies out the text of a label, receipt, sign or whiteboard (OCR).
- **Describe**: says in a few sentences what the camera sees.
- **Ask...**: type your own question on the on-screen keyboard ("What is the
  expiry date?", "Which of these screws is M3?").

Reading text well on the Tab5 itself is not practical, so the Tab5 takes a JPEG
photo (with its hardware JPEG encoder), sends it over Wi-Fi to a vision model and
shows the answer. The answer area scrolls; **History** keeps the last 5 answers
while the demo is open. **Sample label** shows a built-in picture of a printed
label instead of the camera, to try it without anything to point at.

A photo is 720x1280 (the camera's 1280x720, turned upright), JPEG quality 75:
about 40-60 KB for a label, more for busy or dim scenes. To the Claude API it is
sent base64-encoded (a third bigger), streamed in small pieces, so the Tab5 never
holds the whole request in memory.

## Where the photos go (two "backends")

Tap the button at the top left to switch.

1. **Claude API** (default): the photo goes straight from the Tab5 to
   `api.anthropic.com` over HTTPS, with your API key. Model `claude-haiku-5-5`
   (fast and cheap; change with `python tools/tab5.py photo model claude-sonnet-5-5`).
2. **Local helper**: `helper/photo_helper.py` running on your computer. It reads
   text offline with [Tesseract](https://github.com/tesseract-ocr/tesseract) if
   you have it installed, and is the place to plug in your own processing.

**Cost and privacy:** with the Claude API, every photo leaves the Tab5 and goes to
Anthropic's API, and each one costs a little (a 1280x720 photo is about 1,200
input tokens: roughly $0.0002 with Haiku 5.5). The local helper keeps photos on
your own network.

## Add your API key (safely)

1. Make a key at [platform.claude.com](https://platform.claude.com) -> API keys.
   Setting a monthly spend limit there is a good idea.
2. With the Tab5 plugged in by USB, from the repo folder:

   ```
   python demos/photo_reader/set_key.py
   ```

   It asks for the key (typing is hidden) and stores it **on the Tab5 only**: not
   in this repository, not in the log, never on the screen. `--env` takes it from
   `$ANTHROPIC_API_KEY` instead; `--clear` removes it.

Alternative: copy `photo_reader_secrets.h.example` to `photo_reader_secrets.h`
(same folder, ignored by git), put the key in, rebuild and flash. A key stored with
`set_key.py` wins over the file.

Without a key the demo shows these instructions on screen instead of sending anything.

## The local helper

```
python demos/photo_reader/helper/photo_helper.py           # Tesseract OCR if installed
python demos/photo_reader/helper/photo_helper.py --mock    # canned answer, for tests
```

It needs only Python (3.8+). It prints the command that tells the Tab5 where it is, e.g.
`python tools/tab5.py photo helper http://192.168.1.20:8642` (this also switches the
Tab5 to the helper). Open `http://localhost:8642/` in a browser to see the last
photo and answer. The computer and the Tab5 must be able to reach each other: same
Wi-Fi/LAN, and the computer's firewall must allow incoming connections on port 8642.

Text that does not fit the screen font (accents, symbols) is simplified on screen;
`python tools/tab5.py photo result` prints the exact answer on your computer, so you
can copy it.

## Testing without touching the board

```
python tools/tab5.py launch photo_reader
python tools/tab5.py photo status               # settings (shows only whether a key is set)
python tools/tab5.py photo sample on            # the built-in printed label replaces the camera picture
python tools/camera.py inject my_receipt.jpg    # ...or any picture of your own
python tools/tab5.py photo mode read            # read | describe | ask "your question"
python tools/tab5.py photo capture              # same as tapping Capture
python tools/tab5.py photo status               # "busy no" + "last ok ..." when done
python tools/tab5.py photo result               # the answer as text
python tools/screenshot.py -o answer.png
```

Testing the Claude code path with no API key: `photo_helper.py` also pretends to be
the Claude API (same request checks, same reply and error format):

```
python demos/photo_reader/helper/photo_helper.py --mock
python tools/tab5.py photo claude_url http://<computer address>:8642
python tools/tab5.py photo key test-key         # any text; "bad-key" gets a 401 error
python tools/tab5.py photo backend claude
python tools/tab5.py photo capture
python tools/tab5.py photo claude_url default   # back to the real API afterwards
python tools/tab5.py photo key clear
```

## Hardware used

Camera (through `common/tab5_camera`), hardware JPEG encoder, Wi-Fi (ESP32-C6,
through `common/tab5_wifi`), touch screen.

## Ideas to ask your Claude for next

- "Make Photo Reader read the number on my electricity meter every hour and log it to the SD card as CSV."
- "Add a Translate chip that reads a sign and answers in English."
- "Check a parts label against a list of expected part numbers and show a big green tick or red cross."
- "Have Claude answer in JSON (name, quantity, lot) and save each label to a file I can open in Excel."
- "Add a button that speaks the answer through the Tab5's speaker."
