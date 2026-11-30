# What leaves the Tab5 (network use, in plain words)

The tour firmware talks to the internet only over the Wi-Fi network you give it,
and only for the things below. Nothing is sent to the authors of this repo, and
there is no analytics. If you never enter a Wi-Fi network, nothing leaves the
board at all.

"Public service" means a server run by someone else that anybody can use. What
you send there can be seen by that operator, and for the test services marked
*public* below, by **anybody** who knows the address or topic.

## Always, as soon as Wi-Fi is connected

| What | Where | Why | Change it |
|---|---|---|---|
| time request (NTP) | `pool.ntp.org` | set the clock | `common/tab5_wifi/src/wifi.c` (`sntp_start`) |
| the board's name `tab5` (DHCP host name) | your own router | get an address | `wifi.c` (`esp_netif_set_hostname`) |

## Only while a demo is open (or after you set something up)

| Demo | What is sent | Where (default) | Notes / change it |
|---|---|---|---|
| Weather | the place's latitude/longitude (default Halifax, Nova Scotia) | `api.open-meteo.com` (HTTPS) | free, no key; every 15 min while open. `weather LAT LON` |
| Status Board | requests for each tile's URL | `www.githubstatus.com`, `api.open-meteo.com`, `connectivitycheck.gstatic.com` (HTTP) | tiles are set in `demos/status_board/default_config.json` or your own config |
| Status Board | **webhook**: a small JSON (`"from": "tab5 <id>"`, tile title, value) when the GitHub tile changes colour | `httpbin.org/post` (*public test service*, it echoes the request back) | remove the `"webhook"` block in the config |
| Status Board | **MQTT**: the board's uptime every 30 s on topic `tab5-starter/<id>/uptime`; listens on `tab5-starter/<id>/message` | `test.mosquitto.org:1883`, unencrypted (*public*: anyone can read and write these topics) | `<id>` is derived from the board's MAC address. Set your own broker in the config |
| Code Scanner | the barcode number of a scanned product (not QR codes) | `world.openfoodfacts.org` (HTTPS) | only for product barcodes; `scan_lookup.c` |
| Photo Reader | the photo you took, and your question | `api.anthropic.com` with **your** API key (Claude API, paid per use) | only when you set a key; or use the local helper on your own computer instead (nothing leaves your network) |
| Motion Alarm | a short text ("motion 12 % at 14:03") to the webhook you set | nowhere by default | e.g. `ntfy.sh/<topic>` (*public*: pick an unguessable topic), Discord, Slack, your own server |
| AI Detect | event text ("person appeared") to the webhook you set | nowhere by default | `detect webhook URL` |
| Web Remote | nothing: it *serves* a page on your local network (port 80, no password) | - | anyone on the same Wi-Fi can open it while the demo runs |
| Wi-Fi Clock, System Info | nothing beyond the clock above | - | System Info shows the board's MAC addresses on screen only |

## On your computer (not the Tab5)

- Building downloads ESP-IDF components from the Espressif Component Registry and,
  for Code Scanner, the zxing-cpp source from GitHub (checked by SHA-256).
- The tools in `tools/` talk to the board over USB only.

## Changing the defaults

To use your own services, edit the files named above (or the demo's README says
which remote command sets it), rebuild and flash. To turn the network off for a
build entirely, do not save a Wi-Fi network (`python tools/tab5.py wifi forget`).
