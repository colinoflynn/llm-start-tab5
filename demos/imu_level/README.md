# Level & Motion (`imu_level`)

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

The Tab5 has a motion sensor (an *IMU*: accelerometer + gyroscope, Bosch BMI270).
The accelerometer feels gravity, so it knows which way is down; the gyroscope
feels turning. This demo uses them three ways:

- **Bubble level.** Lay the Tab5 on a table. The bubble floats to the higher
  side, the numbers say how many degrees each direction is off, and the text
  tells you which side to lower. Within 1 degree it says "Level!".
- **Shake to change colour.** Give it three quick shakes: the colour changes.
- **Turns with you.** Hold it upright, sideways or upside down: the text panel
  turns so it stays readable. Lying flat it keeps its last direction.

The bottom line shows the raw numbers: acceleration in g (1 g = gravity) and
rotation speed in degrees per second.

## What to try

- Put it on a table, a shelf, a picture frame: is it really level?
- Shake gently, then harder: how hard is "a shake"? (3 jolts above 1.8 g within 0.8 s)
- Turn it slowly through all four sides and watch the panel follow.

## How it works

`common/tab5_imu` reads the sensor 100 times a second in the background and
turns the chip's own axes into **screen axes**: +x = right edge, +y = bottom
edge, +z = out of the screen toward you. Any demo can use it:

```c
#include "tab5_imu.h"                 // add tab5_imu to REQUIRES in CMakeLists.txt
tab5_imu_start(100);                  // in start()
tab5_imu_sample_t v;
if (tab5_imu_read(&v)) { ... v.ax, v.ay, v.az, v.gz, v.tilt_x, v.tilt_y ... }
tab5_imu_stop();                      // in stop()
```

`tilt_x` / `tilt_y` (-1..+1) say which way a ball would roll on the screen:
handy for games.

## Testing without touching the board

The `imu` remote command replaces the sensor with made-up values:

```
python tools/tab5.py imu status                    # running? latest values (screen + raw chip axes)
python tools/tab5.py imu inject -0.17 0.10 0.98    # tilted ~10 degrees: right edge down, top edge down a bit
python tools/tab5.py imu inject 0 -1 0             # held upright (gravity toward the bottom edge)
python tools/tab5.py imu inject 1 0 0              # right edge pointing up
python tools/tab5.py imu play shake                # 1.5 s of shaking (also: tilt, spin, rotate)
python tools/tab5.py imu real                      # back to the real sensor
```

Values are in g (and deg/s for the optional 3 gyro numbers), screen axes.
At rest the sensor reports the table pushing *up*, so lying screen-up is
`0 0 1` and held upright is `0 -1 0`.

## Ideas to ask your Claude for next

- "Make a marble maze: a ball rolls with `tilt_x`/`tilt_y` and bounces off walls."
- "Count my steps while I carry the Tab5 and show them on a big number."
- "Log the tilt angle once a second and draw a graph of the last 10 minutes."
- "Beep through the speaker when the table is level within 0.5 degrees."
- "Turn the whole menu sideways when I hold the Tab5 in landscape."

## Hardware used

BMI270 6-axis IMU on the internal I2C bus (address 0x68), driver from the
ESP Component Registry (`espressif/bmi270`, comes with the Tab5 BSP).
