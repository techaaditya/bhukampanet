#!/usr/bin/env python3
"""BhukampaNet host bridge: FastAPI + WebSocket gateway in front of `bridged`.

    python3 host/bridge_server.py                              # live: bridged at 127.0.0.1:9100
    python3 host/bridge_server.py --bridged 127.0.0.1:9100     # QEMU port-forward target
    python3 host/bridge_server.py --replay evidence/capture.jsonl   # read-only replay
    python3 host/bridge_server.py --record out.jsonl           # also record the live stream

Data flow:   bridged (QNX or host sim)  --TCP JSONL-->  this server  --WebSocket-->  dashboard

* The server only ever TALKS to `bridged`; it never touches shared memory.
* Every control endpoint is forwarded to bridged as one strict JSON command line and
  answers with bridged's own acknowledgement. Nothing is simulated here.
* /api/network/offline simulates a field-link blackout: frames keep arriving from the
  target but are spooled to an on-disk ring file instead of being pushed to dashboards;
  /api/network/online flushes the spool in order, marks replayed frames, and reports
  exactly how many frames were lost to ring overflow (it never hides a gap).
* The ledger is merged from the hello line and each frame's ledger_tail and re-verified
  with host/verify_ledger.py (independent hashlib recomputation of the SHA-256 chain).
"""
import argparse
import asyncio
import collections
import contextlib
import json
import os
import sys
import tempfile
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import report_generator  # noqa: E402
import verify_ledger  # noqa: E402

from fastapi import FastAPI, HTTPException, Request, WebSocket, WebSocketDisconnect  # noqa: E402
from fastapi.middleware.cors import CORSMiddleware  # noqa: E402
from fastapi.responses import HTMLResponse, JSONResponse  # noqa: E402

SCENARIOS = ("gorkha", "local", "truck", "quiet")
MAX_LINE = 1 << 20            # one telemetry line may never exceed 1 MiB
LEDGER_KEEP = 512             # forensic history kept on the host (the QNX ring holds 128)
CLIENT_QUEUE = 256
ACK_TIMEOUT_S = 2.0
FRAME_PERIOD_S = 0.05
DEFAULT_ORIGINS = ["http://localhost:5173", "http://127.0.0.1:5173",
                   "http://localhost:8000", "http://127.0.0.1:8000"]


# ------------------------------------------------------------------ spool
class Spool:
    """Append-only JSONL ring file for frames produced while the link is 'down'.

    The file holds at most `max_frames` lines; the oldest are dropped (and counted)
    when it overflows. Compaction is amortised: the file is rewritten only when it
    has grown to 1.5x capacity.
    """

    def __init__(self, path, max_frames=2400):
        self.path = path
        self.max = max_frames
        self.count = 0
        self.dropped = 0
        self.first_seq = None
        self.last_seq = None
        self._fh = None

    def open(self):
        os.makedirs(os.path.dirname(os.path.abspath(self.path)) or ".", exist_ok=True)
        self.clear()

    def close(self):
        if self._fh:
            self._fh.close()
            self._fh = None
        with contextlib.suppress(FileNotFoundError):
            os.remove(self.path)

    def clear(self):
        if self._fh:
            self._fh.close()
            self._fh = None
        with contextlib.suppress(FileNotFoundError):
            os.remove(self.path)
        self.count = 0
        self.dropped = 0
        self.first_seq = self.last_seq = None
        self._fh = open(self.path, "ab")

    def append(self, line: bytes, seq=None):
        self._fh.write(line.rstrip(b"\n") + b"\n")
        self._fh.flush()
        self.count += 1
        if seq is not None:
            if self.first_seq is None:
                self.first_seq = seq
            self.last_seq = seq
        if self.count > int(self.max * 1.5):
            self._compact()

    def _compact(self):
        self._fh.close()
        with open(self.path, "rb") as f:
            lines = f.readlines()
        drop = max(0, len(lines) - self.max)
        keep = lines[drop:]
        tmp = self.path + ".tmp"
        with open(tmp, "wb") as f:
            f.writelines(keep)
        os.replace(tmp, self.path)
        self.dropped += drop
        self.count = len(keep)
        self.first_seq = _seq_of(keep[0]) if keep else None
        self._fh = open(self.path, "ab")

    def take_all(self):
        """Return every spooled line in order and empty the spool (dropped counter survives)."""
        self._fh.close()
        with open(self.path, "rb") as f:
            lines = f.readlines()
        lines = lines[-self.max:] if len(lines) > self.max else lines
        with open(self.path, "wb"):
            pass
        self._fh = open(self.path, "ab")
        self.count = 0
        self.first_seq = self.last_seq = None
        return lines


