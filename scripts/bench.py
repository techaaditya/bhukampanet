#!/usr/bin/env python3
"""BhukampaNet benchmark harness (driven by scripts/run_qnx_benchmarks.sh).

Runs three reproducible experiments against a stack started by `supervisord`,
either on this machine (--mode host, POSIX simulation) or on a QNX 8.0 target
over SSH (--mode qnx), and writes evidence JSON files:

  scenarios_<tag>.json         4-scenario verification suite
  storm_comparison_<tag>.json  CPU storm: real-time (SCHED_FIFO) vs best-effort
  fault_recovery_<tag>.json    kill -9 of quorumd / detectd mid-quake

<tag> is "host" or "qnx8". Every file records the runtime the DAEMONS report
about themselves ("host-posix-sim" or "qnx8-qemu"): the harness reads it from the
target's own status document and refuses to continue if it disagrees with the
requested mode. Nothing here is estimated: every number is read back from the
target's vault or from the processes' own log lines.

BhukampaNet is an engineering prototype, not a certified life-safety system.
"""
import argparse
import datetime
import json
import math
import os
import platform
import re
import shlex
import subprocess
import sys
import time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TRUTH_PATH = os.path.join(REPO, "data", "scenarios", "scenario_truth.json")

# (cli name, scenario id, truth key)
SCENARIOS = [
    ("gorkha", 0, "gorkha_2015_m78"),
    ("local", 1, "kathmandu_local_m62"),
    ("truck", 2, "truck_false_alarm"),
    ("quiet", 3, "quiet_baseline"),
]
KTM_LON = 85.3240
DISCLAIMER = ("BhukampaNet is an engineering prototype and not a certified life-safety system; "
              "do not rely on it for operational earthquake protection. Scenarios are synthetic.")


