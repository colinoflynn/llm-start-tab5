# Power Monitor (`power_monitor`)

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

Where does the Tab5's energy go? The Tab5 measures its own battery with a
small "power monitor" chip (INA226) sitting in the battery wire. This demo shows:

- **Battery voltage** of the 2-cell pack (NP-F550, 7.4 V nominal; full is about
  8.2-8.4 V, the Tab5 switches off around 6 V), and a rough charge % from it.
- **Current**: positive = the battery is charging, negative = the Tab5 is
  running on the battery. Power in watts = volts x amps.
- **A one-minute chart** of current (yellow) and voltage (green).
- **A brightness slider**: on battery, drag it and watch the current change.
  The screen light is one of the biggest consumers, with the processor and Wi-Fi.
- **The charger's signal pins** and an **"Allow charging"** switch (see below).

## What the Tab5 really exposes (found out on the bench)

| Thing | Chip / pin | What you get |
| --- | --- | --- |
| Battery voltage + current | INA226 at I2C 0x41, 5 milliohm shunt | real numbers, 4 times a second |
| Charger on/off | IO expander 0x44 pin 7 (CHG_EN), IP2326 charger | output; tab5_core drives it high at start-up; the switch turns it off/on |
| Charger status | 0x44 pin 6 (CHG_STAT) | M5Stack says it is not a reliable "charging" signal; the current is |
| Charge current 0.5 A / 1 A | 0x44 pin 5 (nCHG_QC_EN): high = 0.5 A, low = 1 A | shown, not changed |
| 5 V out on the USB-A port | 0x44 pin 3 (USB5V_EN) | shown |
| 5 V out on Grove / headers | 0x43 pin 2 (EXT5V_EN) | shown (the Pins & Grove demo switches it) |
| Battery present | no dedicated pin | guessed: pack voltage below 5 V = no battery |
| USB power plugged in | no pin found | only visible as charging current when a battery is in |

Under this firmware tab5_core drives CHG_EN high at start-up (like M5Stack's
own firmware); the other pins of expander 0x44 (charge-current select, the
USB-A 5 V switch) are left "not driven" (high-impedance), to the board's own
resistors. The demo shows each
pin as "driven high/low" or "not driven (reads ...)".

The INA226 only sees the **battery** wire. Running from USB without a battery
(like the test bench) it reads about 0 mA and ~1 V: the demo says "No battery
fitted". With a battery in and USB plugged in you see the charging current;
unplugged, you see what the whole tablet draws.

**"Allow charging".** tab5_core switches the charger on (CHG_EN high) at
start-up, as M5Stack's own firmware does, so the switch starts "on". Turning it
off stops charging until you turn it back on or restart. Whether the battery
really charges under this firmware is not yet confirmed with a battery fitted.

**Shared with the rest of the firmware.** The INA226 is read by tab5_core
(`tab5_battery.h`) for the battery symbol in the menu and the low-battery
warnings; this demo asks it for fresh readings 4 times a second. Injected
values (below) drive the menu symbol and the warnings too.

## Testing without touching the board

```
python tools/tab5.py power status              # INA226 reading + charger pins (works with the demo closed)
python tools/tab5.py power inject 7.62 -850    # pretend: 7.62 V, 850 mA drawn from the battery
python tools/tab5.py power inject 7.95 900     # pretend: charging at 900 mA
python tools/tab5.py power real                # back to the chip
python tools/tab5.py battery                   # what tab5_core makes of it: %, state, warning shown
python tools/tab5.py power charge on|off       # drive CHG_EN (same as the switch)
python tools/tab5.py power regs                # raw registers of both IO expanders
```

## Ideas to ask your Claude for next

- "Estimate how many hours the battery will last at the current draw."
- "Log voltage and current to the SD card every 10 s so I can plot a full discharge in a spreadsheet."
- "Dim the screen automatically when the battery drops below 20 %."
- "Show how much current Wi-Fi costs: add a button that turns Wi-Fi off and on."
- "Show the battery % from tab5_battery.h in the top bar of every demo, not just the menu."

## Hardware used

INA226 current/voltage monitor (I2C 0x41), IP2326 charger, two PI4IOE5V6408
IO expanders (0x43, 0x44), backlight. All on the internal I2C bus (G31/G32).