def _seq_of(line: bytes):
    try:
        return json.loads(line).get("seq")
    except ValueError:
        return None


# ------------------------------------------------------------------ hub
class Client:
    def __init__(self, ws):
        self.ws = ws
        self.q = asyncio.Queue(maxsize=CLIENT_QUEUE)
        self.dropped = 0


class Hub:
    def __init__(self, cfg):
        self.cfg = cfg
        self.mode = "replay" if cfg.replay else "live"
        self.hello = None
        self.hello_raw = None
        self.frame = None
        self.connected = False
        self.offline = False
        self.syncing = False
        self.clients = set()
        self.ledger = {}                 # seq_no -> entry
        self.ledger_sessions = 0
        self.ledger_conflicts = 0
        self.counters = collections.Counter()
        self.last_seq = None
        self.seq_gaps = 0
        self.writer = None
        self.cmd_lock = asyncio.Lock()
        self.ack_waiter = None
        self.stale_acks = 0
        self.spool = Spool(cfg.spool, cfg.spool_frames)
        self.rec = None
        self.last_sync = None
        self.started = time.time()
        self.tasks = []

    # ---- lifecycle
    async def start(self):
        self.spool.open()
        if self.cfg.record and self.mode == "live":
            self.rec = open(self.cfg.record, "ab")
        self.tasks.append(asyncio.create_task(self.replay_loop() if self.mode == "replay" else self.live_loop()))

    async def stop(self):
        for t in self.tasks:
            t.cancel()
        for t in self.tasks:
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await t
        if self.writer:
            self.writer.close()
        if self.rec:
            self.rec.close()
        self.spool.close()

    # ---- ingest
    def ingest(self, raw: bytes):
        raw = raw.strip()
        if not raw:
            return
        if len(raw) > MAX_LINE:
            self.counters["oversize_lines"] += 1
            return
        try:
            msg = json.loads(raw)
        except ValueError:
            self.counters["bad_json"] += 1
            return
        if not isinstance(msg, dict):
            self.counters["bad_json"] += 1
            return
        t = msg.get("type")
        if t == "hello":
            self.on_hello(msg, raw)
        elif t == "frame":
            self.on_frame(msg, raw)
        elif t == "ack":
            self.on_ack(msg)
        else:
            self.counters["unknown_type"] += 1

    def merge_ledger(self, entries):
        for en in entries:
            try:
                seq = int(en["seq_no"])
            except (KeyError, TypeError, ValueError):
                continue
            old = self.ledger.get(seq)
            if old is not None and old.get("hash") != en.get("hash"):
                self.ledger_conflicts += 1
            self.ledger[seq] = en
        if len(self.ledger) > LEDGER_KEEP:
            for k in sorted(self.ledger)[:len(self.ledger) - LEDGER_KEEP]:
                del self.ledger[k]

    def on_hello(self, msg, raw):
        entries = (msg.get("ledger") or {}).get("entries") or []
        # A hello for a ledger whose history disagrees with what we hold means the target's
        # vault was recreated (new session). Start a fresh store rather than splice two chains.
        for en in entries:
            old = self.ledger.get(en.get("seq_no"))
            if old is not None and old.get("hash") != en.get("hash"):
                self.ledger.clear()
                self.ledger_sessions += 1
                break
        else:
            if not self.ledger:
                self.ledger_sessions += 1
        self.hello, self.hello_raw = msg, raw
        self.merge_ledger(entries)
        self.last_seq = None
        self.counters["hellos"] += 1
        if self.rec:
            self.rec.write(raw + b"\n")      # a capture must start with the hello so it replays standalone
        self.broadcast_bytes(raw)

    def on_frame(self, msg, raw):
        self.counters["frames_in"] += 1
        seq = msg.get("seq")
        if isinstance(seq, int):
            if self.last_seq is not None and seq != self.last_seq + 1 and seq > self.last_seq:
                self.seq_gaps += seq - self.last_seq - 1
            self.last_seq = seq
        self.frame = msg
        self.merge_ledger((msg.get("ledger_tail") or {}).get("entries") or [])
        if self.rec:
            self.rec.write(raw + b"\n")
        if self.offline or self.syncing:
            self.spool.append(raw, seq if isinstance(seq, int) else None)
            self.counters["frames_spooled"] += 1
        else:
            self.broadcast_bytes(raw)

    def on_ack(self, msg):
        if self.stale_acks > 0:
            self.stale_acks -= 1
            return
        if self.ack_waiter and not self.ack_waiter.done():
            self.ack_waiter.set_result(msg)
        else:
            self.counters["unsolicited_acks"] += 1

    # ---- fan-out
    def broadcast_bytes(self, raw: bytes):
        text = raw.decode("utf-8", "replace")
        for c in tuple(self.clients):
            self.push(c, text)

    def push(self, c, text):
        if c.q.full():
            with contextlib.suppress(asyncio.QueueEmpty):
                c.q.get_nowait()
            c.dropped += 1
            self.counters["frames_dropped_to_clients"] += 1
        c.q.put_nowait(text)
        self.counters["frames_out"] += 1

    def notice(self, **kw):
        text = json.dumps(dict(type="bridge", **kw))
        for c in tuple(self.clients):
            self.push(c, text)

    # ---- live source
    async def live_loop(self):
        host, port = self.cfg.bridged
        backoff = 0.25
        while True:
            try:
                reader, writer = await asyncio.open_connection(host, port, limit=MAX_LINE)
            except OSError:
                self.set_connected(False)
                await asyncio.sleep(backoff)
                backoff = min(backoff * 2, 3.0)
                continue
            backoff = 0.25
            self.writer = writer
            self.counters["reconnects"] += 1
            self.set_connected(True)
            try:
                while True:
                    line = await reader.readline()
                    if not line:
                        break
                    self.ingest(line)
            except (asyncio.LimitOverrunError, ValueError, ConnectionError, OSError):
                self.counters["read_errors"] += 1
            finally:
                writer.close()
                self.writer = None
                self.set_connected(False)
                if self.ack_waiter and not self.ack_waiter.done():
                    self.ack_waiter.set_exception(ConnectionError("bridged disconnected"))

    def set_connected(self, v):
        if self.connected != v:
            self.connected = v
            self.notice(event="target_link", connected=v)

    # ---- replay source
    async def replay_loop(self):
        path = self.cfg.replay
        self.set_connected(True)
        while True:
            self.ledger.clear()
            self.last_seq = None
            n = 0
            t_prev = None
            opener = open
            if path.endswith(".gz"):
                import gzip
                opener = gzip.open
            with opener(path, "rb") as f:
                for line in f:
                    try:
                        msg = json.loads(line)
                    except ValueError:
                        continue
                    if msg.get("type") == "frame":
                        ts = msg.get("ts_ns")
                        if isinstance(ts, int) and t_prev is not None and ts > t_prev:
                            await asyncio.sleep(min(0.25, (ts - t_prev) / 1e9) / self.cfg.replay_speed)
                        else:
                            await asyncio.sleep(FRAME_PERIOD_S / self.cfg.replay_speed)
                        t_prev = ts if isinstance(ts, int) else t_prev
                    self.ingest(line)
                    n += 1
            if self.cfg.no_loop:
                self.notice(event="replay_end", lines=n)
                return
            self.counters["replay_loops"] += 1
            await asyncio.sleep(1.0)

    # ---- control
    async def command(self, obj):
        if self.mode == "replay":
            raise HTTPException(409, "replay mode is read-only: no target is attached")
        if not self.writer or not self.connected:
            raise HTTPException(502, "bridged is not connected")
        line = (json.dumps(obj, separators=(",", ":")) + "\n").encode()
        async with self.cmd_lock:
            loop = asyncio.get_running_loop()
            self.ack_waiter = loop.create_future()
            try:
                self.writer.write(line)
                await self.writer.drain()
                ack = await asyncio.wait_for(self.ack_waiter, ACK_TIMEOUT_S)
            except asyncio.TimeoutError:
                self.stale_acks += 1     # a late ack must not answer the next command
                raise HTTPException(504, "no acknowledgement from bridged")
            except (ConnectionError, OSError) as err:
                raise HTTPException(502, "bridged link error: %s" % err)
            finally:
                self.ack_waiter = None
        return ack

    # ---- network blackout simulation
    async def go_offline(self):
        if self.offline:
            return {"offline": True, "spooled": self.spool.count, "note": "already offline"}
        self.spool.clear()
        self.offline = True
        self.notice(event="network", state="offline")
        return {"offline": True, "spool_capacity_frames": self.spool.max}

    async def go_online(self):
        if not self.offline:
            return {"offline": False, "note": "already online"}
        t0 = time.time()
        self.syncing = True        # frames arriving during the flush keep being spooled in order
        dropped = self.spool.dropped
        replayed = 0
        first = last = None
        seqs = []
        self.notice(event="sync", phase="begin", queued=self.spool.count, dropped=dropped)
        while True:
            lines = self.spool.take_all()   # synchronous on purpose: no thread may race append()
            if not lines:
                break
            for i, ln in enumerate(lines):
                body = ln.strip()
                if not body.endswith(b"}"):
                    continue
                s = _seq_of(body)
                if isinstance(s, int):
                    seqs.append(s)
                    first = s if first is None else first
                    last = s
                self.broadcast_bytes(body[:-1] + b',"replayed":true}')
                replayed += 1
                if i % 40 == 39:
                    await asyncio.sleep(0.005)    # let the client writers drain
        # nothing awaits between this final empty check and the flag flip
        tail = self.spool.take_all()
        for ln in tail:
            body = ln.strip()
            if body.endswith(b"}"):
                s = _seq_of(body)
                if isinstance(s, int):
                    seqs.append(s)
                    last = s
                self.broadcast_bytes(body[:-1] + b',"replayed":true}')
                replayed += 1
        self.offline = False
        self.syncing = False
        missing = 0
        for a, b in zip(seqs, seqs[1:]):
            if b > a + 1:
                missing += b - a - 1
        res = {"replayed": replayed, "dropped_by_ring_overflow": self.spool.dropped,
               "missing_in_sequence": missing, "first_seq": first, "last_seq": last,
               "duration_ms": round((time.time() - t0) * 1000, 1), "offline": False}
        self.last_sync = res
        self.counters["frames_spooled_total"] += replayed
        self.notice(event="sync", phase="end", **res)
        return res

    # ---- verification
    def verification(self):
        entries = [self.ledger[k] for k in sorted(self.ledger)]
        res = verify_ledger.verify({"entries": entries})
        res["ledger_conflicts"] = self.ledger_conflicts
        res["ledger_sessions"] = self.ledger_sessions
        res["entries"] = entries
        return res

    def public_status(self):
        return {
            "mode": self.mode, "runtime": (self.frame or self.hello or {}).get("runtime"),
            "target_connected": self.connected, "network_offline": self.offline,
            "clients": len(self.clients),
            "frames_received": self.counters["frames_in"],
            "frames_spooled_offline": self.spool.count, "frames_dropped_offline": self.spool.dropped,
            "frame_seq_gaps": self.seq_gaps, "ledger_entries_held": len(self.ledger),
            "ledger_sessions": self.ledger_sessions, "reconnects": self.counters["reconnects"],
            "last_sync": self.last_sync, "uptime_s": round(time.time() - self.started, 1),
            "counters": dict(self.counters),
        }