def haversine_km(lat1, lon1, lat2, lon2):
    r = 6371.0088
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp, dl = p2 - p1, math.radians(lon2 - lon1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2 * r * math.asin(math.sqrt(a))


class BenchError(RuntimeError):
    pass


# ----------------------------------------------------------------------- target
class Target:
    """Runs shell commands locally or on the QNX target over ssh."""

    def __init__(self, a):
        self.mode = a.mode
        if self.mode == "host":
            self.bin = os.path.abspath(a.bin_dir)
            self.data = os.path.abspath(a.data_dir)
            self.work = "/tmp/bk_bench"
            self.ssh = None
        else:
            self.bin = a.remote_dir + "/bin"
            self.data = a.remote_dir + "/data/scenarios"
            self.work = a.remote_dir + "/run"
            self.ssh = ["ssh", "-p", str(a.port), "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=no",
                        "-o", "UserKnownHostsFile=/dev/null", "-o", "LogLevel=ERROR",
                        "%s@%s" % (a.user, a.host)]
        self.sh("mkdir -p %s" % self.work)

    def sh(self, cmd, timeout=120):
        argv = ["sh", "-c", cmd] if self.ssh is None else self.ssh + [cmd]
        try:
            p = subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            return 124, "", "timeout"
        return p.returncode, p.stdout, p.stderr

    def bg(self, name, cmd):
        """Start `cmd` detached; stdout/stderr go to <work>/<name>.out/.err, pid to <name>.pid."""
        w = self.work
        inner = "echo $$ > %s/%s.pid; exec %s" % (w, name, cmd)
        full = "rm -f %s/%s.out %s/%s.err; nohup sh -c %s </dev/null >%s/%s.out 2>%s/%s.err &" % (
            w, name, w, name, shlex.quote(inner), w, name, w, name)
        rc, _, err = self.sh(full)
        if rc != 0:
            raise BenchError("cannot start %s: %s" % (name, err))

    def pid(self, name):
        rc, out, _ = self.sh("cat %s/%s.pid 2>/dev/null" % (self.work, name))
        out = out.strip()
        return int(out) if rc == 0 and out.isdigit() else 0

    def alive(self, pid):
        return pid > 0 and self.sh("kill -0 %d 2>/dev/null" % pid)[0] == 0

    def read(self, name, ext):
        return self.sh("cat %s/%s.%s 2>/dev/null" % (self.work, name, ext))[1]

    def ctl(self, *args):
        return self.sh("%s/bhukampa_ctl %s" % (self.bin, " ".join(args)), timeout=30)

    def ctl_json(self, doc):
        rc, out, err = self.ctl(doc)
        if rc != 0:
            raise BenchError("bhukampa_ctl %s failed: %s" % (doc, err.strip()))
        return json.loads(out)

    def stop(self, name, sig="TERM", wait_s=10.0):
        pid = self.pid(name)
        if not self.alive(pid):
            return
        self.sh("kill -%s %d" % (sig, pid))
        end = time.time() + wait_s
        while time.time() < end and self.alive(pid):
            time.sleep(0.1)
        if self.alive(pid):
            self.sh("kill -KILL %d" % pid)

    def cleanup(self):
        for n in ("storm", "sup"):
            self.stop(n)
        if self.mode == "host":
            self.sh("rm -rf /tmp/bhukampa_*.sock /tmp/bhukampa_dev")


# ------------------------------------------------------------------ stack control
def start_stack(t, sensord_args, best_effort=False):
    t.cleanup()
    flags = "--best-effort " if best_effort else ""
    t.bg("sup", "%s/supervisord %s-b %s -- -d %s %s" % (t.bin, flags, t.bin, t.data, sensord_args))
    end = time.time() + 20
    while time.time() < end:
        rc, out, _ = t.ctl("status")
        if rc == 0:
            try:
                st = json.loads(out)
                if st.get("quorumd_pid") and st.get("detectd_pid"):
                    return st
            except ValueError:
                pass
        time.sleep(0.2)
    raise BenchError("stack did not come up; supervisord log:\n" + t.read("sup", "err")[-2000:])


def wait_done(t, frames, timeout_s):
    end = time.time() + timeout_s
    st = None
    while time.time() < end:
        try:
            st = t.ctl_json("status")
        except (BenchError, ValueError):
            time.sleep(0.2)
            continue
        if st["frame_idx"] >= frames - 1:
            time.sleep(0.4)   # let quorumd publish the last state
            return t.ctl_json("status")
        time.sleep(0.25)
    raise BenchError("scenario did not finish within %.0f s (last frame %s)" %
                     (timeout_s, st and st.get("frame_idx")))


def collect(t):
    return {"status": t.ctl_json("status"), "stats": t.ctl_json("stats"), "ledger": t.ctl_json("ledger"),
            "verify_rc": t.ctl("verify")[0], "verify_text": t.ctl("verify")[1].strip()}


def stop_stack(t):
    t.stop("sup", "TERM", wait_s=15)
    return t.read("sup", "err")


def parse_log(log):
    out = {"rt_not_granted": len(re.findall(r"SCHED_FIFO \d+ not granted", log)),
           "mlock_failed": len(re.findall(r"mlockall failed", log)),
           "seqlock_repairs": len(re.findall(r"repaired", log))}
    m = re.search(r"sensord: stop\. ticks=(\d+) sent=(\d+) failed=(\d+) blackout_dropped=(\d+) "
                  r"lateness avg=(\d+)us max=(\d+)us reconnects=(\d+)", log)
    if m:
        k = ["ticks", "sent", "failed", "blackout_dropped", "lateness_avg_us", "lateness_max_us", "reconnects"]
        out["sensord"] = dict(zip(k, (int(x) for x in m.groups())))
    return out


def lat(block):
    keys = ("count", "min_us", "p50_us", "p95_us", "p99_us", "max_us", "deadline_misses")
    return {k: block[k] for k in keys}


def check_runtime(t, st):
    want = "host-posix-sim" if t.mode == "host" else "qnx8-qemu"
    if st["runtime"] != want:
        raise BenchError("target reports runtime %r but --mode %s expects %r" % (st["runtime"], t.mode, want))
    return st["runtime"]


def hardware(t, a):
    if t.mode == "host":
        cpu = ""
        try:
            for line in open("/proc/cpuinfo"):
                if line.startswith("model name"):
                    cpu = line.split(":", 1)[1].strip()
                    break
        except OSError:
            pass
        return {"platform": platform.platform(), "machine": platform.machine(), "cpu_model": cpu or "unknown",
                "logical_cpus": os.cpu_count(), "container": os.path.exists("/.dockerenv"),
                "note": "POSIX host simulation: Linux scheduler, NOT QNX Neutrino"}
    rc, uname, _ = t.sh("uname -a")
    rc, info, _ = t.sh("pidin info 2>/dev/null | head -8")
    return {"uname": uname.strip(), "pidin_info": info.strip(),
            "qemu_flags": os.environ.get("QEMU_FLAGS", "unknown (set QEMU_FLAGS when launching)"),
            "ssh_target": "%s:%s" % (a.host, a.port)}


def header(t, a, experiment, runtime):
    try:
        commit = subprocess.run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"], capture_output=True,
                                text=True).stdout.strip()
    except OSError:
        commit = ""
    return {"schema": 1, "experiment": experiment, "runtime": runtime, "mode": t.mode,
            "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "git_commit": commit or "unknown", "speed": a.speed,
            "timing_valid": a.speed == 1.0, "hardware": hardware(t, a), "disclaimer": DISCLAIMER}


