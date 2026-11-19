#!/usr/bin/env python3
"""Pretend to be a sign, to try the gateway and dashboard without hardware.

    python3 server/tools/simulate_sign.py --url http://localhost:8080 --token <token of sim-01>

Get the token with
`LINELINK_DEVICE_TOKEN=<value from .env> python3 server/gateway/gateway.py token sim-01`.

Sends one report every --interval seconds and prints what the gateway answers,
applying configuration and acknowledging commands like the firmware does.
"""

import argparse
import json
import random
import time
import urllib.request


def post(url, body):
    request = urllib.request.Request(
        url, data=json.dumps(body).encode(), headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=15) as response:
        return json.loads(response.read().decode())


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--url", default="http://localhost:8080")
    parser.add_argument("--token", required=True, help="token of this device id, from `gateway.py token <id>`")
    parser.add_argument("--id", default="sim-01", help="device id to report as")
    parser.add_argument("--interval", type=float, default=5.0, help="seconds between reports")
    parser.add_argument("--count", type=int, default=0, help="stop after N reports (0 = forever)")
    args = parser.parse_args()

    cfg_v, ack, wake, events = 0, 0, 0, "boot:poweron; "
    while args.count == 0 or wake < args.count:
        wake += 1
        ok = random.random() > 0.05
        eta = random.randint(0, 40) if ok else -1
        body = {
            "id": args.id, "tok": args.token, "fw": "sim", "ts": int(time.time()), "boot": 1,
            "wake": wake, "rst": "deepsleep", "awake_ms": random.randint(4000, 9000),
            "last_awake_ms": random.randint(5000, 10000),
            "sleep_s": 600 if eta >= 15 else 180 if eta >= 10 else 120 if eta >= 0 else 60,
            "sleep_why": "far" if eta >= 15 else "mid" if eta >= 10 else "near" if eta >= 0 else "retry",
            "radio_off": 0, "report_every": 1, "in_service": 1, "fetch_ok": int(ok), "http": 200 if ok else 0,
            "fetch_ms": random.randint(1500, 4000), "reg_ms": random.randint(100, 600),
            "n": 9 if ok else 0, "route": "21" if ok else "", "eta": eta,
            "fails": 0 if ok else 1, "wdt": 0, "missed": 0,
            "rsrp": random.randint(-112, -88), "rsrq10": random.randint(-150, -80),
            "mv": random.randint(3700, 4100), "psm": 1, "sd_ok": 1, "log_drop": 0,
            "chg": 1, "chg_ma": 1000, "chg_alarm": 0, "chg_hold": 0, "chg_rst": 1,
            "vbat": random.randint(3700, 4150), "ibat": random.randint(-120, 900),
            "vin": random.randint(0, 14000), "iin": random.randint(0, 400),
            "vsys": random.randint(3700, 4300), "tdie": random.randint(20, 40), "chg_st": 64,
            "tbat": random.randint(150, 300),
            "heap": 250000, "cfg_v": cfg_v, "ack": ack, "ev": events, "end": 1,
        }
        if wake % 20 == 1:
            body.update({"lat": 37689400 + random.randint(-80, 80), "lon": -97336100 + random.randint(-80, 80),
                         "gps_acc": random.randint(5, 40), "gps_ts": int(time.time()) - 200,
                         "gps_ttf": random.randint(20, 90), "gps_sats": random.randint(5, 12)})
        answer = post(args.url + "/api/v1/telemetry", body)
        events = ""
        print("report %d -> %s" % (wake, json.dumps(answer)))

        if answer.get("cfg_v") != cfg_v:
            cfg_v = answer["cfg_v"]
            events += "cfg:v%d; " % cfg_v
        if answer.get("cmd_id", 0) not in (0, ack):
            ack = answer["cmd_id"]
            events += "cmd:%s; " % answer["cmd"]
            if answer["cmd"] == "logs":
                post(args.url + "/api/v1/log", {
                    "id": args.id, "tok": args.token, "cmd_id": ack, "off": 0,
                    "text": "=== simulated log ===\nI (120) main: Sleeping 600 s (far)\n"})

        time.sleep(args.interval)


if __name__ == "__main__":
    main()
