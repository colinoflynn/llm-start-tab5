#!/usr/bin/env python3
"""Send a status board configuration to the Tab5 (standard library only).

    python push_config.py 192.168.1.50 my_board.json   # send and save it on the Tab5
    python push_config.py 192.168.1.50 --get           # print the config in use (header values hidden)
    python push_config.py 192.168.1.50 --tiles         # print the current tile values
    python push_config.py 192.168.1.50 --reset         # back to the built-in default

The Tab5 must be showing the Status Board demo and be on the same network.
"""
import json
import sys
import urllib.error
import urllib.request


def call(method, url, body=None):
    req = urllib.request.Request(url, data=body, method=method,
                                 headers={"Content-Type": "application/json"} if body else {})
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return json.load(r)
    except urllib.error.HTTPError as e:      # the Tab5 explains what is wrong, e.g. a missing "url"
        return json.load(e)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    base = "http://" + sys.argv[1]
    arg = sys.argv[2]
    if arg == "--get":
        print(json.dumps(call("GET", base + "/config"), indent=2))
    elif arg == "--tiles":
        for t in call("GET", base + "/api/tiles"):
            flags = " (error)" if t["error"] else " (stale)" if t["stale"] else ""
            age = f'{t["age_s"]:.0f} s ago' if t["age_s"] >= 0 else "no value yet"
            print(f'{t["title"]:<20} {t["text"]:<24} {t["color"]}  {age}{flags}')
    elif arg == "--reset":
        print(call("DELETE", base + "/config"))
    else:
        with open(arg, "rb") as f:
            data = f.read()
        json.loads(data)                      # fail here, with a line number, if the file is not JSON
        print(call("POST", base + "/config", data))


if __name__ == "__main__":
    main()
