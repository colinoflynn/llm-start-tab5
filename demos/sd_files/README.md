# Files

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

A file browser for the Tab5's two storage places:

- **SD card** (`/sdcard`): a microSD card in the slot, FAT32-formatted.
- **Internal** (`/storage`): 3.8 MB of the Tab5's own flash memory, always there.

It shows folders and file sizes, how full each storage is, opens text files and
pictures (PNG, and JPEG decoded by the ESP32-P4's built-in JPEG hardware), and
deletes files after asking. It also has a "log a line every second" switch that
shows how to write files so that pulling the card out does not lose data.

## What to try

- Tap a folder to go in, **Up** to go back. Tap a file to view it; **Close**/**Delete**.
- Copy pictures from your PC without taking the card out:
  `python tools/files.py put holiday.jpg /sdcard/` then open it on the Tab5.
- Switch on **Log a line every second**, wait, then fetch the log:
  `python tools/files.py get /sdcard/sd_files_log.txt` (or `/storage/...` without a card).
- **Eject** before pulling the card out; it says "safe to remove" when no demo uses the
  card any more. **Mount** after putting a card in.

## Removing the card safely (plain words)

A file on a card is not just the bytes you write: the card also keeps a table of where
each file is and how long it is. That table is updated when a file is closed. This demo
opens the log, writes one line and closes it again every second, so after every second
the card is in a consistent state. If you pull the card out while a file is open for
writing, that file can come out empty or cut short, and in rare cases the card's table is
damaged (a PC then offers to "repair" it). So: switch logging off, press **Eject**, wait
for "safe to remove", then pull.

## Limits

- Cards larger than 32 GB come formatted as exFAT, which the Tab5 cannot read:
  reformat them as FAT32 on a PC. The demo never formats a card by itself.
- Pictures: PNG up to 4 million pixels, JPEG up to ~12 million pixels (baseline JPEG
  only; "progressive" JPEGs, made by some web tools, are refused with a message).
  Pictures are shrunk to fit the screen (simple, fast scaling).
- Text: the first 24 KB of a file is shown.

## Testing without touching the board

Remote command `sdfiles` (demo must be open: `python tools/tab5.py launch sd_files`):

```
python tools/tab5.py sdfiles open /storage            # list a folder
python tools/tab5.py sdfiles open /storage/pics/a.jpg # view a file
python tools/tab5.py sdfiles close
python tools/tab5.py sdfiles log on | log off
python tools/tab5.py sdfiles eject
python tools/tab5.py sdfiles status                   # folder, viewer, logging, SD users
```

plus `tools/files.py` (any firmware with `common/tab5_storage`) to put test files on the
Tab5 and fetch the log.

## Ideas to ask your Claude for next

- "Show a slideshow of all JPEGs in /sdcard/camera, one every 5 seconds."
- "Add a Rename button and a New folder button to the Files demo."
- "Log the IMU's tilt every second to a CSV file on the SD card, then plot it on my PC."
- "Play WAV files from the SD card when I tap them."

## Hardware used

microSD slot (4-bit SD bus, shared controller with the Wi-Fi chip), internal flash,
the ESP32-P4's JPEG decoder.
