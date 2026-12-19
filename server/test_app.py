"""Local HTTP contract checks; no deployed server or firmware required."""

import http.client
import json
import os
import tempfile
import threading
import unittest
from http.server import ThreadingHTTPServer

import app


class ApiContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.old_db = app.DB_PATH
        app.DB_PATH = os.path.join(cls.tmp.name, "test.db")
        app.init_db()
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), app.Api)
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.thread.join()
        app.DB_PATH = cls.old_db
        cls.tmp.cleanup()

    def request(self, method, path, data=None, headers=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.server.server_port)
        body = json.dumps(data).encode() if data is not None else None
        h = dict(headers or {})
        if body is not None:
            h["Content-Type"] = "application/json"
        conn.request(method, path, body=body, headers=h)
        response = conn.getresponse()
        raw = response.read()
        status = response.status
        cookie = response.getheader("Set-Cookie")
        conn.close()
        return status, json.loads(raw) if raw else {}, cookie

    def test_climate_schedule_duration_and_ownership(self):
        t = app.now()
        with app.db_lock, app.db() as c:
            c.execute("INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                      ("schedule-owner", app.hash_password("test-password"), "owner", t))
            uid = c.execute("SELECT id FROM users WHERE username='schedule-owner'").fetchone()[0]
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      ("schedule-cookie", uid, t, t + 600))
            dev = c.execute("INSERT INTO devices(serial,login,device_token,owner_id,status,created_at) VALUES(?,?,?,?,?,?)",
                             ("schedule-board", "schedule-board", "schedule-token", uid, "active", t)).lastrowid
            other_dev = c.execute("INSERT INTO devices(serial,login,device_token,owner_id,status,created_at) VALUES(?,?,?,?,?,?)",
                                  ("schedule-board-2", "schedule-board-2", "schedule-token-2", uid, "active", t)).lastrowid
        auth = {"Cookie": "leaf_session=schedule-cookie"}
        for minutes in (0, 4, 61):
            status, _, _ = self.request("POST", "/api/sched", {
                "device": dev, "at": t + 3600, "minutes": minutes}, auth)
            self.assertEqual(status, 400)
        status, result, _ = self.request("POST", "/api/sched", {
            "device": dev, "at": t + 3600, "minutes": 15}, auth)
        self.assertEqual(status, 200)
        status, sched, _ = self.request("GET", "/api/sched", headers=auth)
        self.assertEqual(status, 200)
        self.assertTrue(any(x["id"] == result["id"] for x in sched["schedules"]))
        status, implicit, _ = self.request("POST", "/api/sched", {
            "at": t + 7200, "minutes": 20}, auth)
        self.assertEqual(status, 200)
        self.assertNotEqual(implicit["id"], result["id"])
        status, _, _ = self.request("POST", "/api/sched/cancel", {
            "device": other_dev, "id": result["id"]}, auth)
        self.assertEqual(status, 404)
        status, cancelled, _ = self.request("POST", "/api/sched/cancel", {
            "device": dev, "id": result["id"]}, auth)
        self.assertEqual(status, 200)
        self.assertTrue(cancelled["ok"])
        status, _, _ = self.request("POST", "/api/sched/cancel", {"id": result["id"]}, auth)
        self.assertEqual(status, 200)
        status, sched, _ = self.request("GET", "/api/sched", headers=auth)
        self.assertEqual(next(x for x in sched["schedules"] if x["id"] == result["id"])["status"], "cancelled")
        status, other_sched, _ = self.request("GET", f"/api/sched?device={other_dev}", headers=auth)
        self.assertEqual(status, 200)
        self.assertFalse(any(x["id"] == result["id"] for x in other_sched["schedules"]))
        with app.db_lock, app.db() as c:
            scheduled = c.execute("SELECT at_ts,args FROM schedules WHERE id=?", (result["id"],)).fetchone()
            due = c.execute("SELECT id FROM schedules WHERE status='waiting' AND at_ts<=?", (t + 3600,)).fetchall()
            events = c.execute("SELECT COUNT(*) FROM events WHERE device_id=? AND kind='sched_cancelled'", (dev,)).fetchone()[0]
        self.assertNotIn(result["id"], [x["id"] for x in due])
        self.assertEqual(events, 1)
        self.assertEqual(scheduled["at_ts"], t + 3600)
        self.assertEqual(json.loads(scheduled["args"])["minutes"], 15)

        with app.db_lock, app.db() as c:
            for kind, stamp, km, soc0, soc1 in (
                ("charge", t - 9000, 0, 40, 90),
                ("trip", t - 7000, 12, 90, 72),
                ("trip", t - 5000, 8, 72, 60),
                ("charge", t - 3000, 0, 60, 95),
                ("trip", t - 1000, 4, 95, 89),
            ):
                c.execute("INSERT INTO dev_sessions(device_id,kind,started_at,ended_at,"
                          "distance_km,energy_kwh,soc_start,soc_end) VALUES(?,?,?,?,?,?,?,?)",
                          (dev, kind, stamp - 100, stamp, km, km / 5 if km else 0, soc0, soc1))
            app.insert_sample(c, dev, t - 5000, json.dumps({"amb": 12.5}), {"amb": 12.5})
        status, stats, _ = self.request("GET", "/api/stats?device=" + str(dev), headers=auth)
        self.assertEqual(status, 200)
        self.assertTrue(any(day["amb"] == 12.5 for day in stats["per_day"]))
        self.assertEqual(len(stats["discharge_cycles"]), 1)
        self.assertEqual(stats["discharge_cycles"][0]["km"], 20)
        self.assertEqual(stats["discharge_cycles"][0]["soc_start"], 90)
        self.assertEqual(stats["discharge_cycles"][0]["soc_end"], 60)

        with app.db_lock, app.db() as c:
            c.execute("INSERT INTO commands(device_id,name,args,status,created_at) VALUES(?,?,?,?,?)",
                      (dev, "clim_on", json.dumps({"minutes": 15,
                       "_schedule_expires_at": t - 60}), "queued", t - 120))
        status, sync, _ = self.request("POST", "/api/device/sync", {"ts": app.now()},
                                       {"Authorization": "Bearer schedule-token"})
        self.assertEqual(status, 200)
        self.assertIsNone(sync["cmd"])
        with app.db_lock, app.db() as c:
            expired = c.execute("SELECT status FROM commands WHERE device_id=? AND name='clim_on'",
                                (dev,)).fetchone()
        self.assertEqual(expired["status"], "expired")

    def test_slow_trip_history_does_not_block_device_sync(self):
        from unittest.mock import patch

        t = app.now()
        with app.db_lock, app.db() as c:
            uid = c.execute("INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                            ("concurrent-owner", "unused", "owner", t)).lastrowid
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      ("concurrent-cookie", uid, t, t + 600))
            did = c.execute("INSERT INTO devices(serial,login,device_token,owner_id,status,created_at) VALUES(?,?,?,?,?,?)",
                            ("concurrent-board", "concurrent-board", "concurrent-token", uid, "active", t)).lastrowid
            c.execute("INSERT INTO dev_sessions(device_id,kind,started_at,ended_at,distance_km) VALUES(?,?,?,?,?)",
                      (did, "trip", t - 100, t - 10, 1))
        entered, release, synced = threading.Event(), threading.Event(), threading.Event()
        results = {}
        original = app.trim_trips_with_samples

        def slow_trim(*args):
            entered.set()
            release.wait(5)
            return original(*args)

        def history():
            results["history"] = self.request("GET", "/api/trips",
                                              headers={"Cookie": "leaf_session=concurrent-cookie"})

        def sync():
            try:
                results["sync"] = self.request("POST", "/api/device/sync", {"ts": t, "soc": 50},
                                               {"Authorization": "Bearer concurrent-token"})
            finally:
                synced.set()

        with patch.object(app, "trim_trips_with_samples", slow_trim):
            h = threading.Thread(target=history)
            s = threading.Thread(target=sync)
            h.start()
            try:
                self.assertTrue(entered.wait(2))
                s.start()
                self.assertTrue(synced.wait(2), "device sync was blocked by trip history")
                self.assertEqual(results["sync"][0], 200)
            finally:
                release.set()
                h.join(6)
                if s.ident is not None:
                    s.join(6)
        self.assertEqual(results["history"][0], 200)
        self.assertEqual(results["history"][1][0]["k"], 1)

    def test_admin_session_correction_updates_row(self):
        t = app.now()
        with app.db_lock, app.db() as c:
            uid = c.execute("SELECT id FROM users WHERE role='admin' ORDER BY id LIMIT 1").fetchone()
            if not uid:
                self.skipTest("no admin user in test db")
            uid = uid[0]
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      ("correct-cookie", uid, t, t + 600))
            did = c.execute("INSERT INTO devices(serial,login,device_token,status,created_at) VALUES(?,?,?,?,?)",
                            ("correct-board", "correct-board", "correct-token", "active", t)).lastrowid
            sid = c.execute("INSERT INTO dev_sessions(device_id,kind,started_at,ended_at,duration_s,"
                            "distance_km,energy_kwh,soc_start,soc_end,meta) VALUES(?,?,?,?,?,?,?,?,?,?)",
                            (did, "trip", t - 3000, t - 1000, 2000, 4.0, 1.0, 56, 49, "{}")).lastrowid
        hdr = {"Cookie": "leaf_session=correct-cookie"}
        status, res, _ = self.request("POST", "/api/admin/sessions/%d" % sid,
                                      {"distance_km": 25.7, "energy_kwh": 8.4}, hdr)
        self.assertEqual(status, 200)
        self.assertTrue(res.get("ok"))
        with app.db_lock, app.db() as c:
            row = c.execute("SELECT distance_km,energy_kwh,meta FROM dev_sessions WHERE id=?", (sid,)).fetchone()
            meta = json.loads(row["meta"])
        self.assertAlmostEqual(row["distance_km"], 25.7)
        self.assertAlmostEqual(row["energy_kwh"], 8.4)
        self.assertEqual(meta["corrected"]["distance_km"], 25.7)
        # a different owner must not be able to correct it
        with app.db_lock, app.db() as c:
            other = c.execute("INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                              ("correct-other", "unused", "owner", t)).lastrowid
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      ("correct-other-cookie", other, t, t + 600))
        status, _, _ = self.request("POST", "/api/admin/sessions/%d" % sid, {"distance_km": 99},
                                    {"Cookie": "leaf_session=correct-other-cookie"})
        self.assertEqual(status, 403)

    def test_connectivity_logging(self):
        t = app.now()
        with app.db_lock, app.db() as c:
            did = c.execute(
                "INSERT INTO devices(serial,login,device_token,status,created_at,last_seen,"
                "last_link,last_rssi,fw) VALUES(?,?,?,?,?,?,?,?,?)",
                ("connectivity-board", "connectivity-board", "connectivity-token", "active",
                 t, t - 120, "wifi", -46, "FR-test"),
            ).lastrowid
            dev = c.execute("SELECT * FROM devices WHERE id=?", (did,)).fetchone()
            app.note_device_contact(c, dev, "ping", {"link": "wifi", "rssi": -46, "fw": "FR-test"})
            online = c.execute(
                "SELECT payload FROM events WHERE device_id=? AND kind='device_online'", (did,)
            ).fetchall()
            self.assertEqual(len(online), 1)
            payload = json.loads(online[0]["payload"])
            self.assertGreaterEqual(payload["gap_s"], app.ONLINE_WINDOW_S)
            self.assertEqual(payload["endpoint"], "ping")

            # A normal 60 s ping interval must not be reported as an outage.
            c.execute("UPDATE devices SET last_seen=? WHERE id=?", (t - 60, did))
            app.log_offline_transitions(c)
            count = c.execute(
                "SELECT COUNT(*) FROM events WHERE device_id=? AND kind='device_offline'", (did,)
            ).fetchone()[0]
            self.assertEqual(count, 0)

            c.execute("UPDATE devices SET last_seen=?, last_link=?, last_rssi=? WHERE id=?",
                      (t - 120, "wifi", -46, did))
            app.log_offline_transitions(c)
            off = c.execute(
                "SELECT payload FROM events WHERE device_id=? AND kind='device_offline'", (did,)
            ).fetchall()
            self.assertEqual(len(off), 1)
            self.assertGreaterEqual(json.loads(off[0]["payload"])["gap_s"], app.ONLINE_WINDOW_S)
            app.log_offline_transitions(c)
            count = c.execute(
                "SELECT COUNT(*) FROM events WHERE device_id=? AND kind='device_offline'", (did,)
            ).fetchone()[0]
            self.assertEqual(count, 1)

            uid = c.execute(
                "INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                ("connectivity-admin", app.hash_password("test-password"), "admin", t),
            ).lastrowid
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      ("connectivity-cookie", uid, t, t + 600))
            c.execute("UPDATE devices SET last_seen=? WHERE id=?", (t - 120, did))

        status, _, _ = self.request(
            "POST", "/api/device/ping", {"fw": "FR-test", "link": "wifi", "rssi": -46},
            {"Authorization": "Bearer connectivity-token"})
        self.assertEqual(status, 200)
        with app.db_lock, app.db() as c:
            count = c.execute(
                "SELECT COUNT(*) FROM events WHERE device_id=? AND kind='device_online'", (did,)
            ).fetchone()[0]
        self.assertEqual(count, 2)

        admin = {"Cookie": "leaf_session=connectivity-cookie"}
        status, result, _ = self.request(
            "GET", f"/api/admin/events?device={did}&kind=device_online&limit=50", headers=admin)
        self.assertEqual(status, 200)
        self.assertTrue(result["events"])
        self.assertTrue(all(e["kind"] == "device_online" and e["device_id"] == did
                            for e in result["events"]))

    def test_admin_connectivity_view(self):
        t = app.now()
        with app.db_lock, app.db() as c:
            uid = c.execute(
                "INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                ("conn-view-admin", app.hash_password("test-password"), "admin", t),
            ).lastrowid
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      ("conn-view-cookie", uid, t, t + 600))
        auth = {"Cookie": "leaf_session=conn-view-cookie"}
        conn = http.client.HTTPConnection("127.0.0.1", self.server.server_port)
        conn.request("GET", "/admin", headers=auth)
        response = conn.getresponse()
        body = response.read()
        self.assertEqual(response.status, 200)
        self.assertIn(b'id="connBody"', body)
        self.assertIn(b'id="connKind"', body)
        conn.close()
        conn = http.client.HTTPConnection("127.0.0.1", self.server.server_port)
        conn.request("GET", "/classic.js")
        response = conn.getresponse()
        body = response.read()
        self.assertEqual(response.status, 200)
        self.assertIn(b"adm-conn-device", body)
        self.assertIn(b"device_link_change", body)
        conn.close()

    def test_only_classic_interface(self):
        conn = http.client.HTTPConnection("127.0.0.1", self.server.server_port)
        conn.request("GET", "/classic")
        response = conn.getresponse()
        self.assertEqual(response.status, 302)
        self.assertEqual(response.getheader("Location"), "/login")
        response.read()
        conn.close()

        t = app.now()
        with app.db_lock, app.db() as c:
            c.execute("INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                      ("design-user", app.hash_password("test-password"), "owner", t))
            uid = c.execute("SELECT id FROM users WHERE username='design-user'").fetchone()[0]
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      ("design-cookie", uid, t, t + 600))
        auth = {"Cookie": "leaf_session=design-cookie"}
        for path in ("/", "/index.html", "/classic", "/classic.html"):
            conn = http.client.HTTPConnection("127.0.0.1", self.server.server_port)
            conn.request("GET", path, headers=auth)
            response = conn.getresponse()
            self.assertEqual(response.status, 200)
            body = response.read()
            self.assertIn(b'class="tabbar"', body)
            self.assertIn(b"/classic.js", body)
            for gone in (b"redesign.css", b"/radius", b"/new.html", b"leafdesign",
                         b"leafDesign", b"design-switch-back", b"custom.js"):
                self.assertNotIn(gone, body)
            conn.close()

        for path in ("/app.html", "/custom.js", "/new", "/new.html",
                     "/radius", "/radius.html", "/redesign.css"):
            conn = http.client.HTTPConnection("127.0.0.1", self.server.server_port)
            conn.request("GET", path, headers=auth)
            response = conn.getresponse()
            self.assertEqual(response.status, 404, path)
            response.read()
            conn.close()

    def test_device_sync_hist_session_and_admin(self):
        status, enrolled, _ = self.request("POST", "/api/device/enroll", {
            "serial": "test-serial", "login": "test-board", "fw": "176"})
        self.assertEqual(status, 200)
        headers = {"Authorization": "Bearer " + enrolled["device_token"]}
        t = app.now()
        status, result, _ = self.request("POST", "/api/device/sync", {"ts": t, "soc": 70}, headers)
        self.assertEqual((status, result["ok"]), (200, True))
        status, _, _ = self.request("POST", "/api/device/sync", {"ts": "oops"}, headers)
        self.assertEqual(status, 400)
        status, result, _ = self.request("POST", "/api/device/hist", {
            "points": [[t - 20, 70, 1, 15, 0], [t - 10, 70, 1, 15, 0],
                       [t - 20, 70, 1, 15, 0]]}, headers)
        self.assertEqual((status, result["added"]), (200, 2))
        status, result, _ = self.request("POST", "/api/device/session", {
            "kind": "trip", "started_at": t - 60, "ended_at": t}, headers)
        self.assertEqual(status, 200)
        sid = result["session_id"]
        status, result, _ = self.request("POST", "/api/device/session", {
            "kind": "trip", "started_at": t - 60, "ended_at": t}, headers)
        self.assertEqual((status, result["session_id"], result["duplicate"]), (200, sid, True))
        status, _, _ = self.request("POST", "/api/device/session", {"kind": "trip"}, headers)
        self.assertEqual(status, 400)

        with app.db_lock, app.db() as c:
            c.execute("INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                      ("test-admin", app.hash_password("test-password"), "admin", t))
            uid = c.execute("SELECT id FROM users WHERE username='test-admin'").fetchone()[0]
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      ("test-cookie", uid, t, t + 600))
            cmd = c.execute("INSERT INTO commands(device_id,name,status,created_at) VALUES(?,?,?,?)",
                            (enrolled["device_id"], "refresh", "queued", t)).lastrowid
        status, result, _ = self.request("POST", "/api/device/sync", {"ts": t + 5}, headers)
        self.assertEqual((status, result["cmd"]["id"]), (200, cmd))
        self.request("POST", "/api/device/sync", {"ts": t + 10, "ack": [cmd]}, headers)
        self.request("POST", "/api/device/sync", {"ts": t + 15, "nack": [cmd]}, headers)
        with app.db_lock, app.db() as c:
            self.assertEqual(c.execute("SELECT status FROM commands WHERE id=?", (cmd,)).fetchone()[0], "done")
        admin = {"Cookie": "leaf_session=test-cookie"}
        status, result, _ = self.request("POST", f"/api/admin/devices/{enrolled['device_id']}/unbind", {}, admin)
        self.assertEqual((status, result["ok"]), (200, True))
        status, result, _ = self.request("GET", "/api/fw/latest?board=bogus")
        self.assertEqual(status, 400)

    def test_delivered_fw_update_is_never_requeued(self):
        """The board reboots before acking fw_update. A blind 10-minute
        requeue made the server re-flash the same image forever: every round
        cost a 2 MB download (which broke Wi-Fi) and a reboot."""
        status, enrolled, _ = self.request("POST", "/api/device/enroll", {
            "serial": "ota-loop-serial", "login": "ota-loop-board", "fw": "FR-2can.214"})
        self.assertEqual(status, 200)
        headers = {"Authorization": "Bearer " + enrolled["device_token"]}
        t = app.now()
        with app.db_lock, app.db() as c:
            done_cmd = c.execute(
                "INSERT INTO commands(device_id,name,args,status,created_at,delivered_at)"
                " VALUES(?,?,?,?,?,?)",
                (enrolled["device_id"], "fw_update",
                 json.dumps({"url": "http://192.168.1.90:8090/fw/FR-2can.215.bin"}),
                 "delivered", t - 700, t - 700)).lastrowid
            other_cmd = c.execute(
                "INSERT INTO commands(device_id,name,args,status,created_at,delivered_at)"
                " VALUES(?,?,?,?,?,?)",
                (enrolled["device_id"], "refresh", "{}", "delivered", t - 700, t - 700)).lastrowid

        # Board reports the target version in this sync: the OTA is complete.
        status, result, _ = self.request("POST", "/api/device/sync",
                                        {"ts": t, "soc": 70, "fw": "FR-2can.215"}, headers)
        self.assertEqual(status, 200)
        self.assertEqual(result["cmd"]["id"], other_cmd)   # lost plain command requeued
        with app.db_lock, app.db() as c:
            self.assertEqual(c.execute("SELECT status FROM commands WHERE id=?",
                                       (done_cmd,)).fetchone()[0], "done")
            self.assertEqual(c.execute("SELECT status FROM commands WHERE id=?",
                                       (other_cmd,)).fetchone()[0], "delivered")

        # Version mismatch: still never auto-requeued, just failed for the admin.
        with app.db_lock, app.db() as c:
            bad_cmd = c.execute(
                "INSERT INTO commands(device_id,name,args,status,created_at,delivered_at)"
                " VALUES(?,?,?,?,?,?)",
                (enrolled["device_id"], "fw_update",
                 json.dumps({"url": "https://host/fw/FR-2can.220.bin"}),
                 "delivered", t - 700, t - 700)).lastrowid
        status, _, _ = self.request("POST", "/api/device/sync",
                                    {"ts": t + 20, "soc": 70, "fw": "FR-2can.215"}, headers)
        self.assertEqual(status, 200)
        with app.db_lock, app.db() as c:
            self.assertEqual(c.execute("SELECT status FROM commands WHERE id=?",
                                       (bad_cmd,)).fetchone()[0], "failed")

    def test_plain_port_serves_firmware_at_root(self):
        """Boards up to FR-2can.215 cut the path off URLs with an explicit
        port, so plain-OTA downloads arrive as GET / — must be the image."""
        import hashlib
        plain = ThreadingHTTPServer(("127.0.0.1", 0), app.PlainDeviceApi)
        thread = threading.Thread(target=plain.serve_forever, daemon=True)
        thread.start()
        try:
            conn = http.client.HTTPConnection("127.0.0.1", plain.server_port)
            conn.request("GET", "/")
            resp = conn.getresponse()
            raw = resp.read()
            conn.close()
            if resp.status == 404:
                self.skipTest("no firmware images in this checkout")
            self.assertEqual(resp.status, 200)
            name = app.fw_latest_name("T2CAN")
            with open(os.path.join(app.WEB_DIR, "fw", name), "rb") as handle:
                self.assertEqual(hashlib.sha256(raw).hexdigest(),
                                 hashlib.sha256(handle.read()).hexdigest())
            # everything else stays closed on the plain port
            conn = http.client.HTTPConnection("127.0.0.1", plain.server_port)
            conn.request("GET", "/api/health")
            self.assertEqual(conn.getresponse().status, 403)
            conn.close()
            # FR-2can.226+ rewrites the OTA URL to the plain LAN port and keeps
            # the /fw/ path: that must be the image too, or OTA dies on 403
            # (the "http403" nack seen on the home network).
            conn = http.client.HTTPConnection("127.0.0.1", plain.server_port)
            conn.request("GET", "/fw/" + name)
            resp = conn.getresponse()
            raw = resp.read()
            conn.close()
            self.assertEqual(resp.status, 200)
            self.assertEqual(len(raw), os.path.getsize(os.path.join(app.WEB_DIR, "fw", name)))
            conn = http.client.HTTPConnection("127.0.0.1", plain.server_port)
            conn.request("GET", "/fw/app.py")
            self.assertEqual(conn.getresponse().status, 404)
            conn.close()
        finally:
            plain.shutdown()
            plain.server_close()

    def test_firmware_update_url_override_is_restricted(self):
        t = app.now()
        with app.db_lock, app.db() as c:
            uid = c.execute(
                "INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                ("fwurl-admin", app.hash_password("test-password"), "admin", t),
            ).lastrowid
            c.execute(
                "INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                ("fwurl-cookie", uid, t, t + 600),
            )
            did = c.execute(
                "INSERT INTO devices(serial,login,device_token,owner_id,status,created_at,last_seen)"
                " VALUES(?,?,?,?,?,?,?)",
                ("fwurl-board", "fwurl-board", "fwurl-token", uid, "active", t, t),
            ).lastrowid
        auth = {"Cookie": "leaf_session=fwurl-cookie"}
        # Use a file created just for this test: the fw folder is pruned to the
        # two newest images, so no shipped file may be hard-coded here.
        fwp = os.path.join(app.WEB_DIR, "fw")
        os.makedirs(fwp, exist_ok=True)
        fname = "FR-2can.99999.bin"
        fpath = os.path.join(fwp, fname)
        with open(fpath, "wb") as f:
            f.write(b"\xe9\x01\x00")
        try:
            # A third-party host must be rejected outright.
            status, _, _ = self.request("POST", "/api/admin/firmware/update", {
                "device": did, "file": fname,
                "url": "http://evil.example.com/f.bin"}, auth)
            self.assertEqual(status, 400)
            # A private LAN address of our own server is accepted.
            status, res, _ = self.request("POST", "/api/admin/firmware/update", {
                "device": did, "file": fname,
                "url": "http://192.168.1.90:8090/api/device/fw/download?board=T2CAN"}, auth)
            self.assertEqual(status, 200)
            self.assertTrue(res["url"].startswith("http://192.168.1.90:8090"))
        finally:
            os.remove(fpath)

    def test_trip_cell_diagnostics_reach_the_list(self):
        t = app.now()
        with app.db_lock, app.db() as c:
            uid = c.execute(
                "INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                ("cell-owner", app.hash_password("test-password"), "owner", t),
            ).lastrowid
            c.execute(
                "INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                ("cell-cookie", uid, t, t + 600),
            )
            c.execute(
                "INSERT INTO devices(serial,login,device_token,owner_id,status,created_at,last_seen)"
                " VALUES(?,?,?,?,?,?,?)",
                ("cell-board", "cell-board", "cell-board-token", uid, "active", t, t),
            )
        headers = {"Authorization": "Bearer cell-board-token"}
        status, _, _ = self.request("POST", "/api/device/session", {
            "kind": "trip", "started_at": t - 600, "ended_at": t,
            "duration_s": 600, "distance_km": 12.5, "energy_kwh": 2.1,
            "soc_start": 90, "soc_end": 84,
            "cell_delta_mv": 180, "cell_min_mv": 3910,
            "cell_max_mv": 4090, "cell_weak_no": 37}, headers)
        self.assertEqual(status, 200)

        auth = {"Cookie": "leaf_session=cell-cookie"}
        status, trips, _ = self.request("GET", "/api/trips", headers=auth)
        self.assertEqual(status, 200)
        mine = [x for x in trips if x.get("cd") is not None]
        self.assertEqual(len(mine), 1)
        rec = mine[0]
        self.assertEqual((rec["cd"], rec["cm"], rec["cx"], rec["cw"]),
                         (180, 3910, 4090, 37))

    def test_device_firmware_endpoints(self):
        import hashlib
        status, result, _ = self.request("GET", "/api/device/fw/latest?board=t2can")
        self.assertEqual(status, 200)
        if not result.get("ok"):
            self.skipTest("no firmware images in this checkout")
        name = result["file"]
        full = os.path.join(app.WEB_DIR, "fw", name)
        with open(full, "rb") as handle:
            want = hashlib.sha256(handle.read()).hexdigest()
        self.assertEqual(result["sha256"], want)
        # The board must get a device-port URL. With the plain server up it is
        # http:// (modem path); in this test process it is not, so the URL
        # falls back to the HTTPS base. Both cases keep the same path.
        self.assertIn("/api/device/fw/download", result["url"])
        saved = dict(app.PLAIN_STATE)
        try:
            app.PLAIN_STATE.update({"port": 8090, "ok": True})
            status, again, _ = self.request("GET", "/api/device/fw/latest?board=t2can")
            self.assertEqual(status, 200)
            self.assertTrue(again["url"].startswith("http://"))
            self.assertIn(":8090", again["url"])
        finally:
            app.PLAIN_STATE.clear()
            app.PLAIN_STATE.update(saved)

        conn = http.client.HTTPConnection("127.0.0.1", self.server.server_port)
        conn.request("GET", "/api/device/fw/download?board=t2can")
        response = conn.getresponse()
        raw = response.read()
        self.assertEqual(response.status, 200)
        conn.close()
        self.assertEqual(hashlib.sha256(raw).hexdigest(), want)

        status, _, _ = self.request("GET", "/api/device/fw/latest?board=bogus")
        self.assertEqual(status, 400)

    def test_sync_passes_battery_fields_to_status(self):
        status, enrolled, _ = self.request("POST", "/api/device/enroll", {
            "serial": "batt-serial", "login": "batt-board", "fw": "215"})
        self.assertEqual(status, 200)
        headers = {"Authorization": "Bearer " + enrolled["device_token"]}
        t = app.now()
        status, result, _ = self.request("POST", "/api/device/sync", {
            "ts": t, "soc": 55, "gids": 240, "cdelta": 37, "sel": 1,
            "tpms": [32.1, 33.0, 31.5, 32.8], "tpms_ok": 15}, headers)
        self.assertEqual((status, result["ok"]), (200, True))

        with app.db_lock, app.db() as c:
            uid = c.execute(
                "INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                ("batt-admin", app.hash_password("test-password"), "admin", t),
            ).lastrowid
            c.execute(
                "INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                ("batt-cookie", uid, t, t + 600),
            )
        auth = {"Cookie": f"leaf_session=batt-cookie; leaf_dev={enrolled['device_id']}"}
        status, result, _ = self.request("GET", "/api/status", headers=auth)
        self.assertEqual(status, 200)
        self.assertEqual((result["gids"], result["cdelta"], result["sel"]), (240, 37, 1))
        self.assertEqual(result["tpms"], [32.1, 33.0, 31.5, 32.8])

    def test_overlapping_board_and_phone_trip_are_one_trip(self):
        t = app.now()
        with app.db_lock, app.db() as c:
            uid = c.execute(
                "INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                ("trip-dedup-owner", app.hash_password("test-password"), "owner", t),
            ).lastrowid
            c.execute(
                "INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                ("trip-dedup-cookie", uid, t, t + 600),
            )
            did = c.execute(
                "INSERT INTO devices(serial,login,device_token,owner_id,status,created_at,last_seen)"
                " VALUES(?,?,?,?,?,?,?)",
                ("trip-dedup-board", "trip-dedup-board", "trip-dedup-token", uid,
                 "active", t, t),
            ).lastrowid
            # Stale board record: started hours early, SOC rose, and the stored
            # duration is much shorter than its wall-clock span.
            c.execute(
                "INSERT INTO dev_sessions(device_id,kind,started_at,ended_at,duration_s,"
                "distance_km,energy_kwh,soc_start,soc_end,meta)"
                " VALUES(?,?,?,?,?,?,?,?,?,?)",
                (did, "trip", t - 7200, t - 1000, 900, 5.5, 1.687, 81, 83,
                 json.dumps({"kind": "trip", "started_at": t - 7200,
                             "ended_at": t - 1000, "duration_s": 900})),
            )
            # Real phone record for the same drive: coherent duration and SOC drop.
            c.execute(
                "INSERT INTO dev_sessions(device_id,kind,started_at,ended_at,duration_s,"
                "distance_km,energy_kwh,soc_start,soc_end,meta)"
                " VALUES(?,?,?,?,?,?,?,?,?,?)",
                (did, "trip", t - 1800, t - 1200, 590, 16.0, 1.632, 97, 83,
                 json.dumps({"kind": "trip", "device": did})),
            )
            for ts, spd, soc in ((t - 7150, 60, 81), (t - 7100, 55, -1),
                                 (t - 7050, 50, 83), (t - 1810, 80, 97),
                                 (t - 1500, 60, 90), (t - 1250, 20, 83)):
                # Metric columns are what the history queries read now; the
                # server fills them on insert (app.insert_sample).
                c.execute(
                    "INSERT INTO samples(device_id,ts,payload,spd,pack_kw,soc)"
                    " VALUES(?,?,?,?,?,?)",
                    (did, ts, json.dumps({"spd": spd, "soc": soc}), spd, None, soc),
                )

        auth = {"Cookie": "leaf_session=trip-dedup-cookie"}
        status, trips, _ = self.request("GET", "/api/trips", headers=auth)
        self.assertEqual(status, 200)
        trips = [r for r in trips if r.get("kind") in (None, "trip")]
        self.assertEqual(len(trips), 1)
        rec = trips[0]
        # The mistimed board fragment adds distance, not wall-clock time.
        # The drive keeps the phone record's 590 s duration and ends at the
        # last speed sample, so it starts around the real departure time.
        self.assertAlmostEqual(float(rec["k"]), 21.5, places=1)
        self.assertEqual(int(rec["d"]), 590)
        self.assertGreater(rec["s"], t - 3000)     # not the 2-hour-old fragment
        self.assertLessEqual(rec["s"], t - 1780)
        self.assertGreaterEqual(rec["e"], t - 1250)  # last speed sample
        self.assertLessEqual(rec["e"], t - 1190)     # 60 s tail
        # The stale fragment's telemetry is re-timed onto the real axis.
        self.assertLess(rec["orig_s"], rec["s"])
        self.assertGreater(rec["shift"], 0)
        status, old_pts, _ = self.request(
            "GET", f"/api/samples?from={rec['orig_s']}&to={rec['orig_e']}", headers=auth)
        self.assertEqual(status, 200)
        self.assertTrue(old_pts["points"])
        self.assertTrue(all(p["soc"] is None or 0 <= p["soc"] <= 100
                            for p in old_pts["points"]))

        status, sessions, _ = self.request(
            "GET", f"/api/sessions?device={did}&days=1", headers=auth)
        self.assertEqual(status, 200)
        self.assertEqual(len([x for x in sessions["sessions"] if x["kind"] == "trip"]), 1)

    def test_failed_climate_command_is_requeued_once(self):
        status, enrolled, _ = self.request("POST", "/api/device/enroll", {
            "serial": "retry-serial", "login": "retry-board", "fw": "255"})
        self.assertEqual(status, 200)
        headers = {"Authorization": "Bearer " + enrolled["device_token"]}
        t = app.now()
        with app.db_lock, app.db() as c:
            cid = c.execute(
                "INSERT INTO commands(device_id,name,args,status,created_at)"
                " VALUES(?,?,?,?,?)",
                (enrolled["device_id"], "clim_on",
                 json.dumps({"minutes": 15}), "delivered", t),
            ).lastrowid
        # Board reports the CAN sequence failed (sleeping bus rejects the
        # first wake frame): the server re-queues clim_on exactly once.
        status, result, _ = self.request("POST", "/api/device/sync",
                                         {"ts": t + 10, "nack": [cid]}, headers)
        self.assertEqual(status, 200)
        with app.db_lock, app.db() as c:
            self.assertEqual(c.execute("SELECT status FROM commands WHERE id=?",
                                       (cid,)).fetchone()[0], "failed")
            rows = c.execute(
                "SELECT id,args,status FROM commands WHERE device_id=? AND name='clim_on'",
                (enrolled["device_id"],)).fetchall()
        retries = [r for r in rows if r["id"] != cid]
        self.assertEqual(len(retries), 1)
        self.assertIn('"_retry": 1', retries[0]["args"])
        self.assertIn(retries[0]["status"], ("queued", "delivered"))
        # A second failure of the retry must not loop forever.
        if retries[0]["status"] == "delivered":
            self.request("POST", "/api/device/sync",
                         {"ts": t + 20, "nack": [retries[0]["id"]]}, headers)
        else:
            with app.db_lock, app.db() as c:
                c.execute("UPDATE commands SET status='delivered' WHERE id=?",
                          (retries[0]["id"],))
            self.request("POST", "/api/device/sync",
                         {"ts": t + 20, "nack": [retries[0]["id"]]}, headers)
        with app.db_lock, app.db() as c:
            rows = c.execute(
                "SELECT id FROM commands WHERE device_id=? AND name='clim_on'",
                (enrolled["device_id"],)).fetchall()
        self.assertEqual(len(rows), 2)

    def test_board_link_report_is_normalized(self):
        # FR-2can.255 hardcodes wifi with rssi 0 while it is actually on the
        # LTE modem; the server must not flip the link state on such reports.
        self.assertEqual(app.normalize_link("wifi", 0, "sync"), "modem")
        self.assertEqual(app.normalize_link("wifi", -46, "sync"), "wifi")
        self.assertEqual(app.normalize_link("wifi", None, "heartbeat"), "modem")
        self.assertEqual(app.normalize_link("modem", 0, "sync"), "modem")
        self.assertEqual(app.normalize_link(None, -50, "sync"), None)
        # An old ping says wifi/none by association state: a ping delivered
        # with Wi-Fi down travelled over the modem.
        self.assertEqual(app.normalize_link("none", 0, "ping"), "modem")
        self.assertEqual(app.normalize_link("wifi", -55, "ping"), "wifi")

    def test_door_lock_is_kept_locked_when_sleeping_bus_reports_open(self):
        # FR-2can.255 collapses "never saw a trustworthy open edge" to locked=0,
        # and a bus that is just waking reads the 0x60D lock bit as 0 while the
        # car is physically locked. The server must keep the last trusted state.
        status, enrolled, _ = self.request("POST", "/api/device/enroll", {
            "serial": "lock-truth", "login": "lock-truth", "fw": "FR-2can.255"})
        self.assertEqual(status, 200)
        headers = {"Authorization": "Bearer " + enrolled["device_token"]}
        t = app.now()
        # 1) A real LOCK edge: locked=1 must be stored and served.
        status, _, _ = self.request("POST", "/api/device/sync", {
            "ts": t, "soc": 70, "locked": 1, "doors": 0, "spd": 0}, headers)
        self.assertEqual(status, 200)
        with app.db_lock, app.db() as c:
            sj = json.loads(c.execute("SELECT state_json FROM devices WHERE id=?",
                                      (enrolled["device_id"],)).fetchone()[0])
        self.assertEqual(sj["locked"], 1)
        # 2) Minutes later the board wakes the sleeping bus and reports locked=0
        # with no door open and no movement. That reading is a lie: keep 1.
        status, _, _ = self.request("POST", "/api/device/sync", {
            "ts": t + 30, "soc": 70, "locked": 0, "doors": 0, "spd": 0}, headers)
        with app.db_lock, app.db() as c:
            sj = json.loads(c.execute("SELECT state_json FROM devices WHERE id=?",
                                      (enrolled["device_id"],)).fetchone()[0])
        self.assertEqual(sj["locked"], 1)
        # 3) A genuine open is still accepted: a door is ajar.
        status, _, _ = self.request("POST", "/api/device/sync", {
            "ts": t + 60, "soc": 70, "locked": 0, "doors": 1, "spd": 0}, headers)
        with app.db_lock, app.db() as c:
            sj = json.loads(c.execute("SELECT state_json FROM devices WHERE id=?",
                                      (enrolled["device_id"],)).fetchone()[0])
        self.assertEqual(sj["locked"], 0)
        # 4) A remote unlock executed just now also validates an open reading.
        with app.db_lock, app.db() as c:
            c.execute("UPDATE devices SET state_json=? WHERE id=?",
                      (json.dumps({"ts": t + 60, "locked": 1}), enrolled["device_id"]))
            c.execute(
                "INSERT INTO commands(device_id,name,args,status,created_at,delivered_at,acked_at)"
                " VALUES(?,?,?,?,?,?,?)",
                (enrolled["device_id"], "unlock", "{}", "done", t + 85, t + 86, t + 87))
        status, _, _ = self.request("POST", "/api/device/sync", {
            "ts": t + 90, "soc": 70, "locked": 0, "doors": 0, "spd": 0}, headers)
        with app.db_lock, app.db() as c:
            sj = json.loads(c.execute("SELECT state_json FROM devices WHERE id=?",
                                      (enrolled["device_id"],)).fetchone()[0])
        self.assertEqual(sj["locked"], 0)
        # 5) Movement (driving unlocked) also counts as evidence.
        with app.db_lock, app.db() as c:
            c.execute("UPDATE devices SET state_json=? WHERE id=?",
                      (json.dumps({"ts": t + 100, "locked": 1}), enrolled["device_id"]))
        status, _, _ = self.request("POST", "/api/device/sync", {
            "ts": t + 120, "soc": 70, "locked": 0, "doors": 0, "spd": 40}, headers)
        with app.db_lock, app.db() as c:
            sj = json.loads(c.execute("SELECT state_json FROM devices WHERE id=?",
                                      (enrolled["device_id"],)).fetchone()[0])
        self.assertEqual(sj["locked"], 0)
        # 6) No prior state at all: the raw (unknown) value is stored as-is.
        status, enrolled2, _ = self.request("POST", "/api/device/enroll", {
            "serial": "lock-truth-2", "login": "lock-truth-2", "fw": "FR-2can.259"})
        headers2 = {"Authorization": "Bearer " + enrolled2["device_token"]}
        status, _, _ = self.request("POST", "/api/device/sync", {
            "ts": app.now(), "soc": 70, "locked": -1}, headers2)
        with app.db_lock, app.db() as c:
            sj = json.loads(c.execute("SELECT state_json FROM devices WHERE id=?",
                                      (enrolled2["device_id"],)).fetchone()[0])
        self.assertEqual(sj["locked"], -1)
        # 7) The historical lie repairs itself: device 3 above carries a stale
        # locked=0 written before this rule existed, but the board had acked a
        # remote LOCK (done). The anchor overrides the phantom "open".
        with app.db_lock, app.db() as c:
            c.execute("UPDATE devices SET state_json=? WHERE id=?",
                      (json.dumps({"ts": t + 9999, "locked": 0}), enrolled["device_id"]))
            c.execute(
                "INSERT INTO commands(device_id,name,args,status,created_at,delivered_at,acked_at)"
                " VALUES(?,?,?,?,?,?,?)",
                (enrolled["device_id"], "lock", "{}", "done", t + 9900, t + 9901, t + 9902))
        status, _, _ = self.request("POST", "/api/device/sync", {
            "ts": t + 15, "soc": 70, "locked": 0, "doors": 0, "spd": 0}, headers)
        with app.db_lock, app.db() as c:
            sj = json.loads(c.execute("SELECT state_json FROM devices WHERE id=?",
                                      (enrolled["device_id"],)).fetchone()[0])
        self.assertEqual((sj["locked"], sj["lock_ts"]), (1, t + 9902))
        # 8) With a trusted marker present, the marker (not the command anchor)
        # is what gets kept across a lying wake.
        status, _, _ = self.request("POST", "/api/device/sync", {
            "ts": t + 45, "soc": 70, "locked": 0, "doors": 0, "spd": 0}, headers)
        with app.db_lock, app.db() as c:
            sj = json.loads(c.execute("SELECT state_json FROM devices WHERE id=?",
                                      (enrolled["device_id"],)).fetchone()[0])
        self.assertEqual((sj["locked"], sj["lock_ts"]), (1, t + 9902))

    def test_climate_countdown_survives_command_failure(self):
        status, enrolled, _ = self.request("POST", "/api/device/enroll", {
            "serial": "clim-clock", "login": "clim-clock", "fw": "255"})
        self.assertEqual(status, 200)
        headers = {"Authorization": "Bearer " + enrolled["device_token"]}
        t = app.now()
        # A failed server command still reached the board; the internal
        # hvac_retry turned climate on without a countdown the board reports.
        with app.db_lock, app.db() as c:
            uid = c.execute(
                "INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                ("clim-clock-owner", app.hash_password("test-password"), "owner", t),
            ).lastrowid
            c.execute(
                "INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                ("clim-clock-cookie", uid, t, t + 600),
            )
            c.execute("UPDATE devices SET owner_id=? WHERE id=?", (uid, enrolled["device_id"]))
            c.execute(
                "INSERT INTO commands(device_id,name,args,status,created_at,delivered_at)"
                " VALUES(?,?,?,?,?,?)",
                (enrolled["device_id"], "clim_on", json.dumps({"minutes": 15}),
                 "failed", t - 95, t - 90),
            )
            c.execute(
                "UPDATE devices SET state_json=?, state_ts=?, last_seen=?, fw=? WHERE id=?",
                (json.dumps({"ts": t, "hvac": True, "soc": 80}), t, t, "FR-2can.255",
                 enrolled["device_id"]),
            )
        auth = {"Cookie": "leaf_session=clim-clock-cookie"}
        status, st, _ = self.request("GET", "/api/status", headers=auth)
        self.assertEqual(status, 200)
        self.assertTrue(st["hvac"])
        # 15 minutes armed ~1 minute ago => 14 minutes still showing.
        self.assertEqual(st["hvac_timer"], 14)
        # A clim_off later than the start removes the countdown.
        with app.db_lock, app.db() as c:
            c.execute(
                "INSERT INTO commands(device_id,name,args,status,created_at,delivered_at)"
                " VALUES(?,?,?,?,?,?)",
                (enrolled["device_id"], "clim_off", "{}", "done", t + 30, t + 31),
            )
            c.execute("UPDATE devices SET last_seen=? WHERE id=?", (t + 30, enrolled["device_id"]))
        status, st, _ = self.request("GET", "/api/status", headers=auth)
        self.assertEqual(st["hvac_timer"], 0)
        # A new board reports its own countdown; the server must trust it.
        with app.db_lock, app.db() as c:
            c.execute(
                "UPDATE devices SET state_json=?, state_ts=?, last_seen=? WHERE id=?",
                (json.dumps({"ts": t, "hvac": True, "hvac_timer": 7, "soc": 80}), t + 60, t + 60,
                 enrolled["device_id"]),
            )
        status, st, _ = self.request("GET", "/api/status", headers=auth)
        self.assertEqual(st["hvac_timer"], 7)

    def test_climate_history_is_separate_from_trips(self):
        t = app.now()
        with app.db_lock, app.db() as c:
            uid = c.execute(
                "INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                ("climate-owner", app.hash_password("test-password"), "owner", t),
            ).lastrowid
            c.execute(
                "INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                ("climate-cookie", uid, t, t + 600),
            )
            did = c.execute(
                "INSERT INTO devices(serial,login,device_token,owner_id,status,created_at,last_seen)"
                " VALUES(?,?,?,?,?,?,?)",
                ("climate-board", "climate-board", "climate-token", uid,
                 "active", t, t),
            ).lastrowid
            for kind, start in (("trip", t - 5000), ("climate", t - 3000)):
                c.execute(
                    "INSERT INTO dev_sessions(device_id,kind,started_at,ended_at,duration_s,"
                    "distance_km,energy_kwh,soc_start,soc_end,meta)"
                    " VALUES(?,?,?,?,?,?,?,?,?,?)",
                    (did, kind, start, start + 600, 600, 10.0 if kind == "trip" else 0.0,
                     2.0, 60, 58,
                     json.dumps({"kind": kind, "device": did})),
                )
        auth = {"Cookie": "leaf_session=climate-cookie"}
        status, trips, _ = self.request("GET", "/api/trips", headers=auth)
        self.assertEqual(status, 200)
        self.assertEqual([r["kind"] for r in trips], ["trip"])
        status, climate, _ = self.request("GET", "/api/climate", headers=auth)
        self.assertEqual(status, 200)
        self.assertEqual([r["kind"] for r in climate], ["climate"])
        status, result, _ = self.request(
            "POST", "/api/history/clear", {"scope": "climate", "device": did}, headers=auth)
        self.assertEqual((status, result["ok"]), (200, True))
        status, climate, _ = self.request("GET", "/api/climate", headers=auth)
        self.assertEqual(climate, [])
        status, trips, _ = self.request("GET", "/api/trips", headers=auth)
        self.assertEqual([r["kind"] for r in trips], ["trip"])
        status, clears, _ = self.request("GET", "/api/history-state", headers=auth)
        self.assertEqual(status, 200)
        self.assertIn("climate", clears["clears"])

    def test_flash_text_and_static_path_boundary(self):
        with open(os.path.join(app.WEB_DIR, "flash.html"), encoding="utf-8") as f:
            text = f.read()
        self.assertIn("Прошивка по USB", text)
        self.assertNotIn("РџСЂ", text)
        status, _, _ = self.request("GET", "/static/../app.py")
        self.assertEqual(status, 404)

    def test_legacy_samples_get_metric_columns_backfilled(self):
        """Rows written before spd/pack_kw/soc existed must not vanish."""
        t = app.now()
        with app.db_lock, app.db() as c:
            c.execute("INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                      ("legacy-owner", app.hash_password("test-password"), "owner", t))
            uid = c.execute("SELECT id FROM users WHERE username='legacy-owner'").fetchone()[0]
            dev = c.execute("INSERT INTO devices(serial,login,device_token,owner_id,status,created_at)"
                            " VALUES(?,?,?,?,?,?)",
                            ("legacy-board", "legacy-board", "legacy-token", uid, "active", t)
                            ).lastrowid
            # Old-style row: payload only, metric columns left NULL.
            c.execute("INSERT INTO samples(device_id,ts,payload) VALUES(?,?,?)",
                      (dev, t - 600, json.dumps({"spd": 42.0, "pack_kw": -12.0, "soc": 55})))
        app.backfill_sample_metrics()
        with app.db_lock, app.db() as c:
            row = c.execute("SELECT spd,pack_kw,soc FROM samples WHERE device_id=?"
                            " ORDER BY id DESC LIMIT 1", (dev,)).fetchone()
        self.assertAlmostEqual(row["spd"], 42.0)
        self.assertAlmostEqual(row["pack_kw"], -12.0)
        self.assertAlmostEqual(row["soc"], 55.0)

    def test_fw_prune_keeps_two_per_board(self):
        """Old images must not pile up: newest two per board only."""
        import tempfile, shutil
        d = tempfile.mkdtemp()
        fw = os.path.join(d, "fw")
        os.makedirs(fw)
        try:
            for n in ("FR-2can.10.bin", "FR-2can.20.bin", "FR-2can.30.bin",
                      "FR-2can.30_nui.bin", "FR-TCall.5.bin", "FR-TCall.9.bin",
                      "readme.txt"):
                open(os.path.join(fw, n), "w").close()
            old_dir, old_cache = app.WEB_DIR, dict(app._fw_cache)
            app.WEB_DIR = d
            try:
                self.assertEqual(app.fw_prune(keep=2), 2)  # 2can 10 and 20
            finally:
                app.WEB_DIR = old_dir
                app._fw_cache.clear()
                app._fw_cache.update(old_cache)
            left = sorted(os.listdir(fw))
            self.assertEqual(left, ["FR-2can.30.bin", "FR-2can.30_nui.bin",
                                    "FR-TCall.5.bin", "FR-TCall.9.bin",
                                    "readme.txt"])
        finally:
            shutil.rmtree(d, ignore_errors=True)

    def test_config_schema_round_trip_and_legacy_view(self):
        """The board owns the settings list; the server only stores and forwards it."""
        t = app.now()
        with app.db_lock, app.db() as c:
            c.execute("INSERT INTO users(username,pass_hash,role,created_at) VALUES(?,?,?,?)",
                      ("config-owner", app.hash_password("test-password"), "owner", t))
            uid = c.execute("SELECT id FROM users WHERE username='config-owner'").fetchone()[0]
            c.execute("INSERT INTO sessions(token,user_id,created_at,expires_at) VALUES(?,?,?,?)",
                      ("config-cookie", uid, t, t + 600))
            dev = c.execute("INSERT INTO devices(serial,login,device_token,owner_id,status,created_at) VALUES(?,?,?,?,?,?)",
                            ("config-board", "config-board", "config-token", uid, "active", t)).lastrowid
        auth = {"Cookie": "leaf_session=config-cookie"}
        dev_auth = {"Authorization": "Bearer config-token"}
        schema = [
            {"key": "remote_mode", "type": "enum", "label": "Режим", "hint": "",
             "options": "0=Плата;1=Сервер", "group": 0, "secret": False, "aliases": "mode"},
            {"key": "sleep_enable", "type": "bool", "label": "Сон", "hint": "",
             "group": 1, "secret": False, "aliases": "sleep"},
            {"key": "ap_password", "type": "password", "label": "Пароль AP", "hint": "",
             "group": 0, "secret": True},
        ]
        values = {"remote_mode": 1, "sleep_enable": True, "ap_password": True}

        # First push carries the schema.
        status, pushed, _ = self.request("POST", "/api/device/config", {
            "schema": schema, "groups": ["Связь", "Питание"], "values": values}, dev_auth)
        self.assertEqual(status, 200)
        self.assertFalse(pushed["need_schema"])

        # A values-only push must not wipe the stored schema.
        status, pushed, _ = self.request("POST", "/api/device/config", {
            "values": {"remote_mode": 0, "sleep_enable": False, "ap_password": False}}, dev_auth)
        self.assertEqual(status, 200)
        self.assertFalse(pushed["need_schema"])

        status, cfg, _ = self.request("GET", "/api/config", headers=auth)
        self.assertEqual(status, 200)
        self.assertEqual(len(cfg["schema"]), 3)
        self.assertEqual(cfg["groups"], ["Связь", "Питание"])
        # Canonical keys plus the legacy aliases older clients still read.
        self.assertEqual(cfg["config"]["remote_mode"], 0)
        self.assertEqual(cfg["config"]["mode"], 0)
        # Booleans are coerced to 0/1 for the Android screen.
        self.assertEqual(cfg["config"]["sleep"], 0)
        # A secret is reported only as "a value is stored", never its text.
        self.assertIn(cfg["config"]["ap_password"], (True, 1, False, 0))

        # Saving a setting queues a set_config command for the board.
        status, res, _ = self.request("POST", "/api/config",
                                      {"device": dev, "key": "sleep_enable", "value": 1}, auth)
        self.assertEqual(status, 200)
        with app.db_lock, app.db() as c:
            cmd = c.execute("SELECT name,args FROM commands WHERE device_id=? ORDER BY id DESC",
                            (dev,)).fetchone()
        self.assertEqual(cmd["name"], "set_config")
        self.assertEqual(json.loads(cmd["args"])["key"], "sleep_enable")


if __name__ == "__main__":
    unittest.main()
