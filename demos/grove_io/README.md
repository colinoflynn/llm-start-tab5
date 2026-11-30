# Pins & Grove (`grove_io`)

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

Your first step into "the physical world": switch an LED, read a button, dim a
light, measure a voltage, and find sensors plugged into the Grove socket.
Every tool has a **pin** chooser, so you can use whichever free pin you wired.

| Tool | What it does | Try with |
| --- | --- | --- |
| Output | switch a pin between 0 V and 3.3 V, or blink it twice a second; shows what the pin really reads | LED + 220-470 ohm resistor from the pin to GND |
| Input | shows the pin live; it has a built-in pull-up, so it reads HIGH until something connects it to GND | push button between the pin and GND |
| PWM | switches the pin on/off 1000 times a second; the slider sets the "on" share | the same LED: it gets dimmer/brighter |
| Analog in | measures 0 to about 3.1 V | potentiometer: ends to 3V3 and GND, middle to the pin |
| I2C scan | lists the addresses that answer on Port A, with a guess what they are | any M5Stack / Grove I2C unit (ENV, ToF, OLED...) |
| 5 V switch | turns on the 5 V supply of Port A and the headers (off at start-up) | needed to power Grove units |

## Where the pins are

```
  Port A (Grove, red HY2.0-4P socket)       Ext.Port1 (side, 2.54 mm, 10 pins)
  -----------------------------------        +------+------+------+------+------+
  black  GND                                 | HVIN | GND  | 3V3  |  G1  | G50  |
  red    5V  (switched, see "5 V switch")    +------+------+------+------+------+
  yellow G53  I2C SDA   (also analog)        | GND  | GND  | 5V   |  G0  | G49  |
  white  G54  I2C SCL   (also analog)        +------+------+------+------+------+
```

| Pin | Where | Digital in/out | PWM | Analog (ADC) | Notes |
| --- | --- | --- | --- | --- | --- |
| G0  | Ext.Port1 | yes | yes | no | demo default: Output |
| G1  | Ext.Port1 | yes | yes | no | demo default: Input |
| G49 | Ext.Port1 | yes | yes | yes (ADC2 ch0) | demo default: Analog |
| G50 | Ext.Port1 | yes | yes | yes (ADC2 ch1) | demo default: PWM |
| G53 | Port A yellow | yes | yes | yes (ADC2 ch4) | I2C SDA for Grove units |
| G54 | Port A white  | yes | yes | yes (ADC2 ch5) | I2C SCL for Grove units |

HVIN on Ext.Port1 is the 6-24 V input/output of the power path: leave it alone
unless you know what you are doing. The M5-Bus connector on the back has more
pins (G2-G7, G16-G19, G35, G37, G38, G45, G47, G48, G51, G52), several shared
with the Stamp pads and RS-485 neighbours; this demo sticks to the six above.
Source: M5Stack's Tab5 pin map (docs.m5stack.com, "Tab5", PinMap) and the
M5Unified library (Port A = SCL G54 / SDA G53).

## Safety, in plain words

- **The signal pins work at 3.3 V. Never connect 5 V (or the red Grove wire, or
  HVIN) to G0, G1, G49, G50, G53 or G54.** More than about 3.6 V can destroy the
  chip, and you cannot undo that.
- The **5V** and **3V3** pins are supplies for your gadgets, not signals.
  Never connect 5V, 3V3 or HVIN directly to GND (a short circuit).
- An LED always needs a resistor in series (220-470 ohm), otherwise it draws
  too much current from the pin.
- A pin can supply only a small current (a few mA, enough for an LED). For a
  motor, relay or LED strip use a driver board (transistor/MOSFET module).
- Grove units from M5Stack are made for Port A: plug them in, switch 5 V on.
- Wire things while the Tab5 is off or the pins are not driven, and double-check
  before switching on.

## Testing without touching the board

Nothing is wired on the test bench, so the demo was checked by reading pins back:

```
python tools/tab5.py grove status            # pin levels, tool settings, 5 V state
python tools/tab5.py grove out 1             # Output pin on; reply includes the read-back level
python tools/tab5.py grove input 0|1|real    # pretend the button is pressed / released
python tools/tab5.py grove analog 1650|real  # pretend 1.65 V on the analog pin
python tools/tab5.py grove scan              # I2C scan of Port A, printed as text
```

## Ideas to ask your Claude for next

- "I plugged an M5Stack ENV IV unit into Port A: show temperature and humidity in big numbers."
- "Light the LED on G0 when someone touches the screen, and count button presses on G1."
- "Fade the LED on G50 in and out smoothly, like breathing."
- "Read a potentiometer on G49 and use it to set the screen brightness."
- "Show a live chart of the analog voltage on G49 over the last 30 seconds."

## Hardware used

ESP32-P4 GPIO, LEDC (PWM), ADC unit 2 and a second I2C controller; IO expander
0x43 pin 2 (EXT5V_EN) for the 5 V supply. The demo gives every pin back
(un-driven input) when you close it and restores the 5 V switch to how it was.