def write_evidence(a, tag, name, doc):
    os.makedirs(a.out, exist_ok=True)
    path = os.path.join(a.out, "%s_%s.json" % (name, tag))
    with open(path, "w") as f:
        json.dump(doc, f, indent=2, sort_keys=False)
        f.write("\n")
    print("wrote", path)


# ------------------------------------------------------------- experiment 1
def evaluate_scenario(name, truth, res):
    st, led = res["status"], res["ledger"]
    entries = led["entries"]
    trig = [e for e in entries if e["event"] == "TRIGGER"]
    first = None
    if trig:
        m = re.search(r"TRIGGER (NP-\w+)", trig[0]["summary"])
        first = m.group(1) if m else None
    epi = st["epicenter"]
    out = {"final_tier": st["tier_name"], "alert_id": st["alert_id"], "dispatch_count": st["dispatch_count"],
           "false_alarm_rejections": st["false_alarm_rejections"], "quorum_count": st["quorum_count"],
           "first_trigger_station": first, "trigger_events": len(trig),
           "ledger_chain_ok": led["chain_ok"], "ledger_entries": led["count"]}
    checks = {"ledger_chain_ok": led["chain_ok"] and res["verify_rc"] == 0}
    if truth["type"] == "earthquake":
        out["epicenter"] = {"lat": epi["lat"], "lon": epi["lon"], "origin_time_s": epi["origin_time_s"],
                            "est_mw": epi["est_mw"]}
        err = haversine_km(epi["lat"], epi["lon"], truth["epicenter_lat"], truth["epicenter_lon"])
        out["epicenter_error_km"] = round(err, 2)
        out["truth"] = {"lat": truth["epicenter_lat"], "lon": truth["epicenter_lon"], "mw": truth["magnitude"]}
        disp = [e for e in entries if e["event"] == "ALERT_DISPATCHED"]
        eta = None
        if disp:
            m = re.search(r"eta\[TUTH\]=([\d.]+)s", disp[0]["summary"])
            eta = float(m.group(1)) if m else None
        out["regional_alert_eta_tuth_s"] = eta
        checks.update({"confirmed_quake": st["tier"] == 3, "single_alert_single_dispatch":
                       st["alert_id"] == 1 and st["dispatch_count"] == 1, "no_false_alarms":
                       st["false_alarm_rejections"] == 0})
        if name == "gorkha":
            checks.update({"first_station_GRK": first == "NP-GRK", "epicenter_within_12km": err < 12.0,
                           "regional_eta_gt_10s": eta is not None and eta > 10.0,
                           "mw_in_7.0_8.3": 7.0 <= epi["est_mw"] <= 8.3})
        else:
            checks.update({"first_station_DHK": first == "NP-DHK", "epicenter_east_of_kathmandu":
                           epi["lon"] > KTM_LON, "epicenter_within_15km_regression_bound": err < 15.0})
    elif name == "truck":
        checks.update({"no_regional_alert": st["tier"] == 0 and st["alert_id"] == 0 and st["dispatch_count"] == 0,
                       "one_noise_rejection": st["false_alarm_rejections"] == 1, "first_station_KTM": first == "NP-KTM"})
    else:
        checks.update({"no_triggers": len(trig) == 0, "nominal": st["tier"] == 0 and st["alert_id"] == 0,
                       "no_false_alarms": st["false_alarm_rejections"] == 0})
    out["checks"] = checks
    out["passed"] = all(checks.values())
    return out


