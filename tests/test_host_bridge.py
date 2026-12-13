#!/usr/bin/env python3
"""Tests for host/bridge_server.py, host/verify_ledger.py and host/report_generator.py.

A fake `bridged` (asyncio TCP server in its own thread) speaks the real wire protocol:
a hello with a genuine SHA-256 hash-chained ledger, then 50 ms frames, and an ack per
command line. Runs offline; needs fastapi + httpx (host/requirements*.txt).
"""
import asyncio
import copy
import json
import os
import sys
import tempfile
import threading
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "host"))

import report_generator  # noqa: E402
import verify_ledger  # noqa: E402

try:
    from fastapi.testclient import TestClient
    import bridge_server
    HAVE_WEB = True
except ImportError:      # pragma: no cover
    HAVE_WEB = False


def make_ledger(n, start=0):
    """n entries of a valid chain, genesis-anchored when start == 0."""
    entries, prev = [], "0" * 64
    for i in range(n):
        summary = "EVENT %d" % i
        ts = 1_000_000_000 + i * 1000
        h = verify_ledger.entry_hash(prev, i, ts, 2, summary)
        entries.append({"seq_no": i, "ts_ns": ts, "event_code": 2, "event": "TRIGGER",
                        "summary": summary, "prev_hash": prev, "hash": h})
        prev = h
    return entries[start:]


def hello_for(entries):
    return {"type": "hello", "protocol": 1, "runtime": "host-posix-sim", "sample_rate_hz": 100,
            "frame_period_ms": 50, "stations": [{"id": "NP-GRK", "name": "Gorkha", "lat": 28.23, "lon": 84.73}],
            "facilities": [{"id": "TUTH", "name": "Teaching Hospital", "lat": 27.7, "lon": 85.3}],
            "bucket_edges_us": [10, 20, 40], "ledger": {"count": len(entries), "entries": entries}}


def frame_for(seq, entries):
    return {"type": "frame", "runtime": "host-posix-sim", "seq": seq, "ts_ns": seq * 50_000_000,
            "scenario": "gorkha_2015", "scenario_id": 0, "sim_time_s": seq * 0.05, "frame_idx": seq,
            "best_effort_mode": False, "storm_active": False, "storm_mode": "off", "fault": "none",
            "alert": {"tier": 3, "tier_name": "CONFIRMED_QUAKE", "quorum_count": 3, "latched": True,
                      "alert_id": 1, "dispatch_count": 1, "false_alarm_rejections": 0,
                      "epicenter": {"valid": True, "lat": 28.2383, "lon": 84.7365, "origin_time_s": 0.02,
                                    "est_mw": 7.1, "residual_km": 0.05},
                      "facilities": [{"id": "TUTH", "s_wave_eta_s": 13.9}]},
            "stations": [{"id": "NP-GRK", "first_index": seq * 5, "restart": False, "gap": False,
                          "samples": [0.0] * 5, "filtered_g": 0.0, "sta_lta": 1.0, "triggered": True,
                          "trigger_time_s": 2.6, "peak_g": 0.5, "pd_cm": 0.1, "tau_c_s": 1.0}],
            "stats": {"detect_to_quorum": {"count": 9, "p50_us": 150, "p95_us": 250, "p99_us": 280, "max_us": 300,
                                           "deadline_misses": 0, "histogram": [0, 5, 4, 0]},
                      "sample_to_detect": {"count": 99, "p50_us": 130, "p95_us": 300, "p99_us": 380,
                                           "max_us": 500, "deadline_misses": 0},
                      "supervisor_restarts": 0, "last_restart_ms": 0},
            "ledger_tail": {"total": len(entries), "chain_ok": True, "entries": entries[-10:]}}


class FakeBridged:
    """Serves hello then frames; acks each command. Behaviour is switchable from the test."""

    def __init__(self, entries):
        self.entries = entries
        self.seq = 0
        self.commands = []
        self.ack_override = None
        self.skip_ack = False
        self.paused = False
        self.loop = None
        self.port = None
        self.ready = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.writers = []

    def start(self):
        self.thread.start()
        assert self.ready.wait(5)

    def _run(self):
        self.loop = asyncio.new_event_loop()
        asyncio.set_event_loop(self.loop)
        self.server = self.loop.run_until_complete(asyncio.start_server(self._client, "127.0.0.1", 0))
        self.port = self.server.sockets[0].getsockname()[1]
        self.ready.set()
        self.loop.run_forever()
        self.server.close()
        for w in self.writers:
            w.close()
        self.loop.run_until_complete(asyncio.sleep(0.05))
        self.loop.run_until_complete(self.loop.shutdown_asyncgens())
        self.loop.close()

    async def _client(self, reader, writer):
        self.writers.append(writer)
        writer.write((json.dumps(hello_for(self.entries)) + "\n").encode())

        async def frames():
            try:
                while True:
                    if not self.paused:
                        writer.write((json.dumps(frame_for(self.seq, self.entries)) + "\n").encode())
                        self.seq += 1
                    await writer.drain()
                    await asyncio.sleep(0.01)
            except (ConnectionError, asyncio.CancelledError):
                return
        task = asyncio.create_task(frames())
        try:
            while True:
                line = await reader.readline()
                if not line:
                    break
                self.commands.append(json.loads(line))
                if self.skip_ack:
                    continue
                ack = self.ack_override or {"type": "ack", "ok": True, "error_code": 0, "message": "ok"}
                writer.write((json.dumps(ack) + "\n").encode())
        finally:
            task.cancel()
            writer.close()

    def stop(self):
        self.loop.call_soon_threadsafe(self.loop.stop)
        self.thread.join(5)


