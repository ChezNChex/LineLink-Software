#!/usr/bin/env python3
"""Tests for the gateway. Run with: python3 -m unittest discover -s server/gateway"""

import json
import os
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from http.server import ThreadingHTTPServer

import gateway

MASTER_TOKEN = "device-master-0123456789"
ADMIN_TOKEN = "admin-token-0123456789"


def report(**extra):
    device_id = extra.get("id", "sign-01")
    body = {
        "id": device_id, "tok": gateway.device_token(MASTER_TOKEN, device_id), "fw": "3.0.0", "ts": 1795027457, "boot": 1,
        "wake": 7, "rst": "deepsleep", "awake_ms": 6200, "last_awake_ms": 7100,
        "sleep_s": 600, "sleep_why": "far", "radio_off": 0, "report_every": 1, "in_service": 1, "fetch_ok": 1, "http": 200,
        "fetch_ms": 2100, "reg_ms": 300, "n": 9, "route": "21", "eta": 17, "fails": 0,
        "wdt": 0, "missed": 0, "rsrp": -97, "rsrq10": -110, "mv": 3950, "psm": 1,
        "sd_ok": 1, "log_drop": 0, "heap": 250000, "cfg_v": 0, "ack": 0, "ev": "", "end": 1,
    }
    body.update(extra)
    return body


class StoreTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.store = gateway.Store(os.path.join(self.tmp.name, "test.db"))

    def tearDown(self):
        self.store.db.close()
        self.tmp.cleanup()

    def test_first_report_registers_device(self):
        answer = self.store.telemetry("sign-01", report(), now=1000)
        self.assertEqual(answer, {"ok": 1, "cfg_v": 0})
        devices = self.store.devices()
        self.assertEqual(len(devices), 1)
        self.assertEqual(devices[0]["last"]["rsrp"], -97)
        self.assertEqual(devices[0]["last"]["route"], "21")
        self.assertEqual(devices[0]["config"], gateway.default_config())

    def test_events_are_split(self):
        self.store.telemetry("sign-01", report(ev="boot:poweron; fail:no-network; "), now=1000)
        events = self.store.device("sign-01")["events"]
        self.assertEqual(sorted(e["message"] for e in events), ["boot:poweron", "fail:no-network"])

    def test_config_round_trip(self):
        self.store.telemetry("sign-01", report(), now=1000)
        result = self.store.set_config("sign-01", {"poll_far_s": 900, "stop_id": 12})
        self.assertEqual(result["cfg_version"], 1)

        # The sign still reports version 0, so it gets the full configuration.
        answer = self.store.telemetry("sign-01", report(), now=1100)
        self.assertEqual(answer["cfg_v"], 1)
        self.assertEqual(answer["cfg"]["poll_far_s"], 900)
        self.assertEqual(answer["cfg"]["stop_id"], 12)
        self.assertEqual(answer["cfg"]["poll_near_s"], 120)

        # Once it reports the new version nothing more is sent.
        answer = self.store.telemetry("sign-01", report(cfg_v=1), now=1200)
        self.assertEqual(answer, {"ok": 1, "cfg_v": 1})

        # A second change keeps the first.
        result = self.store.set_config("sign-01", {"sunday_off": 0})
        self.assertEqual(result["cfg_version"], 2)
        self.assertEqual(result["config"]["poll_far_s"], 900)

    def test_new_database_leaves_configured_signs_alone(self):
        # The database was recreated; the sign still runs settings version 5
        # and remembers command 57. It must not be reset to defaults.
        answer = self.store.telemetry("sign-01", report(cfg_v=5, ack=57), now=1000)
        self.assertEqual(answer, {"ok": 1, "cfg_v": 5})

        # A later change still reaches it, as do new commands.
        self.assertEqual(self.store.set_config("sign-01", {"stop_id": 3})["cfg_version"], 1)
        command = self.store.add_command("sign-01", "logs", now=gateway.COMMAND_ID_EPOCH + 500)
        self.assertGreater(command["id"], 57)
        answer = self.store.telemetry("sign-01", report(cfg_v=5, ack=57),
                                      now=gateway.COMMAND_ID_EPOCH + 600)
        self.assertEqual(answer["cfg_v"], 1)
        self.assertEqual(answer["cfg"]["stop_id"], 3)
        self.assertEqual(answer["cmd_id"], command["id"])

    def test_version_differs_from_what_the_sign_runs(self):
        self.store.telemetry("sign-01", report(cfg_v=1), now=1000)
        self.assertEqual(self.store.set_config("sign-01", {"stop_id": 3})["cfg_version"], 2)

    def test_sign_cannot_push_versions_out_of_range(self):
        # The firmware cannot parse integers of more than nine digits.
        self.store.telemetry("sign-01", report(cfg_v=2 ** 32 - 1, ack=2 ** 32 - 1), now=1000)
        result = self.store.set_config("sign-01", {"stop_id": 3})
        self.assertLessEqual(result["cfg_version"], gateway.MAX_WIRE_INT)
        answer = self.store.telemetry("sign-01", report(cfg_v=2 ** 32 - 1), now=1100)
        self.assertLessEqual(answer["cfg_v"], gateway.MAX_WIRE_INT)
        self.assertIn("cfg", answer)

    def test_answer_is_parseable_by_the_firmware(self):
        self.store.telemetry("sign-01", report(), now=1000)
        self.store.set_config("sign-01", {"stop_id": 3})
        self.store.add_command("sign-01", "reboot", now=1000)
        answer = self.store.telemetry("sign-01", report(), now=1100)
        # miniJson finds keys anywhere in the document: they must be unique.
        keys = list(answer) + list(answer["cfg"])
        self.assertEqual(len(keys), len(set(keys)))
        for value in list(answer["cfg"].values()) + [answer["cfg_v"], answer["cmd_id"]]:
            self.assertLessEqual(abs(value), gateway.MAX_WIRE_INT)

    def test_stored_config_is_range_checked(self):
        self.store.telemetry("sign-01", report(), now=1000)
        self.store.db.execute(
            "UPDATE devices SET cfg_version = 1, cfg_json = ? WHERE device_id = 'sign-01'",
            ('{"poll_near_s": 1, "sunday_off": true, "stop_id": 77}',))
        config = self.store.telemetry("sign-01", report(), now=1100)["cfg"]
        self.assertEqual((config["poll_near_s"], config["sunday_off"], config["stop_id"]),
                         (120, 1, 77))

    def test_device_and_event_limits(self):
        store = gateway.Store(os.path.join(self.tmp.name, "limit.db"), max_devices=2)
        store.telemetry("a", report(id="a", ev="; ".join("e%d" % i for i in range(100))), now=1)
        store.telemetry("b", report(id="b"), now=1)
        with self.assertRaises(gateway.ApiError) as refused:
            store.telemetry("c", report(id="c"), now=1)
        self.assertEqual(refused.exception.status, 403)
        store.telemetry("a", report(id="a"), now=2)  # Known signs keep working.
        count = store.db.execute("SELECT COUNT(*) FROM events").fetchone()[0]
        self.assertEqual(count, gateway.MAX_EVENTS_PER_REPORT)
        store.db.close()

    def test_pending_commands_of_a_silent_sign_expire(self):
        self.store.telemetry("sign-01", report(), now=1000)
        for _ in range(gateway.MAX_PENDING_COMMANDS):
            self.store.add_command("sign-01", "logs", now=1000)
        fresh = self.store.add_command("sign-01", "logs", now=1000 + gateway.COMMAND_TTL_S + 1)
        states = [c["status"] for c in self.store.device("sign-01")["commands"]]
        self.assertEqual(states.count("expired"), gateway.MAX_PENDING_COMMANDS)
        self.assertEqual(fresh["status"], "pending")

    def test_version_wraps_within_what_the_firmware_parses(self):
        self.store.telemetry("sign-01", report(cfg_v=1), now=1000)
        self.store.db.execute("UPDATE devices SET cfg_version = ?", (gateway.MAX_WIRE_INT,))
        # The next version would be 1, which the sign already reports: skip it.
        self.assertEqual(self.store.set_config("sign-01", {"stop_id": 3})["cfg_version"], 2)

    def test_command_ids_are_time_based_unique_and_short(self):
        now = int(__import__("time").time())
        self.store.telemetry("sign-01", report(), now=now)
        self.store.telemetry("sign-02", report(id="sign-02"), now=now)
        ids = [self.store.add_command(device, "logs", now=now)["id"]
               for device in ("sign-01", "sign-02", "sign-01")]
        self.assertEqual(len(set(ids)), 3)
        self.assertEqual(ids[0], now - gateway.COMMAND_ID_EPOCH)
        self.assertTrue(all(0 < i <= gateway.MAX_WIRE_INT for i in ids))
        # A clock that jumps back still gives increasing ids.
        self.assertGreater(self.store.add_command("sign-02", "logs", now=now - 5000)["id"], ids[-1])

    def test_logs_are_capped_per_sign(self):
        self.store.telemetry("sign-01", report(), now=1000)
        for i in range(gateway.MAX_LOG_ROWS_PER_DEVICE + 5):
            self.store.log_chunk("sign-01", {"off": i, "text": "x" * 5000}, now=1000)
        rows = self.store.db.execute("SELECT COUNT(*), MAX(LENGTH(text)) FROM logs").fetchone()
        self.assertEqual(tuple(rows), (gateway.MAX_LOG_ROWS_PER_DEVICE, 4096))

    def test_new_columns_and_missing_sd_state(self):
        body = report(radio_off=1, report_every=3)
        del body["sd_ok"]
        self.store.telemetry("sign-01", body, now=1000)
        last = self.store.devices()[0]["last"]
        self.assertEqual((last["radio_off"], last["report_every"], last["sd_ok"]), (1, 3, None))

    def test_charger_fields_commands_and_setting(self):
        body = report(chg=1, chg_ma=1000, chg_alarm=2, chg_hold=0, chg_rst=1, vbat=3912, ibat=-85,
                      vin=0, iin=0, vsys=3900, tdie=31, chg_st=256, tbat=-25)
        self.store.telemetry("sign-01", body, now=1000)
        last = self.store.devices()[0]["last"]
        self.assertEqual((last["vbat"], last["ibat"], last["chg_alarm"], last["tbat"]),
                         (3912, -85, 2, -25))
        # A sign without a charger reports none of the fields.
        self.store.telemetry("sign-01", report(), now=1100)
        self.assertIsNone(self.store.devices()[0]["last"]["vbat"])
        for cmd in ("chg_stop", "chg_resume"):
            self.assertEqual(self.store.add_command("sign-01", cmd, now=2000)["cmd"], cmd)
        self.assertEqual(self.store.set_config("sign-01", {"charge_ma": 1500})["config"]["charge_ma"], 1500)
        with self.assertRaises(gateway.ApiError):
            self.store.set_config("sign-01", {"charge_ma": 8000})

    def test_charger_columns_are_added_to_an_old_database(self):
        self.store.db.execute("ALTER TABLE telemetry DROP COLUMN vbat")
        path = self.store.db.execute("PRAGMA database_list").fetchone()[2]
        if path:
            self.store.db.close()
            self.store = gateway.Store(path)
            self.store.telemetry("sign-01", report(chg=1, vbat=4000), now=1000)
            self.assertEqual(self.store.devices()[0]["last"]["vbat"], 4000)

    def test_gps_fix_is_stored_and_off_by_default(self):
        self.store.telemetry("sign-01", report(lat=37689400, lon=-97336100, gps_acc=12,
                                               gps_ts=900, gps_ttf=41, gps_sats=9), now=1000)
        last = self.store.devices()[0]["last"]
        self.assertEqual((last["lat"], last["lon"], last["gps_acc"]), (37689400, -97336100, 12))
        self.assertEqual(gateway.default_config()["gps_every_h"], 0)
        self.assertEqual(self.store.add_command("sign-01", "locate", now=2000)["cmd"], "locate")

    def test_rate_limiter(self):
        limiter = gateway.RateLimiter(burst=3, refill_s=10)
        self.assertEqual([limiter.allow("a", now=0) for _ in range(4)], [True, True, True, False])
        self.assertTrue(limiter.allow("b", now=0))       # Other signs are unaffected.
        self.assertFalse(limiter.allow("a", now=5))
        self.assertTrue(limiter.allow("a", now=20))

    def test_config_validation(self):
        self.store.telemetry("sign-01", report(), now=1000)
        for bad in ({"poll_near_s": 5}, {"nope": 1}, {"stop_id": "411"}, {"stop_id": True},
                    {"stop_id": 1.5}, {"eta_near_min": 30, "eta_far_min": 10}, [1, 2]):
            with self.assertRaises(gateway.ApiError):
                self.store.set_config("sign-01", bad)
        with self.assertRaises(gateway.ApiError):
            self.store.set_config("missing", {"stop_id": 1})

    def test_command_lifecycle(self):
        self.store.telemetry("sign-01", report(), now=1000)
        command = self.store.add_command("sign-01", "reboot", now=1000)

        answer = self.store.telemetry("sign-01", report(), now=1100)
        self.assertEqual((answer["cmd"], answer["cmd_id"]), ("reboot", command["id"]))

        # Not acknowledged yet (the answer may have been lost): sent again.
        answer = self.store.telemetry("sign-01", report(), now=1200)
        self.assertEqual(answer["cmd_id"], command["id"])

        # Acknowledged: never sent again.
        answer = self.store.telemetry("sign-01", report(ack=command["id"]), now=1300)
        self.assertNotIn("cmd", answer)
        self.assertEqual(self.store.device("sign-01")["commands"][0]["status"], "acked")

    def test_commands_are_delivered_in_order(self):
        self.store.telemetry("sign-01", report(), now=1000)
        first = self.store.add_command("sign-01", "logs", now=1000)
        second = self.store.add_command("sign-01", "reboot", now=1000)
        answer = self.store.telemetry("sign-01", report(), now=1100)
        self.assertEqual(answer["cmd_id"], first["id"])
        answer = self.store.telemetry("sign-01", report(ack=first["id"]), now=1200)
        self.assertEqual(answer["cmd_id"], second["id"])

    def test_commands_expire_and_are_limited(self):
        self.store.telemetry("sign-01", report(), now=1000)
        self.store.add_command("sign-01", "reboot", now=1000)
        answer = self.store.telemetry("sign-01", report(), now=1000 + gateway.COMMAND_TTL_S + 1)
        self.assertNotIn("cmd", answer)

        for _ in range(gateway.MAX_PENDING_COMMANDS):
            self.store.add_command("sign-01", "logs")
        with self.assertRaises(gateway.ApiError):
            self.store.add_command("sign-01", "logs")
        with self.assertRaises(gateway.ApiError):
            self.store.add_command("sign-01", "format-everything")

    def test_commands_do_not_leak_between_devices(self):
        self.store.telemetry("sign-01", report(), now=1000)
        self.store.telemetry("sign-02", report(id="sign-02"), now=1000)
        self.store.add_command("sign-02", "reboot", now=1000)
        self.assertNotIn("cmd", self.store.telemetry("sign-01", report(), now=1100))

    def test_garbage_fields_are_stored_as_null(self):
        self.store.telemetry("sign-01", report(rsrp="strong", eta=None, heap=2 ** 40,
                                               route=12, mv=True), now=1000)
        last = self.store.devices()[0]["last"]
        for key in ("rsrp", "eta", "heap", "route", "mv"):
            self.assertIsNone(last[key], key)

    def test_log_upload(self):
        self.store.telemetry("sign-01", report(), now=1000)
        self.store.log_chunk("sign-01", {"cmd_id": 3, "off": 0, "text": "line one\n"}, now=1001)
        self.store.log_chunk("sign-01", {"cmd_id": 3, "off": 9, "text": "line two\n"}, now=1002)
        text = "".join(chunk["text"] for chunk in self.store.logs("sign-01", 10))
        self.assertEqual(text, "line one\nline two\n")
        with self.assertRaises(gateway.ApiError):
            self.store.log_chunk("sign-01", {"off": 0})
        with self.assertRaises(gateway.ApiError):
            self.store.log_chunk("ghost", {"text": "x"})

    def test_old_data_is_pruned(self):
        store = gateway.Store(os.path.join(self.tmp.name, "prune.db"), retention_days=1)
        store.telemetry("sign-01", report(), now=1000)
        store.telemetry("sign-01", report(), now=1000 + 2 * 86400)
        count = store.db.execute("SELECT COUNT(*) FROM telemetry").fetchone()[0]
        self.assertEqual(count, 1)
        store.db.close()


class HttpTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.store = gateway.Store(os.path.join(cls.tmp.name, "http.db"))
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "admin.html"), "rb") as f:
            cls.page = f.read()
        handler = gateway.make_handler(cls.store, MASTER_TOKEN, ADMIN_TOKEN,
                                       "http://localhost:3000", cls.page)
        cls.server = gateway.GatewayServer(("127.0.0.1", 0), handler)
        cls.base = "http://127.0.0.1:%d" % cls.server.server_address[1]
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.store.db.close()
        cls.tmp.cleanup()

    def call(self, method, path, body=None, token=None, raw=None):
        data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
        request = urllib.request.Request(self.base + path, data=data, method=method)
        if data is not None:
            request.add_header("Content-Type", "application/json")
        if token:
            request.add_header("Authorization", "Bearer " + token)
        try:
            with urllib.request.urlopen(request, timeout=10) as response:
                return response.status, response.read(), response.headers
        except urllib.error.HTTPError as error:
            return error.code, error.read(), error.headers

    def test_telemetry_and_auth(self):
        status, body, headers = self.call("POST", "/api/v1/telemetry", report())
        self.assertEqual(status, 200)
        self.assertEqual(json.loads(body), {"ok": 1, "cfg_v": 0})
        # The modem needs Content-Length to hand the body to the firmware.
        self.assertEqual(int(headers["Content-Length"]), len(body))

        status, _, _ = self.call("POST", "/api/v1/telemetry", report(tok="wrong"))
        self.assertEqual(status, 401)
        status, _, _ = self.call("POST", "/api/v1/telemetry", report(tok=None))
        self.assertEqual(status, 401)
        status, _, _ = self.call("POST", "/api/v1/telemetry", report(id="../etc"))
        self.assertEqual(status, 400)
        status, _, _ = self.call("POST", "/api/v1/telemetry", report(id="sign-01\n"))
        self.assertEqual(status, 400)
        # One sign's token is useless for another sign, as is the master secret.
        other = gateway.device_token(MASTER_TOKEN, "sign-02")
        status, _, _ = self.call("POST", "/api/v1/telemetry", report(tok=other))
        self.assertEqual(status, 401)
        status, _, _ = self.call("POST", "/api/v1/telemetry", report(tok=MASTER_TOKEN))
        self.assertEqual(status, 401)
        status, _, _ = self.call("POST", "/api/v1/telemetry", report(tok=ADMIN_TOKEN))
        self.assertEqual(status, 401)
        status, _, _ = self.call("POST", "/api/v1/telemetry",
                                 raw=b'{"id":"sign-01","tok":"\\ud800"}')
        self.assertEqual(status, 401)
        status, _, _ = self.call("POST", "/api/v1/log", report(tok="wrong", text="x"))
        self.assertEqual(status, 401)
        status, _, _ = self.call("POST", "/api/v1/telemetry", raw=b"{not json")
        self.assertEqual(status, 400)
        status, _, _ = self.call("POST", "/api/v1/telemetry", raw=b"[1]")
        self.assertEqual(status, 400)
        status, _, _ = self.call("POST", "/api/v1/telemetry", raw=b"x" * (gateway.MAX_BODY + 1))
        self.assertEqual(status, 413)

    def test_management_requires_admin_token(self):
        self.call("POST", "/api/v1/telemetry", report())
        for token in (None, "nope", MASTER_TOKEN, gateway.device_token(MASTER_TOKEN, "sign-01")):
            status, _, _ = self.call("GET", "/api/v1/devices", token=token)
            self.assertEqual(status, 401)
            status, _, _ = self.call("PUT", "/api/v1/devices/sign-01/config",
                                     {"stop_id": 5}, token=token)
            self.assertEqual(status, 401)
            status, _, _ = self.call("POST", "/api/v1/devices/sign-01/commands",
                                     {"cmd": "reboot"}, token=token)
            self.assertEqual(status, 401)

    def test_management_flow(self):
        self.call("POST", "/api/v1/telemetry", report(id="sign-09"))

        status, body, _ = self.call("PUT", "/api/v1/devices/sign-09/config",
                                    {"poll_mid_s": 240}, token=ADMIN_TOKEN)
        self.assertEqual(status, 200)
        self.assertEqual(json.loads(body)["config"]["poll_mid_s"], 240)

        status, body, _ = self.call("PUT", "/api/v1/devices/sign-09/config",
                                    {"poll_mid_s": 1}, token=ADMIN_TOKEN)
        self.assertEqual(status, 400)

        status, body, _ = self.call("POST", "/api/v1/devices/sign-09/commands",
                                    {"cmd": "logs"}, token=ADMIN_TOKEN)
        self.assertEqual(status, 201)

        status, body, _ = self.call("POST", "/api/v1/telemetry", report(id="sign-09"))
        answer = json.loads(body)
        self.assertEqual(answer["cmd"], "logs")
        self.assertEqual(answer["cfg"]["poll_mid_s"], 240)
        self.assertLess(len(body), 1024)  # Must fit the sign's receive path comfortably.

        status, body, _ = self.call("GET", "/api/v1/devices/sign-09", token=ADMIN_TOKEN)
        self.assertEqual(status, 200)
        self.assertEqual(json.loads(body)["cfg_version"], 1)

        status, _, _ = self.call("GET", "/api/v1/devices/unknown", token=ADMIN_TOKEN)
        self.assertEqual(status, 404)
        status, _, _ = self.call("GET", "/api/v1/devices/sign-09/logs?limit=abc", token=ADMIN_TOKEN)
        self.assertEqual(status, 400)

    def test_pages(self):
        status, body, headers = self.call("GET", "/admin")
        self.assertEqual(status, 200)
        self.assertEqual(body, self.page)
        # The page relies on inline script and style, which the policy must allow.
        self.assertIn("script-src 'unsafe-inline'", headers["Content-Security-Policy"])
        self.assertEqual(self.call("GET", "/admin/")[0], 404)
        self.assertIn("frame-ancestors 'self' http://localhost:3000",
                      headers["Content-Security-Policy"])
        self.assertEqual(self.call("GET", "/healthz")[0], 200)
        self.assertEqual(self.call("GET", "/nothing")[0], 404)
        self.assertEqual(self.call("GET", "/api/v1/telemetry")[0], 404)

    def test_a_flooding_sign_is_slowed_down_alone(self):
        statuses = [self.call("POST", "/api/v1/telemetry", report(id="flood"))[0]
                    for _ in range(gateway.RATE_BURST + 3)]
        self.assertEqual(statuses.count(200), gateway.RATE_BURST)
        self.assertEqual(statuses[-1], 429)
        self.assertEqual(self.call("POST", "/api/v1/telemetry", report(id="calm"))[0], 200)

    def test_slow_body_is_cut_off(self):
        import socket
        old = gateway.REQUEST_DEADLINE_S
        gateway.REQUEST_DEADLINE_S = 1
        try:
            host, port = self.server.server_address
            with socket.create_connection((host, port), timeout=10) as sock:
                sock.sendall(b"POST /api/v1/telemetry HTTP/1.1\r\nHost: x\r\n"
                             b"Content-Length: 100\r\n\r\n{")
                answer = sock.recv(200)
            self.assertIn(b" 408 ", answer.split(b"\r\n")[0])
        finally:
            gateway.REQUEST_DEADLINE_S = old
        self.assertEqual(self.call("GET", "/healthz")[0], 200)


if __name__ == "__main__":
    unittest.main()