def run_scenarios(t, a):
    truth = json.load(open(TRUTH_PATH))["scenarios"]
    results, runtime = {}, None
    for name, sid, key in SCENARIOS:
        tr = truth[key]
        print("[scenarios] %s (speed %gx)" % (name, a.speed))
        start_stack(t, "-x %g -s %d" % (a.speed, sid))
        res = wait_done(t, tr["num_frames"], tr["duration_s"] / a.speed + 40) and collect(t)
        runtime = check_runtime(t, res["status"])
        log = parse_log(stop_stack(t))
        ev = evaluate_scenario(name, tr, res)
        ev.update({"scenario_file": key + ".bin", "frames": tr["num_frames"], "duration_s": tr["duration_s"],
                   "detect_to_quorum_us": lat(res["stats"]["detect_to_quorum"]),
                   "sample_to_detect_us": lat(res["stats"]["sample_to_detect"]), "process_log": log,
                   "realtime_priorities_granted": log["rt_not_granted"] == 0})
        results[name] = ev
        print("    passed=%s tier=%s" % (ev["passed"], ev["final_tier"]))
    doc = header(t, a, "scenario_verification_suite", runtime)
    doc["all_passed"] = all(r["passed"] for r in results.values())
    doc["scenarios"] = results
    return doc


# ------------------------------------------------------------- experiment 2
def storm_threads(t, a):
    if a.storm_threads:
        return a.storm_threads
    if t.mode == "host":
        return os.cpu_count() or 2
    return 2


def run_condition(t, a, label, best_effort, storm_mode, threads):
    tr = json.load(open(TRUTH_PATH))["scenarios"]["gorkha_2015_m78"]
    t.cleanup()
    storm = None
    if storm_mode:
        dur = int(tr["duration_s"] / a.speed) + 15
        t.bg("storm", "%s/stormd --mode %s --duration %d --threads %d" % (t.bin, storm_mode, dur, threads))
        time.sleep(1.0)
    start_stack(t, "-x %g -s 0" % a.speed, best_effort=best_effort)
    res = wait_done(t, tr["num_frames"], tr["duration_s"] / a.speed + 60) and collect(t)
    runtime = check_runtime(t, res["status"])
    log = parse_log(stop_stack(t))
    storm_json = None
    if storm_mode:
        t.stop("storm", "TERM", wait_s=15)
        for line in t.read("storm", "out").splitlines():
            if line.startswith("{"):
                storm_json = json.loads(line)
    st = res["status"]
    sd = log.get("sensord", {})
    cond = {"label": label, "scheduling": "best-effort (all SCHED_OTHER, equal priority)" if best_effort
            else "real-time (SCHED_FIFO 45..62)", "storm": storm_mode or "none",
            "realtime_priorities_granted": (log["rt_not_granted"] == 0) and not best_effort,
            "sample_to_detect_us": lat(res["stats"]["sample_to_detect"]),
            "detect_to_quorum_us": lat(res["stats"]["detect_to_quorum"]),
            "sensord": sd, "final_tier": st["tier_name"], "alert_id": st["alert_id"],
            "dispatch_count": st["dispatch_count"], "frames_failed": sd.get("failed"),
            "ledger_chain_ok": res["ledger"]["chain_ok"], "storm_report": storm_json, "process_log": log}
    return cond, runtime


