# Status Board

*🤖WARNING🤖: This file LLM generated and may read oddly. Will eventually be human-edited
for that real-life touch and typos.*

**What it shows:** a wall display for the things you watch: a grid of tiles, each one
fed by a web API, an HTTP health check, an MQTT topic or the Tab5 itself, coloured by
rules you write in a JSON file. Tap a tile for details; a tile can also have a
**webhook**: a button that sends an HTTP POST (with a JSON body) and shows the reply.

Out of the box it shows: GitHub's public status, the temperature in Halifax, Nova Scotia (Open-Meteo),
an "is the internet there" check, the Tab5's uptime, free memory and Wi-Fi signal, and two
MQTT tiles on the public test broker `test.mosquitto.org` (the Tab5 publishes its own
uptime there every 30 s and shows it coming back; the other tile waits for your messages).
All refresh politely (every 1 to 15 minutes for internet services).

## The configuration file

```json
{
  "mqtt": { "broker": "mqtt://test.mosquitto.org:1883",
            "heartbeat_topic": "tab5-starter/{id}/uptime", "heartbeat_every": 30 },
  "tiles": [
    { "title": "GitHub", "type": "json",
      "url": "https://www.githubstatus.com/api/v2/status.json",
      "path": "status.indicator", "every": 300,
      "rules": [ { "eq": "none", "color": "green", "text": "All good" },
                 { "color": "red", "text": "{value}" } ],
      "webhook": { "url": "https://httpbin.org/post",
                   "body": { "tile": "{title}", "value": "{value}" } } }
  ]
}
```

The full default is `default_config.json`. Tile fields:

| Field | Meaning |
| --- | --- |
| `title` | shown on the tile |
| `type` | `json` (GET a URL, pick a field), `http` (GET a URL, the value is the HTTP status code), `mqtt` (last message on a topic), `board` (the Tab5 itself) |
| `url` | for `json` and `http` (http:// or https://) |
| `headers` | optional, e.g. `{"Authorization": "Bearer ..."}` |
| `path` | for `json` (and optionally `mqtt` with JSON messages): which field, e.g. `status.indicator`, `workflow_runs[0].conclusion`, `daily.temperature_2m_max.0` |
| `topic` | for `mqtt` |
| `field` | for `board`: `uptime`, `free_internal_kb`, `free_psram_mb`, `rssi`, `ip` |
| `every` | seconds between refreshes (at least 10 for network tiles; default 300) |
| `stale` | seconds after which the value counts as old and the tile turns grey (default 3 x `every`; for MQTT 0 = never) |
| `unit` | text added after the value, e.g. `" °C"` |
| `rules` | list, first match wins. Conditions: `eq`, `ne` (text or number), `lt`, `le`, `gt`, `ge` (numbers), `contains` (text); no condition = always. Result: `color` (`green`, `yellow`, `orange`, `red`, `blue`, `purple`, `grey` or `#rrggbb`) and optional `text` (`{value}` is replaced) |
| `webhook` | `url`, optional `method` (default POST), `headers`, `body` (any JSON; `{title}`, `{value}`, `{id}` are replaced) |

`{id}` anywhere in a URL or topic becomes this Tab5's short id (from its MAC address), so
two boards on the public broker do not mix up their topics. A tile with a failed request
turns dark red and says why (bottom line, and in full when you tap it).

## Changing the configuration

The Tab5 looks for its configuration here, first found wins:

1. `/storage/status_board.json` on the Tab5's internal flash: what you send with POST (below),
   or copy with `python tools/files.py` if that tool is in your repo;
2. `status_board.json` in the top folder of a microSD card;
3. the built-in `default_config.json`.

The screen's top line says which one is in use and the address to send to.
Send a new one from your PC (same network; replace the address with the one on the screen):

```sh
curl -X POST --data-binary @my_board.local.json http://192.168.1.50/config   # send + save
curl http://192.168.1.50/config                                              # what is in use (header values shown as ***)
curl http://192.168.1.50/api/tiles                                           # current values, as JSON
curl -X DELETE http://192.168.1.50/config                                    # back to the default
```

or with the small Python script in this folder (standard library only):

```sh
python push_config.py 192.168.1.50 my_board.local.json
python push_config.py 192.168.1.50 --tiles
```

If something in the file is wrong the Tab5 answers with what (e.g. `tile 2 needs a "url"`)
and keeps the old configuration.

## Pointing a tile at your CI pipeline

GitHub Actions example (see `example_ci.local.json.example`):

1. Make a fine-grained token on GitHub (Settings, Developer settings, Personal access tokens)
   with read access to "Actions" for your repository (and write access if you want the
   webhook to start a run).
2. Copy `example_ci.local.json.example` to `my_board.local.json`, put in your OWNER, REPO,
   workflow file name and token. Files ending in `.local.json` are ignored by git (see
   `.gitignore` here), so the token stays on your PC and on the Tab5, never in the repo.
3. `python push_config.py <tab5-address> my_board.local.json`.

The tile reads `workflow_runs[0].conclusion` of the newest run: `success` is green, `null`
means still running (yellow), anything else (`failure`, `cancelled`) red. Its webhook
starts the workflow again (`workflow_dispatch`; your workflow needs that trigger).
Any other CI with a JSON API works the same way: find the URL in its API docs, open it in a
browser or with curl, find the field you care about, write its path.

## MQTT: try it from your PC

The default board subscribes to `tab5-starter/<id>/message` (the exact topic is in the
tile's details). With the Mosquitto tools installed:

```sh
mosquitto_pub -h test.mosquitto.org -t tab5-starter/<id>/message -m "deploy ok"     # green
mosquitto_pub -h test.mosquitto.org -t tab5-starter/<id>/message -m "deploy failed" # red
```

`test.mosquitto.org` is a public test server: anyone can read and write any topic there.
Use your own broker (field `broker`, plus `username`/`password`, `mqtts://` for TLS) for anything real.

## What to try
- Tap the GitHub tile, then "Send webhook": the reply from httpbin.org (which echoes what it got) appears.
- Send a message to the MQTT tile from your PC (above) and watch the colour change.
- Change a rule (e.g. Free RAM red below 200 KB) and POST the file again.

## Hardware used
Screen and touch, Wi-Fi, internal flash (`/storage`) and optionally the microSD card.

## Testing without touching the board
Remote command `board` (via `python tools/tab5.py board ...`):

| Command | What it does |
| --- | --- |
| `board` | list every tile: value, shown text, colour, error/stale |
| `board fire N` | send tile N's webhook (counting from 0) |
| `board hook` | the result of the last webhook |
| `board reload` | read the configuration again |

Plus the HTTP endpoints above from a PC, and `tools/touch.py` taps on a tile to open its details.

## Ideas to ask your Claude for next
- "Add a tile type that shows the last 20 values of a JSON field as a small line chart."
- "Beep (speaker) when any tile turns red."
- "Add a `post` tile type that POSTs a GraphQL query and picks a field from the answer."
- "Show a full-screen red alert when my CI tile fails, until I tap it."
- "Let my GitHub Actions workflow publish its result to MQTT instead of being polled."
