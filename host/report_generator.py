#!/usr/bin/env python3
"""Standalone, printable HTML incident report for BhukampaNet.

    python3 host/report_generator.py capture.jsonl > report.html

or, from the bridge server: GET /api/report/html.

Every number in the report comes from the telemetry the target actually sent
(the "hello" line, the last "frame" line) and from an independent SHA-256 recompute
of the ledger. Nothing is estimated here. The runtime stamp ("host-posix-sim" or
"qnx8-qemu") is printed in the banner so a simulation can never be mistaken for a
QNX result. Every field that originates on the network is HTML-escaped.
"""
import datetime
import html
import json
import math
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import verify_ledger  # noqa: E402

TRUTH_PATH = os.path.join(os.path.dirname(HERE), "data", "scenarios", "scenario_truth.json")
SCENARIO_KEYS = ["gorkha_2015_m78", "kathmandu_local_m62", "truck_false_alarm", "quiet_baseline"]
ACTION_THRESHOLD_S = 10.0
DISCLAIMER = ("BhukampaNet is an engineering prototype and not a certified life-safety system; "
              "do not rely on it for operational earthquake protection.")


def e(x):
    return html.escape(str(x), quote=True)


def haversine_km(lat1, lon1, lat2, lon2):
    r = 6371.0088
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp, dl = p2 - p1, math.radians(lon2 - lon1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2 * r * math.asin(math.sqrt(a))


def load_truth(scenario_id):
    try:
        with open(TRUTH_PATH, "r", encoding="utf-8") as f:
            data = json.load(f)["scenarios"]
        return data.get(SCENARIO_KEYS[int(scenario_id)])
    except (OSError, ValueError, KeyError, IndexError, TypeError):
        return None


def _num(x, fmt="%.2f", dash="-"):
    try:
        return fmt % float(x)
    except (TypeError, ValueError):
        return dash


def _hist_rows(block, edges):
    hist = block.get("histogram") or []
    total = sum(hist) or 1
    peak = max(hist) if hist else 1
    rows = []
    for i, n in enumerate(hist):
        if n == 0:
            continue
        lo = 0 if i == 0 else edges[i - 1] if i - 1 < len(edges) else None
        hi = edges[i] if i < len(edges) else None
        label = ("%s-%s us" % (lo, hi)) if hi is not None else (">= %s us" % lo)
        width = 100.0 * n / peak
        rows.append('<tr><td>%s</td><td class="r">%d</td><td class="r">%.1f%%</td>'
                    '<td><div class="bar" style="width:%.1f%%"></div></td></tr>'
                    % (e(label), n, 100.0 * n / total, width))
    return "".join(rows)


def _latency_row(name, b):
    return ("<tr><td>%s</td><td class=\"r\">%s</td><td class=\"r\">%s</td><td class=\"r\">%s</td>"
            "<td class=\"r\">%s</td><td class=\"r\">%s</td><td class=\"r\">%s</td></tr>" %
            (e(name), e(b.get("count", 0)), e(b.get("p50_us", "-")), e(b.get("p95_us", "-")),
             e(b.get("p99_us", "-")), e(b.get("max_us", "-")), e(b.get("deadline_misses", 0))))


CSS = """
body{font:14px/1.45 -apple-system,Segoe UI,Roboto,Helvetica,Arial,sans-serif;color:#1a1d21;max-width:960px;margin:24px auto;padding:0 18px}
h1{font-size:22px;margin:0 0 2px} h2{font-size:16px;margin:26px 0 8px;border-bottom:2px solid #1a1d21;padding-bottom:3px}
.sub{color:#555;margin-bottom:12px} table{border-collapse:collapse;width:100%;margin:6px 0}
th,td{border:1px solid #c9cdd2;padding:4px 8px;text-align:left;vertical-align:top} th{background:#eef0f3}
.r{text-align:right;font-variant-numeric:tabular-nums} .mono{font-family:Consolas,Menlo,monospace;font-size:12px;word-break:break-all}
.banner{padding:8px 12px;border-left:6px solid;margin:10px 0;font-weight:600}
.sim{background:#fff4d6;border-color:#c98a00} .qnx{background:#e3f3e6;border-color:#1f7a3a}
.seal{padding:10px 12px;border:2px solid;margin:8px 0} .ok{border-color:#1f7a3a;background:#e3f3e6} .bad{border-color:#b3261e;background:#fbe4e2}
.kv td:first-child{width:260px;color:#444} .bar{height:10px;background:#3b6fb6} .note{color:#555;font-size:12px}
.warn{color:#8a5a00} footer{margin-top:28px;border-top:1px solid #999;padding-top:8px;font-size:12px;color:#444}
@media print{body{margin:0;max-width:none} h2{break-after:avoid} tr{break-inside:avoid}}
"""


def build_report(hello, frame, verification, server=None, generated_at=None):
    """hello/frame: dicts from the target (either may be None). verification: verify_ledger.verify() dict."""
    hello = hello or {}
    frame = frame or {}
    server = server or {}
    runtime = frame.get("runtime") or hello.get("runtime") or "unknown"
    is_qnx = str(runtime).startswith("qnx")
    now = generated_at or datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC")
    alert = frame.get("alert") or {}
    epi = alert.get("epicenter") or {}
    stats = frame.get("stats") or {}
    stations = frame.get("stations") or []
    edges = hello.get("bucket_edges_us") or []
    ledger_entries = (hello.get("ledger") or {}).get("entries") or []
    # the bridge server passes its merged ledger in `verification["entries"]` when it has one
    entries = verification.get("entries") or ledger_entries

    out = []
    w = out.append
    w("<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
      "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
      "<title>BhukampaNet incident report</title><style>%s</style></head><body>" % CSS)
    w("<h1>BhukampaNet &mdash; Engineering &amp; Forensic Incident Report</h1>")
    w("<div class=\"sub\">Generated %s &middot; scenario <b>%s</b> &middot; sim time %s s</div>" %
      (e(now), e(frame.get("scenario", "-")), e(_num(frame.get("sim_time_s"), "%.2f"))))
    if is_qnx:
        w("<div class=\"banner qnx\">Runtime: %s &mdash; measured on QNX.</div>" % e(runtime))
    else:
        w("<div class=\"banner sim\">Runtime: %s &mdash; HOST SIMULATION. These numbers are NOT QNX evidence "
          "and carry no real-time guarantee.</div>" % e(runtime))
    w("<div class=\"note\">%s Scenario waveforms are synthetic.</div>" % e(DISCLAIMER))
    if frame.get("best_effort_mode"):
        w("<div class=\"banner sim\">Best-effort mode: real-time priorities were NOT applied for this run.</div>")
    if frame.get("storm_active"):
        w("<div class=\"banner sim\">CPU contention storm active (%s).</div>" % e(frame.get("storm_mode", "?")))

    # ---- executive summary
    w("<h2>1. Executive summary</h2><table class=\"kv\">")
    rows = [
        ("Alert tier", "%s (tier %s)" % (alert.get("tier_name", "-"), alert.get("tier", "-"))),
        ("Stations in quorum", alert.get("quorum_count", "-")),
        ("Alert id / dispatches", "%s / %s" % (alert.get("alert_id", "-"), alert.get("dispatch_count", "-"))),
        ("Noise events rejected", alert.get("false_alarm_rejections", "-")),
        ("Process restarts survived", stats.get("supervisor_restarts", "-")),
    ]
    for k, v in rows:
        w("<tr><td>%s</td><td>%s</td></tr>" % (e(k), e(v)))
    w("</table>")

    # ---- epicenter
    w("<h2>2. Epicenter solution</h2>")
    if epi.get("valid"):
        w("<table class=\"kv\"><tr><td>TDOA epicenter</td><td>%s N, %s E</td></tr>"
          "<tr><td>Origin time (scenario clock)</td><td>%s s</td></tr>"
          "<tr><td>Fit residual</td><td>%s km</td></tr>"
          "<tr><td>Estimated Mw</td><td>%s <span class=\"warn\">(illustrative, uncalibrated Pd scaling; "
          "not an accurate magnitude)</span></td></tr>" %
          (e(_num(epi.get("lat"), "%.4f")), e(_num(epi.get("lon"), "%.4f")),
           e(_num(epi.get("origin_time_s"), "%.2f")), e(_num(epi.get("residual_km"), "%.2f")),
           e(_num(epi.get("est_mw"), "%.2f"))))
        truth = load_truth(frame.get("scenario_id")) if frame.get("scenario_id") is not None else None
        if truth and truth.get("type") == "earthquake":
            try:
                err = haversine_km(float(epi["lat"]), float(epi["lon"]), truth["epicenter_lat"], truth["epicenter_lon"])
                w("<tr><td>Synthetic ground truth</td><td>%s N, %s E, Mw %s</td></tr>"
                  "<tr><td>Epicenter error vs truth</td><td><b>%.2f km</b></td></tr>" %
                  (e(truth["epicenter_lat"]), e(truth["epicenter_lon"]), e(truth["magnitude"]), err))
            except (KeyError, TypeError, ValueError):
                pass
        w("</table>")
    else:
        w("<p>No epicenter solution (fewer than two stations in quorum).</p>")

    # ---- facilities
    w("<h2>3. Kathmandu Valley facility warning margins</h2>")
    # The ledger records the lead time at the instant the alert was dispatched: that, not the
    # countdown at the final frame, is the warning the system actually gave.
    for en in entries:
        if en.get("event") == "ALERT_DISPATCHED":
            m = re.search(r"eta\[(\w+)\]=([0-9.]+)s", str(en.get("summary", "")))
            if m:
                lead = float(m.group(2))
                w("<div class=\"seal ok\"><b>Warning lead time at alert dispatch (recorded in the hash-chained ledger, seq %s):</b> "
                  "%s S-wave ETA <b>%.1f s</b> &mdash; %+.1f s against the %.0f s action threshold.</div>" %
                  (e(en.get("seq_no")), e(m.group(1)), lead, lead - ACTION_THRESHOLD_S, ACTION_THRESHOLD_S))
            break
    names = {f.get("id"): f.get("name", "") for f in (hello.get("facilities") or [])}
    facs = alert.get("facilities") or []
    if facs and epi.get("valid"):
        w("<table><tr><th>Facility</th><th class=\"r\">S-wave ETA at latest frame (s)</th>"
          "<th class=\"r\">Margin over %.0f s action threshold (s)</th></tr>" % ACTION_THRESHOLD_S)
        for f in facs:
            eta = f.get("s_wave_eta_s")
            margin = (float(eta) - ACTION_THRESHOLD_S) if isinstance(eta, (int, float)) else None
            w("<tr><td>%s %s</td><td class=\"r\">%s</td><td class=\"r\">%s</td></tr>" %
              (e(f.get("id")), e(names.get(f.get("id"), "")), ("arrived" if isinstance(eta, (int, float)) and eta <= 0.05 else e(_num(eta, "%.1f"))),
               ("-" if isinstance(eta, (int, float)) and eta <= 0.05 else e(_num(margin, "%+.1f")))))
        w("</table><div class=\"note\">ETA = S-wave arrival time from the solved epicenter (Vs 3.45 km/s) minus the "
          "scenario clock at the latest frame; it shrinks as the scenario advances. The threshold is the "
          "project's stated usable-warning target, not a regulatory value.</div>")
    else:
        w("<p>No facility ETAs (no epicenter solution).</p>")

    # ---- stations
    w("<h2>4. Station detections</h2><table><tr><th>Station</th><th>Triggered</th><th class=\"r\">Trigger t (s)</th>"
      "<th class=\"r\">Peak (g)</th><th class=\"r\">Pd (cm)</th><th class=\"r\">tau_c (s)</th>"
      "<th class=\"r\">STA/LTA</th></tr>")
    for s in stations:
        w("<tr><td>%s</td><td>%s</td><td class=\"r\">%s</td><td class=\"r\">%s</td><td class=\"r\">%s</td>"
          "<td class=\"r\">%s</td><td class=\"r\">%s</td></tr>" %
          (e(s.get("id")), "yes" if s.get("triggered") else "no", e(_num(s.get("trigger_time_s"), "%.2f")),
           e(_num(s.get("peak_g"), "%.4f")), e(_num(s.get("pd_cm"), "%.4f")), e(_num(s.get("tau_c_s"), "%.3f")),
           e(_num(s.get("sta_lta"), "%.2f"))))
    w("</table>")

    # ---- latency
    clock = "ClockCycles()" if is_qnx else "clock_gettime(CLOCK_MONOTONIC)"
    w("<h2>5. Measured latency (%s)</h2>" % e(clock))
    w("<table><tr><th>Interval</th><th class=\"r\">Samples</th><th class=\"r\">p50 (us)</th><th class=\"r\">p95 (us)</th>"
      "<th class=\"r\">p99 (us)</th><th class=\"r\">max (us)</th><th class=\"r\">Deadline misses</th></tr>")
    d2q = stats.get("detect_to_quorum") or {}
    s2d = stats.get("sample_to_detect") or {}
    w(_latency_row("Trigger sent -> quorum decision (quorumd)", d2q))
    w(_latency_row("Sample received -> detection (detectd)", s2d))
    w("</table>")
    if d2q.get("histogram"):
        w("<div class=\"note\">Trigger -> quorum latency histogram (non-empty buckets)</div>"
          "<table><tr><th>Bucket</th><th class=\"r\">n</th><th class=\"r\">share</th><th style=\"width:45%%\"></th></tr>%s</table>"
          % _hist_rows(d2q, edges))
    w("<div class=\"note\">Percentiles are computed over the last 4096 samples; max and the miss counter are lifetime. "
      "%s</div>" % ("Measured on QNX." if is_qnx else
                    "Host simulation: scheduling is not real-time, so tail latency here proves nothing about QNX."))

    # ---- ledger
    w("<h2>6. Tamper-evident event ledger</h2>")
    valid = bool(verification.get("valid"))
    w("<div class=\"seal %s\"><b>SHA-256 chain: %s</b><br>Entries independently recomputed in Python (hashlib): %s "
      "(seq %s..%s)<br>Head hash: <span class=\"mono\">%s</span><br>%s</div>" %
      ("ok" if valid else "bad", "VERIFIED" if valid else "NOT VERIFIED",
       e(verification.get("checked_entries", 0)), e(verification.get("first_seq_no")),
       e(verification.get("last_seq_no")), e(verification.get("head_hash")),
       e("Chain anchored at genesis." if verification.get("anchored_at_genesis")
         else "Ring wrapped: the oldest retained entry is an unverifiable anchor; its own hash was still checked.")))
    for p in verification.get("problems") or []:
        w("<div class=\"warn\">&bull; %s</div>" % e(p))
    w("<table><tr><th class=\"r\">Seq</th><th>Event</th><th>Summary</th><th>Hash</th></tr>")
    for en in entries[-40:]:
        w("<tr><td class=\"r\">%s</td><td>%s</td><td>%s</td><td class=\"mono\">%s&hellip;</td></tr>" %
          (e(en.get("seq_no")), e(en.get("event", en.get("event_code"))), e(en.get("summary")),
           e(str(en.get("hash", ""))[:16])))
    w("</table>")
    if len(entries) > 40:
        w("<div class=\"note\">Showing the latest 40 of %d entries.</div>" % len(entries))

    if server:
        w("<h2>7. Bridge notes</h2><table class=\"kv\">")
        for k in ("mode", "frames_received", "frames_spooled_offline", "frames_dropped_offline",
                  "ledger_sessions", "reconnects"):
            if k in server:
                w("<tr><td>%s</td><td>%s</td></tr>" % (e(k), e(server[k])))
        w("</table>")

    w("<footer>%s<br>Report generated by host/report_generator.py from target telemetry; "
      "verify the ledger yourself with <span class=\"mono\">python3 host/verify_ledger.py</span>.</footer>"
      "</body></html>" % e(DISCLAIMER))
    return "".join(out)


def from_capture(path):
    """Build a report from a recorded JSONL capture (hello + frames)."""
    hello = frame = None
    store = {}
    import gzip
    opener = gzip.open if path.endswith(".gz") else open
    with opener(path, "rt", encoding="utf-8") as f:
        for line in f:
            try:
                m = json.loads(line)
            except ValueError:
                continue
            t = m.get("type")
            if t == "hello":
                hello = m
                for en in (m.get("ledger") or {}).get("entries") or []:
                    store[en["seq_no"]] = en
            elif t == "frame":
                frame = m
                for en in (m.get("ledger_tail") or {}).get("entries") or []:
                    store[en["seq_no"]] = en
    entries = [store[k] for k in sorted(store)]
    ver = verify_ledger.verify({"entries": entries})
    ver["entries"] = entries
    return build_report(hello, frame, ver)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("usage: report_generator.py <capture.jsonl>", file=sys.stderr)
        sys.exit(2)
    try:
        sys.stdout.write(from_capture(sys.argv[1]))
    except OSError as err:
        print("report_generator: %s" % err, file=sys.stderr)
        sys.exit(2)