def run_storm(t, a):
    thr = storm_threads(t, a)
    runs, runtime = [], None
    for label, be, mode in (("baseline_no_storm", False, None), ("realtime_with_storm", False, "protected"),
                            ("best_effort_with_storm", True, "unprotected")):
        print("[storm] %s (%d storm threads, speed %gx)" % (label, thr, a.speed))
        cond, runtime = run_condition(t, a, label, be, mode, thr)
        runs.append(cond)
    by = {r["label"]: r for r in runs}
    rt, be = by["realtime_with_storm"], by["best_effort_with_storm"]
    notes = []
    if not rt["realtime_priorities_granted"]:
        notes.append("WARNING: SCHED_FIFO was NOT granted to the workers in 'realtime_with_storm' (see "
                     "process_log.rt_not_granted). That condition was not actually protected, so the "
                     "comparison below does not demonstrate real-time isolation.")
    if a.speed != 1.0:
        notes.append("Accelerated replay (speed %gx): latency numbers are not valid timing evidence." % a.speed)
    comp = {}
    for metric in ("sample_to_detect_us", "detect_to_quorum_us"):
        for p in ("p50_us", "p95_us", "p99_us", "max_us"):
            r, b, base = rt[metric][p], be[metric][p], by["baseline_no_storm"][metric][p]
            comp["%s.%s" % (metric, p)] = {"baseline": base, "realtime_storm": r, "best_effort_storm": b,
                                           "best_effort_over_realtime": round(b / r, 2) if r else None}
    doc = header(t, a, "cpu_storm_realtime_vs_best_effort", runtime)
    doc.update({"scenario": "gorkha_2015_m78", "storm_threads": thr, "conditions": runs, "comparison": comp,
                "notes": notes})
    return doc


# ------------------------------------------------------------- experiment 3
def run_fault(t, a):
    truth = json.load(open(TRUTH_PATH))["scenarios"]["gorkha_2015_m78"]
    print("[fault] kill -9 quorumd/detectd x%d each, mid-quake (speed %gx)" % (a.kill_repeats, a.speed))
    start_stack(t, "-x %g -s 0" % a.speed)
    end = time.time() + truth["duration_s"] / a.speed + 30
    st = None
    while time.time() < end:
        st = t.ctl_json("status")
        if st["tier"] == 3:
            break
        time.sleep(0.1)
    if not st or st["tier"] != 3:
        raise BenchError("quake never reached CONFIRMED_QUAKE before the kills")
    runtime = check_runtime(t, st)
    alert_before = {"alert_id": st["alert_id"], "dispatch_count": st["dispatch_count"], "tier": st["tier"],
                    "epicenter": st["epicenter"]}

    kills, expected_restarts, min_tier = [], 0, 3
    for rep in range(a.kill_repeats):
        for name in ("quorumd", "detectd"):
            st = t.ctl_json("status")
            old = st["%s_pid" % name]
            t.sh("kill -9 %d" % old)
            expected_restarts += 1
            t_kill = time.time()
            new = old
            while time.time() - t_kill < 8:
                st = t.ctl_json("status")
                new = st["%s_pid" % name]
                if new not in (0, old) and st["supervisor_restarts"] >= expected_restarts:
                    break
                time.sleep(0.02)
            ok = new not in (0, old)
            min_tier = min(min_tier, st["tier"])
            kills.append({"n": len(kills) + 1, "worker": name, "old_pid": old, "new_pid": new, "respawned": ok,
                          "tier_after": st["tier"], "alert_id_after": st["alert_id"],
                          "dispatch_count_after": st["dispatch_count"],
                          "observed_by_harness_s": round(time.time() - t_kill, 3)})
            time.sleep(0.4)

    res = wait_done(t, truth["num_frames"], truth["duration_s"] / a.speed + 60) and collect(t)
    log = parse_log(stop_stack(t))
    st, led = res["status"], res["ledger"]
    rec = []
    for e in led["entries"]:
        m = re.match(r"RECOVERED (\w+) \(signal (\d+)\) pid=(\d+) spawn=([\d.]+)ms(?: ready=([\d.]+)ms)? restart#(\d+)",
                     e["summary"])
        if m:
            rec.append({"worker": m.group(1), "signal": int(m.group(2)), "new_pid": int(m.group(3)),
                        "death_to_spawn_ms": float(m.group(4)),
                        "death_to_ready_ms": float(m.group(5)) if m.group(5) else None,
                        "restart_no": int(m.group(6))})

    def pct(vals, p):
        vals = sorted(vals)
        return vals[max(0, math.ceil(p / 100 * len(vals)) - 1)] if vals else None

    summary = {}
    for w in ("quorumd", "detectd"):
        sp = [r["death_to_spawn_ms"] for r in rec if r["worker"] == w]
        rd = [r["death_to_ready_ms"] for r in rec if r["worker"] == w and r["death_to_ready_ms"] is not None]
        summary[w] = {"samples": len(sp), "death_to_spawn_ms": {"p50": pct(sp, 50), "p95": pct(sp, 95), "max": max(sp) if sp else None},
                      "death_to_ready_ms": {"p50": pct(rd, 50), "p95": pct(rd, 95), "max": max(rd) if rd else None}}
    epi = st["epicenter"]
    err = haversine_km(epi["lat"], epi["lon"], truth["epicenter_lat"], truth["epicenter_lon"])
    checks = {"all_kills_respawned": all(k["respawned"] for k in kills),
              "restarts_equal_kills": st["supervisor_restarts"] == expected_restarts,
              "zero_lost_latches_tier_never_dropped": min_tier == 3 and st["tier"] == 3,
              "exactly_one_alert_no_double_dispatch": st["alert_id"] == 1 and st["dispatch_count"] == 1,
              "ledger_chain_ok": led["chain_ok"] and res["verify_rc"] == 0,
              "all_recoveries_in_ledger": len(rec) == expected_restarts,
              "epicenter_still_within_12km": err < 12.0}
    doc = header(t, a, "mid_quake_fault_containment", runtime)
    doc.update({"scenario": "gorkha_2015_m78", "kills": kills, "kill_signal": "SIGKILL (kill -9)",
                "alert_before_kills": alert_before,
                "alert_after": {"tier": st["tier_name"], "alert_id": st["alert_id"],
                                "dispatch_count": st["dispatch_count"], "epicenter_error_km": round(err, 2)},
                "supervisor_restarts": st["supervisor_restarts"], "recoveries_from_ledger": rec,
                "recovery_summary": summary, "ledger_entries": led["count"], "verify_text": res["verify_text"],
                "process_log": log, "checks": checks, "passed": all(checks.values()),
                "recovery_time_note": "death_to_spawn: waitid() wake-up to posix_spawn() return; death_to_ready: "
                                      "until the respawned server published its IPC channel. Both stamped by "
                                      "supervisord with rt_now_ns()."})
    return doc