def wait_for(pred, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        time.sleep(0.02)
    return False


class VerifyLedgerTests(unittest.TestCase):
    def test_valid_chain_and_wrapped_anchor(self):
        self.assertTrue(verify_ledger.verify({"entries": make_ledger(20)})["valid"])
        r = verify_ledger.verify({"entries": make_ledger(20, start=7)})
        self.assertTrue(r["valid"])
        self.assertFalse(r["anchored_at_genesis"])

    def test_every_kind_of_tampering_is_caught(self):
        base = make_ledger(12)
        for mutate in (lambda e: e[5].__setitem__("summary", "forged"),
                       lambda e: e[5].__setitem__("ts_ns", e[5]["ts_ns"] + 1),
                       lambda e: e[5].__setitem__("event_code", 9),
                       lambda e: e[5].__setitem__("hash", "0" * 64),
                       lambda e: e[6].__setitem__("prev_hash", "f" * 64),
                       lambda e: e.pop(4),
                       lambda e: e.__setitem__(slice(3, 5), e[4:2:-1])):
            doc = copy.deepcopy(base)
            mutate(doc)
            self.assertFalse(verify_ledger.verify({"entries": doc})["valid"])
        doc = copy.deepcopy(base)
        doc[0]["prev_hash"] = "1" * 64            # genesis link forged
        self.assertFalse(verify_ledger.verify({"entries": doc})["valid"])

    def test_known_vector(self):
        # sha256 over the documented preimage, computed independently of entry_hash()
        import hashlib, struct
        pre = b"0" * 64 + struct.pack("<QQI", 0, 5, 1) + b"X"
        self.assertEqual(verify_ledger.entry_hash("0" * 64, 0, 5, 1, "X"), hashlib.sha256(pre).hexdigest())

    def test_malformed_input_never_raises(self):
        for doc in ({"entries": "x"}, {"entries": [{"seq_no": "a"}]}, {"entries": [None]}, {"entries": [{}]}):
            self.assertFalse(verify_ledger.verify(doc)["valid"])
        with self.assertRaises(ValueError):
            verify_ledger.verify({"nope": 1})

    def test_cli_exit_codes(self):
        import subprocess
        with tempfile.TemporaryDirectory() as d:
            good, bad = os.path.join(d, "g.json"), os.path.join(d, "b.json")
            with open(good, "w") as f:
                json.dump({"entries": make_ledger(8)}, f)
            e = make_ledger(8)
            e[3]["summary"] = "forged"
            with open(bad, "w") as f:
                json.dump({"entries": e}, f)
            run = lambda *a: subprocess.run([sys.executable, os.path.join(ROOT, "host", "verify_ledger.py"), *a],
                                            capture_output=True, text=True).returncode
            self.assertEqual(run(good), 0)
            self.assertEqual(run(bad), 3)
            self.assertEqual(run(os.path.join(d, "missing.json")), 2)
            self.assertEqual(run(), 2)


class ReportTests(unittest.TestCase):
    def test_report_has_real_numbers_and_escapes_network_text(self):
        ents = make_ledger(5)
        ents[2]["summary"] = "<script>alert(1)</script>"      # hostile text inside a ledger summary
        ver = verify_ledger.verify({"entries": ents})
        ver["entries"] = ents
        out = report_generator.build_report(hello_for(ents), frame_for(3, ents), ver)
        self.assertTrue(out.startswith("<!DOCTYPE html>"))
        self.assertNotIn("<script>alert(1)</script>", out)
        self.assertIn("&lt;script&gt;", out)
        for needle in ("host-posix-sim", "HOST SIMULATION", "CONFIRMED_QUAKE", "28.2383", "13.9", "280", "NOT VERIFIED"):
            self.assertIn(needle, out)          # chain was forged by the summary edit -> not verified
        self.assertIn("not a certified life-safety system", out)

    def test_qnx_banner_only_for_qnx_runtime(self):
        ents = make_ledger(3)
        ver = verify_ledger.verify({"entries": ents})
        f = frame_for(1, ents)
        f["runtime"] = "qnx8-qemu"
        out = report_generator.build_report(hello_for(ents), f, ver)
        self.assertIn("measured on QNX", out)
        self.assertIn("ClockCycles()", out)
        self.assertNotIn("HOST SIMULATION", out)


@unittest.skipUnless(HAVE_WEB, "fastapi/httpx not installed")
class BridgeServerTests(unittest.TestCase):
    def setUp(self):
        self.fake = FakeBridged(make_ledger(14))
        self.fake.start()
        self.tmp = tempfile.TemporaryDirectory()
        self.cfg = bridge_server.Config(bridged=("127.0.0.1", self.fake.port),
                                        spool=os.path.join(self.tmp.name, "spool.jsonl"), spool_frames=40)
        self.client = TestClient(bridge_server.make_app(self.cfg))
        self.client.__enter__()
        self.hub = self.client.app.state.hub
        self.assertTrue(wait_for(lambda: self.hub.frame is not None and self.hub.connected))

    def tearDown(self):
        self.client.__exit__(None, None, None)
        self.fake.stop()
        self.tmp.cleanup()

    def test_ledger_verify_and_tamper(self):
        r = self.client.get("/api/ledger/verify").json()
        self.assertTrue(r["valid"])
        self.assertEqual(r["checked_entries"], 14)
        self.assertEqual(r["head_hash"], self.fake.entries[-1]["hash"])
        self.assertTrue(r["anchored_at_genesis"])
        # corrupt one stored entry in the host copy: the independent recompute must notice
        # (seq 2 is older than the 10-entry live tail, so later frames do not overwrite it)
        self.hub.ledger[2] = dict(self.hub.ledger[2], summary="forged")
        r = self.client.get("/api/ledger/verify").json()
        self.assertFalse(r["valid"])
        self.assertTrue(any("seq 2" in p for p in r["problems"]))

    def test_report_endpoint(self):
        r = self.client.get("/api/report/html")
        self.assertEqual(r.status_code, 200)
        self.assertIn("text/html", r.headers["content-type"])
        self.assertIn("VERIFIED", r.text)
        self.assertIn("CONFIRMED_QUAKE", r.text)
        r = self.client.get("/api/report/html?download=1")
        self.assertIn("attachment", r.headers["content-disposition"])

    def test_controls_forward_strict_commands(self):
        self.assertEqual(self.client.post("/api/scenario/local").status_code, 200)
        self.assertEqual(self.client.post("/api/reset").status_code, 200)
        self.assertEqual(self.client.post("/api/storm/on?mode=best-effort").status_code, 200)
        self.assertEqual(self.client.post("/api/storm/off").status_code, 200)
        self.assertEqual(self.client.post("/api/fault/kill/quorumd").status_code, 200)
        self.assertEqual(self.fake.commands, [
            {"cmd": "scenario", "value": "local"}, {"cmd": "reset"},
            {"cmd": "storm", "active": True, "mode": "best-effort"}, {"cmd": "storm", "active": False},
            {"cmd": "kill", "target": "quorumd"}])
        n = len(self.fake.commands)
        # never forwarded: unknown names and out-of-set targets
        self.assertEqual(self.client.post("/api/scenario/mars").status_code, 404)
        self.assertEqual(self.client.post("/api/fault/kill/init").status_code, 404)
        self.assertEqual(self.client.post("/api/fault/kill/seismorm").status_code, 404)
        self.assertEqual(self.client.post("/api/storm/maybe").status_code, 404)
        self.assertEqual(self.client.post("/api/storm/on?mode=evil").status_code, 400)
        self.assertEqual(len(self.fake.commands), n)

    def test_ack_failures_map_to_http_errors(self):
        self.fake.ack_override = {"type": "ack", "ok": False, "error_code": 16, "message": "rate limited"}
        self.assertEqual(self.client.post("/api/reset").status_code, 429)
        self.fake.ack_override = {"type": "ack", "ok": False, "error_code": 3, "message": "No such process"}
        r = self.client.post("/api/fault/kill/detectd")
        self.assertEqual(r.status_code, 409)
        self.assertFalse(r.json()["ok"])

    def test_late_ack_does_not_answer_next_command(self):
        self.fake.skip_ack = True
        bridge_server.ACK_TIMEOUT_S, saved = 0.2, bridge_server.ACK_TIMEOUT_S
        try:
            self.assertEqual(self.client.post("/api/reset").status_code, 504)
        finally:
            bridge_server.ACK_TIMEOUT_S = saved
        self.assertEqual(self.hub.stale_acks, 1)
        # the late ack for the timed-out command arrives now and is discarded, not misattributed
        self.fake.skip_ack = False
        self.fake.loop.call_soon_threadsafe(lambda: [w.write(b'{"type":"ack","ok":false,"error_code":99,"message":"late"}\n')
                                                      for w in self.fake.writers])
        self.assertTrue(wait_for(lambda: self.hub.stale_acks == 0))
        r = self.client.post("/api/reset")
        self.assertEqual(r.status_code, 200)

    def test_cross_site_requests_are_refused(self):
        evil = {"Origin": "http://evil.example"}
        before = len(self.fake.commands)
        self.assertEqual(self.client.post("/api/fault/kill/quorumd", headers=evil).status_code, 403)
        self.assertEqual(self.client.post("/api/network/offline", headers=evil).status_code, 403)
        self.assertEqual(len(self.fake.commands), before)
        self.assertEqual(self.client.post("/api/reset", headers={"Origin": "http://localhost:5173"}).status_code, 200)
        with self.assertRaises(Exception):
            with self.client.websocket_connect("/ws/telemetry", headers=evil):
                pass

    def test_websocket_stream(self):
        with self.client.websocket_connect("/ws/telemetry") as ws:
            kinds = [json.loads(ws.receive_text())["type"] for _ in range(6)]
        self.assertEqual(kinds[0], "bridge")
        self.assertIn("hello", kinds)
        self.assertIn("frame", kinds)

    def test_offline_spool_flush_is_ordered_and_complete(self):
        r = self.client.post("/api/network/offline").json()
        self.assertTrue(r["offline"])
        with self.client.websocket_connect("/ws/telemetry") as ws:
            seen_live = []
            ws.send_text("ignored")
            time.sleep(0.3)
            self.assertGreater(self.hub.spool.count, 3)
            res = self.client.post("/api/network/online").json()
            self.assertFalse(res["offline"])
            self.assertEqual(res["dropped_by_ring_overflow"], 0)
            self.assertEqual(res["missing_in_sequence"], 0)
            self.assertGreater(res["replayed"], 3)
            replayed = []
            deadline = time.time() + 5
            while len(replayed) < res["replayed"] and time.time() < deadline:
                m = json.loads(ws.receive_text())
                if m.get("type") == "frame" and m.get("replayed"):
                    replayed.append(m["seq"])
            self.assertEqual(replayed, list(range(replayed[0], replayed[0] + len(replayed))))   # in order, gap-free
            self.assertEqual(len(replayed), res["replayed"])
        self.assertEqual(self.hub.spool.count, 0)

    def test_spool_ring_overflow_is_reported_not_hidden(self):
        self.client.post("/api/network/offline")
        self.assertTrue(wait_for(lambda: self.hub.spool.dropped > 0, 8))     # ring holds 40 frames
        res = self.client.post("/api/network/online").json()
        self.assertGreater(res["dropped_by_ring_overflow"], 0)
        self.assertLessEqual(res["replayed"], 60)
        self.assertEqual(res["missing_in_sequence"], 0)        # what is kept is contiguous

    def test_status_and_disconnect_handling(self):
        st = self.client.get("/api/status").json()
        self.assertEqual(st["mode"], "live")
        self.assertTrue(st["target_connected"])
        self.assertEqual(st["frame_seq_gaps"], 0)

    def test_bad_lines_are_counted_not_fatal(self):
        for raw in (b"not json\n", b"[1,2]\n", b'{"type":"mystery"}\n', b'{"type":"frame"\n'):
            self.hub.ingest(raw)
        self.assertGreaterEqual(self.hub.counters["bad_json"], 3)
        self.assertEqual(self.hub.counters["unknown_type"], 1)
        self.assertEqual(self.client.get("/api/health").status_code, 200)


@unittest.skipUnless(HAVE_WEB, "fastapi/httpx not installed")
class ReplayModeTests(unittest.TestCase):
    def test_replay_is_read_only_and_serves_data(self):
        ents = make_ledger(6)
        with tempfile.TemporaryDirectory() as d:
            cap = os.path.join(d, "cap.jsonl")
            with open(cap, "w") as f:
                f.write(json.dumps(hello_for(ents)) + "\n")
                for i in range(30):
                    f.write(json.dumps(frame_for(i, ents)) + "\n")
            cfg = bridge_server.Config(replay=cap, replay_speed=50.0, spool=os.path.join(d, "s.jsonl"))
            with TestClient(bridge_server.make_app(cfg)) as c:
                hub = c.app.state.hub
                self.assertTrue(wait_for(lambda: hub.counters["frames_in"] >= 5))
                self.assertEqual(c.post("/api/reset").status_code, 409)
                self.assertEqual(c.post("/api/fault/kill/quorumd").status_code, 409)
                self.assertTrue(c.get("/api/ledger/verify").json()["valid"])
                self.assertEqual(c.get("/api/status").json()["mode"], "replay")


if __name__ == "__main__":
    unittest.main(verbosity=2)