# ------------------------------------------------------------------ app
def make_app(cfg):
    hub = Hub(cfg)
    origins = set(cfg.origins)

    @contextlib.asynccontextmanager
    async def lifespan(app):
        await hub.start()
        try:
            yield
        finally:
            await hub.stop()

    app = FastAPI(title="BhukampaNet bridge", version="1.0", lifespan=lifespan)
    app.state.hub = hub
    app.add_middleware(CORSMiddleware, allow_origins=sorted(origins), allow_methods=["GET", "POST"],
                       allow_headers=["Content-Type"])

    def check_origin(origin):
        # Browsers always send Origin on cross-site POSTs and WebSocket handshakes. A page on
        # another site must not be able to kill processes or start a storm via localhost.
        if origin is not None and origin not in origins:
            raise HTTPException(403, "origin not allowed")

    async def control(request: Request, obj):
        check_origin(request.headers.get("origin"))
        ack = await hub.command(obj)
        body = {"ok": bool(ack.get("ok")), "ack": ack}
        if ack.get("ok"):
            return body
        msg = str(ack.get("message", ""))
        code = 429 if "rate" in msg else 400 if msg.startswith("rejected") else 409
        return JSONResponse(body, status_code=code)

    @app.post("/api/scenario/{name}")
    async def scenario(name: str, request: Request):
        if name not in SCENARIOS:
            raise HTTPException(404, "unknown scenario; use one of %s" % ", ".join(SCENARIOS))
        return await control(request, {"cmd": "scenario", "value": name})

    @app.post("/api/reset")
    async def reset(request: Request):
        return await control(request, {"cmd": "reset"})

    @app.post("/api/storm/{state}")
    async def storm(state: str, request: Request, mode: str = "protected"):
        if state not in ("on", "off"):
            raise HTTPException(404, "use /api/storm/on or /api/storm/off")
        if mode not in ("protected", "best-effort", "unprotected"):
            raise HTTPException(400, "mode must be protected, best-effort or unprotected")
        obj = {"cmd": "storm", "active": state == "on"}
        if state == "on":
            obj["mode"] = mode
        return await control(request, obj)

    @app.post("/api/fault/kill/{target}")
    async def kill(target: str, request: Request):
        if target not in ("detectd", "quorumd"):
            raise HTTPException(404, "target must be detectd or quorumd")
        return await control(request, {"cmd": "kill", "target": target})

    @app.post("/api/network/{state}")
    async def network(state: str, request: Request):
        check_origin(request.headers.get("origin"))
        if state == "offline":
            return await hub.go_offline()
        if state == "online":
            return await hub.go_online()
        raise HTTPException(404, "use /api/network/offline or /api/network/online")

    @app.get("/api/ledger/verify")
    async def ledger_verify():
        v = hub.verification()
        return {"valid": v["valid"], "checked_entries": v["checked_entries"], "head_hash": v["head_hash"],
                "first_seq_no": v["first_seq_no"], "last_seq_no": v["last_seq_no"],
                "anchored_at_genesis": v["anchored_at_genesis"], "problems": v["problems"],
                "ledger_sessions": v["ledger_sessions"], "ledger_conflicts": v["ledger_conflicts"],
                "verified_by": "python hashlib (independent of the C implementation)"}

    @app.get("/api/report/html", response_class=HTMLResponse)
    async def report(download: int = 0):
        if hub.frame is None:
            raise HTTPException(503, "no telemetry received yet")
        body = report_generator.build_report(hub.hello, hub.frame, hub.verification(), hub.public_status())
        headers = {"Content-Disposition": 'attachment; filename="bhukampanet_incident_report.html"'} if download else {}
        return HTMLResponse(body, headers=headers)

    @app.get("/api/status")
    async def status():
        return hub.public_status()

    @app.get("/api/health")
    async def health():
        return {"ok": True, "mode": hub.mode, "target_connected": hub.connected}

    @app.websocket("/ws/telemetry")
    async def ws_telemetry(ws: WebSocket):
        origin = ws.headers.get("origin")
        if origin is not None and origin not in origins:
            await ws.close(code=1008)
            return
        await ws.accept()
        c = Client(ws)
        hub.clients.add(c)
        try:
            await ws.send_text(json.dumps({"type": "bridge", "event": "welcome", "mode": hub.mode,
                                           "target_connected": hub.connected, "network_offline": hub.offline}))
            if hub.hello_raw:
                await ws.send_text(hub.hello_raw.decode("utf-8", "replace"))
            sender = asyncio.create_task(_pump(c))
            try:
                while True:
                    await ws.receive_text()      # dashboards use the REST API; ignore anything sent
            except (WebSocketDisconnect, RuntimeError):
                pass
            finally:
                sender.cancel()
        finally:
            hub.clients.discard(c)

    async def _pump(c):
        try:
            while True:
                await c.ws.send_text(await c.q.get())
        except Exception:
            return

    if cfg.static and os.path.isdir(cfg.static):
        from fastapi.staticfiles import StaticFiles
        app.mount("/", StaticFiles(directory=cfg.static, html=True), name="ui")
    return app


