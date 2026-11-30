# Wi-Fi Clock

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

**What it shows:** getting online and getting the time from the internet. A big
clock with date and time zone, where the time came from (internet, the
battery-backed clock chip, or not set yet), and the shared Wi-Fi picker: scan,
pick a network, type the password. The network is saved on the Tab5 and used by
every other demo from then on.

Everything Wi-Fi is one call, `tab5_wifi_picker_create(parent)` from
`common/tab5_wifi`; connecting, reconnecting and setting the clock (SNTP, then
copied into the RTC chip) happen there.

## What to try
- Pick your network and type its password. 2.4 GHz networks only (the Wi-Fi
  chip cannot see 5 GHz-only networks).
- Pick your time zone from the list; it is remembered. Until you pick one, the
  Tab5 uses Halifax, Nova Scotia, Canada (Atlantic time, with daylight saving).
- Switch the Tab5 off and on without Wi-Fi: the time still comes from the RTC.

## Hardware used
Screen, touch, Wi-Fi (ESP32-C6 chip), real-time clock (RX8130).

## Testing without touching the board
```
python tools/tab5.py wifi set "NETWORK" "PASSWORD"   # same as typing it in the picker
python tools/tab5.py wifi status                     # state, IP address, signal, time_valid
python tools/tab5.py tz                              # show the zone and the local time
python tools/tab5.py tz "AST4ADT,M3.2.0,M11.1.0"     # Halifax, NS (the default)
python tools/tab5.py tz "CET-1CEST,M3.5.0,M10.5.0/3" # Berlin / Paris
python tools/tab5.py launch wifi_clock
python tools/screenshot.py -o clock.png
```

## Ideas to ask your Claude for next
- "Add a world clock with three other cities under the big clock."
- "Show a progress ring for the current minute around the time."
- "Make the screen dim at 22:00 and bright again at 07:00."
- "Add an alarm that plays a melody on the speaker at a set time."