# ------------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mode", choices=("host", "qnx"), required=True)
    ap.add_argument("--out", default=os.path.join(REPO, "evidence"))
    ap.add_argument("--speed", type=float, default=1.0, help="sensord replay speed; only 1 gives valid timing")
    ap.add_argument("--only", default="scenarios,storm,fault")
    ap.add_argument("--bin-dir", default=os.path.join(REPO, "build", "host"))
    ap.add_argument("--data-dir", default=os.path.join(REPO, "data", "scenarios"))
    ap.add_argument("--storm-threads", type=int, default=0)
    ap.add_argument("--kill-repeats", type=int, default=5)
    ap.add_argument("--host", default=os.environ.get("QNX_TARGET_HOST", "localhost"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("QNX_SSH_PORT", "2222")))
    ap.add_argument("--user", default=os.environ.get("QNX_SSH_USER", "root"))
    ap.add_argument("--remote-dir", default=os.environ.get("QNX_REMOTE_DIR", "/tmp/bhukampa"))
    a = ap.parse_args()
    if a.speed <= 0 or a.kill_repeats < 1:
        ap.error("--speed must be > 0 and --kill-repeats >= 1")

    t = Target(a)
    todo = [x.strip() for x in a.only.split(",") if x.strip()]
    bad = [x for x in todo if x not in ("scenarios", "storm", "fault")]
    if bad:
        ap.error("unknown experiment(s): %s" % ",".join(bad))
    rc = 0
    try:
        for exp in todo:
            doc = {"scenarios": run_scenarios, "storm": run_storm, "fault": run_fault}[exp](t, a)
            tag = "host" if doc["runtime"] == "host-posix-sim" else "qnx8"
            name = {"scenarios": "scenarios", "storm": "storm_comparison", "fault": "fault_recovery"}[exp]
            write_evidence(a, tag, name, doc)
            if exp == "scenarios" and not doc["all_passed"]:
                rc = 1
            if exp == "fault" and not doc["passed"]:
                rc = 1
    except BenchError as e:
        print("bench: ERROR:", e, file=sys.stderr)
        rc = 1
    finally:
        t.cleanup()
    return rc


if __name__ == "__main__":
    sys.exit(main())