# ------------------------------------------------------------------ entry
class Config:
    def __init__(self, **kw):
        self.bridged = ("127.0.0.1", 9100)
        self.replay = None
        self.replay_speed = 1.0
        self.no_loop = False
        self.record = None
        self.spool = os.path.join(tempfile.gettempdir(), "bhukampa_offline_spool.jsonl")
        self.spool_frames = 2400
        self.origins = list(DEFAULT_ORIGINS)
        self.static = None
        self.__dict__.update(kw)


def config_from_env():
    cfg = Config()
    b = os.environ.get("BHUKAMPA_BRIDGED")
    if b:
        h, _, p = b.rpartition(":")
        cfg.bridged = (h or "127.0.0.1", int(p))
    cfg.replay = os.environ.get("BHUKAMPA_REPLAY") or None
    cfg.record = os.environ.get("BHUKAMPA_RECORD") or None
    cfg.static = os.environ.get("BHUKAMPA_STATIC") or None
    return cfg


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--bridged", default="127.0.0.1:9100", help="host:port of bridged")
    ap.add_argument("--replay", help="read-only replay of a recorded JSONL capture (.jsonl or .jsonl.gz)")
    ap.add_argument("--replay-speed", type=float, default=1.0)
    ap.add_argument("--no-loop", action="store_true")
    ap.add_argument("--record", help="append the live stream (hello + frames) to this JSONL file")
    ap.add_argument("--spool", help="offline ring file path")
    ap.add_argument("--spool-frames", type=int, default=2400)
    ap.add_argument("--static", help="directory with the built dashboard to serve at /")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--origin", action="append", help="extra allowed browser Origin (repeatable)")
    a = ap.parse_args(argv)

    cfg = Config()
    h, _, p = a.bridged.rpartition(":")
    cfg.bridged = (h or "127.0.0.1", int(p))
    cfg.replay, cfg.replay_speed, cfg.no_loop = a.replay, max(0.1, a.replay_speed), a.no_loop
    cfg.record, cfg.spool_frames, cfg.static = a.record, max(10, a.spool_frames), a.static
    if a.spool:
        cfg.spool = a.spool
    if a.origin:
        cfg.origins += a.origin
    if cfg.replay and not os.path.isfile(cfg.replay):
        print("bridge_server: replay file not found: %s" % cfg.replay, file=sys.stderr)
        return 2

    import uvicorn
    uvicorn.run(make_app(cfg), host=a.host, port=a.port, log_level="info")
    return 0


# `uvicorn host.bridge_server:app` support: configured by BHUKAMPA_* environment variables.
def app_factory():
    return make_app(config_from_env())


if __name__ == "__main__":
    sys.exit(main())
