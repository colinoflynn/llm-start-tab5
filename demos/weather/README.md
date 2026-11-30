# Weather

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

**What it shows:** "fetch JSON from the internet, show it". The Tab5 asks the free
[Open-Meteo](https://open-meteo.com/) weather service (no account, no key) for a forecast,
gets back JSON, picks out a few numbers and draws them with simple icons.

The whole round trip is in `weather.c`, function `fetch()`:

```c
cJSON *j = tab5_net_get_json(url, NULL, &status);           // HTTPS GET + parse JSON
double t = tab5_json_number(j, "current.temperature_2m", NAN); // pick a field by its path
```

The same URL works in your browser, so you can look at exactly what the Tab5 receives
(this one is for Halifax, Nova Scotia, the default place):
<https://api.open-meteo.com/v1/forecast?latitude=44.6488&longitude=-63.5752&current=temperature_2m,weather_code&daily=weather_code,temperature_2m_max,temperature_2m_min&timezone=auto>

## What to try
- Tap the place button (top left, "Halifax, NS" at first) to open the place list. It
  scrolls and has three sections: **Nova Scotia, Canada** (Halifax, Dartmouth, Sydney,
  Truro, New Glasgow, Yarmouth, Kentville, Bridgewater, Amherst, Antigonish, Lunenburg,
  Wolfville, Digby), **Other cities** (Berlin, London, Paris, ...), and **Anywhere else**.
  Your choice is saved on the Tab5.
- Pick "Custom: type lat/lon" and type any latitude/longitude (south and west are negative).
- Add your own places to the `CITIES` list at the top of `weather.c` (each has a section).
- Press Refresh. Otherwise it refreshes every 15 minutes (Open-Meteo asks for gentle use).
- No Wi-Fi yet? Tap the Wi-Fi button (top right) and choose your network.

## Hardware used
Screen and touch, Wi-Fi. Weather data by Open-Meteo.com (CC BY 4.0).

## Testing without touching the board
Remote command `weather` (send it with `python tools/tab5.py weather ...`):

| Command | What it does |
| --- | --- |
| `weather` | print the place and the last forecast that was received |
| `weather places` | list the built-in places with their sections and coordinates |
| `weather place truro` | pick a built-in place by (the start of) its name (saved) and refresh; `weather place "Sydney, A"` for Australia |
| `weather 48.14 11.58` | set a custom location (saved) and refresh |
| `weather refresh` | fetch again now |

## Ideas to ask your Claude for next
- "Add an hourly temperature chart for today under the current conditions."
- "Show the sunrise and sunset times (Open-Meteo has daily sunrise/sunset)."
- "Turn the screen background blue when it will rain in the next 3 hours."
- "Let me search a city by name using Open-Meteo's geocoding API instead of typing lat/lon."
- "Dim the backlight at night using the is_day field."
