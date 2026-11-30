# Sleep & Alarm

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

The Tab5's real-time clock chip (an Epson RX8130 that keeps time while the Tab5 is off)
and the ways the Tab5 can save power.

- **Alarm**: pick 1-60 minutes, press **Set**: the alarm is stored in the clock chip
  (whole minutes only; the chip has no seconds for alarms). A countdown runs; when the
  chip raises its alarm flag the screen shows **ALARM!**.
- **Screen off until the alarm** (light sleep): the main chip pauses with everything kept
  in memory, the backlight goes off. It wakes at the alarm time, or when the screen is
  touched, and carries on exactly where it was.
- **Deep sleep until the alarm**: most of the main chip is switched off; at the alarm
  time it starts the firmware from the beginning. The demo then reopens by itself and
  says how long it slept.
- **Power off until the alarm** (experimental): the whole Tab5 switches off and the
  clock chip's alarm switches it back on, the way M5Stack's own software does it.
- **Battery**: voltage and current from the INA226 power monitor.

## What the Tab5 can actually do (honest version)

How it is wired (M5Stack schematic and their M5Unified / factory-demo code): the clock
chip's alarm output is **not** connected to the ESP32-P4. It goes to a small
power-management chip that also reads the power button and switches the Tab5's main
power on. So:

| Mode | Wakes on | Screen / Wi-Fi chip | Verified on our bench |
| --- | --- | --- | --- |
| Light sleep | timer (alarm time), touch | stay powered, backlight off | timer wake: yes (woke after 10.0 s, app kept running). Touch wake: not tested (nobody at the bench) |
| Deep sleep | timer only | stay powered (the P4 cannot switch them off from deep sleep), backlight off | yes: woke after ~11 s for a 10 s sleep, firmware restarted |
| Power off | clock-chip alarm, power button | everything off | **not tested**: if it did not come back on, someone would have to press the power button, and nobody is at the bench |
| Alarm flag | - | - | yes: the flag came up at the alarm minute |

- **Light vs deep sleep on this chip.** On ESP32-P4 chips before v3 (all Tab5s so far)
  ESP-IDF keeps the CPU powered in light sleep, so it saves less than on newer chips.
  Deep sleep only uses timer wake-up here: the touch line (GPIO 23) is not one of the
  pins that can wake the chip from deep sleep (only GPIO 0-15 can).
- **The real saving is power off.** In light and deep sleep the screen panel, the Wi-Fi
  chip and the rest of the board stay powered, so the battery still drains. M5Stack uses
  power-off + clock-chip alarm for "sleep for a long time". The clock chip's alarm has
  minute resolution, and M5Stack says the chip's countdown timer cannot wake a Tab5.
- **Touch wake** works only when the touch chip's interrupt line idles high (it does on
  this unit, board version 3). On the oldest variant (GT911 touch) the display driver
  holds that line low, so the demo then skips touch wake (timer wake still works).
- **The power button** goes to the power-management chip, not to the ESP32-P4: the
  firmware cannot see it. A single click switches the Tab5 on, a double click off (M5Stack docs).
- **On USB vs battery.** The bench unit has no battery connected (the power monitor reads
  about 1 V), so it runs from USB. Whether "Power off" really switches off while USB power
  is connected is not documented; if the Tab5 is still running 2 s after the power-off
  pulse, the demo says so and disarms the alarm. M5Stack's docs say the Tab5 does not charge
  while it is off.
- **USB connection to the PC during sleep.** The USB serial port stops answering while
  the chip sleeps (in light sleep the PC kept the port open on our Linux bench; it answered
  again right after waking). Deep sleep and power off disconnect it; it comes back when the
  firmware restarts. Every sleep in this demo has a timer wake-up (at most 1 hour), so the
  Tab5 never stays asleep for good.
- **Deep-sleep wake shows up as a watchdog reset** on the bench board (ESP32-P4 v1.3,
  ESP-IDF 5.5.6): the boot log says `rst:0x7 (HP_SYS_HP_WDT_RESET)` and
  `esp_reset_reason()` returns `ESP_RST_WDT` instead of `ESP_RST_DEEPSLEEP`; the wake-up
  cause is "undefined". The timer wake itself works. The demo copes by keeping its note in
  memory that survives any reset (`RTC_NOINIT_ATTR`) rather than `RTC_DATA_ATTR`, which is meant for the deep-sleep reset reason.

## What to try

- Set the alarm to 1 minute, press **Screen off**, wait (or touch the screen).
- Set 2 minutes, press **Deep sleep**: the screen goes dark and the demo comes back.
- With a battery and no USB cable: **Power off** with a 1-2 minute alarm.

## Testing without touching the board

Remote command `sleepalarm` (open the demo first: `python tools/tab5.py launch sleep_alarm`):

```
python tools/tab5.py sleepalarm status        # clock chip time, alarm registers, flag, battery, last wake
python tools/tab5.py sleepalarm alarm 60      # alarm at the first whole minute >= 60 s from now
python tools/tab5.py sleepalarm clear
python tools/tab5.py sleepalarm light 10      # light sleep for 10 s (timer + touch wake)
python tools/tab5.py sleepalarm deep 10       # deep sleep for 10 s (the firmware restarts)
```

There is deliberately no remote command for power off (it could leave a board nobody can
reach switched off).

## Ideas to ask your Claude for next

- "Make an alarm clock: pick a time of day, play a sound from the speaker when it fires."
- "Log the battery voltage to the SD card every minute, sleeping in between."
- "Dim the screen after 30 s without a touch and light-sleep after 2 minutes."
- "Wake up every 10 minutes, fetch the weather over Wi-Fi, show it, sleep again."

## Hardware used

RX8130 real-time clock (I2C 0x32), INA226 power monitor (I2C 0x41, 5 milliohm shunt),
IO expander 0x44 pin 4 (power-off pulse), touch interrupt line GPIO 23, backlight.
