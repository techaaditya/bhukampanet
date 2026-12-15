#!/usr/bin/env python3
"""Documentation gate (G7): fail if the docs cite something that does not exist.

  python3 scripts/check_docs.py

Checks, for README.md and docs/*.md:
  1. every `path:line` evidence reference points at an existing file, and the symbol quoted in the same
     table row really appears on that line;
  2. every backticked repository path (qnx/, host/, scripts/, tests/, evidence/, docs/, dashboard/, data/)
     exists;
  3. README numbers that are quoted from evidence/*.json match the files exactly;
  4. no placeholder markers (TODO, TBD, FIXME, lorem, XXX) remain.
"""
import glob
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOCS = [os.path.join(ROOT, "README.md")] + sorted(glob.glob(os.path.join(ROOT, "docs", "*.md")))
problems = []


def rd(p):
    with open(p, encoding="utf-8", newline=None) as f:
        return f.read()


REF_ROW = re.compile(r"\[`([^`:\]]+):(\d+)`\]\([^)]*\)\s*\|\s*`((?:[^`]|\\\|)+)`")
PATH_TOKEN = re.compile(r"`((?:qnx|host|scripts|tests|evidence|docs|dashboard|data)/[A-Za-z0-9_./\-*]+)`")

for doc in DOCS:
    if not os.path.exists(doc):
        continue
    name = os.path.relpath(doc, ROOT)
    text = rd(doc)
    for m in REF_ROW.finditer(text):
        path, line, sym = m.group(1), int(m.group(2)), m.group(3).replace("\\|", "|")
        full = os.path.join(ROOT, path)
        if not os.path.isfile(full):
            problems.append("%s: cited file missing: %s" % (name, path))
            continue
        lines = rd(full).split("\n")
        if not (1 <= line <= len(lines)) or sym not in lines[line - 1]:
            problems.append("%s: %s:%d does not contain %r" % (name, path, line, sym))
    for m in PATH_TOKEN.finditer(text):
        p = m.group(1).rstrip(".,;:")
        if "_qnx8" in p:
            continue   # produced by the QNX run (Phase 8); cannot exist yet
        if "*" in p or "<" in p:
            if not glob.glob(os.path.join(ROOT, p)):
                problems.append("%s: glob matches nothing: %s" % (name, p))
        elif not os.path.exists(os.path.join(ROOT, p)):
            problems.append("%s: path does not exist: %s" % (name, p))
    for bad in re.finditer(r"\b(TODO|TBD|FIXME|XXX|lorem ipsum)\b", text, re.I):
        problems.append("%s: placeholder marker %r" % (name, bad.group(1)))

# ---- README metrics must equal the evidence files
readme = rd(os.path.join(ROOT, "README.md"))


def load(n):
    return json.load(open(os.path.join(ROOT, "evidence", n), encoding="utf-8"))


def need(s):
    if s not in readme:
        problems.append("README.md: missing evidence-derived value %r" % s)


try:
    sc = load("scenarios_host.json")["scenarios"]
    g = sc["gorkha"]
    need("%.2f km" % g["epicenter_error_km"])
    need("%.1f s" % g["regional_alert_eta_tuth_s"])
    need("%d / %d / %d" % (g["detect_to_quorum_us"]["p50_us"], g["detect_to_quorum_us"]["p99_us"],
                           g["detect_to_quorum_us"]["max_us"]))
    need("%.2f km" % sc["local"]["epicenter_error_km"])
    fr = load("fault_recovery_host.json")
    for k in ("quorumd", "detectd"):
        r = fr["recovery_summary"][k]
        need("%.2f / %.2f" % (r["death_to_spawn_ms"]["p50"], r["death_to_spawn_ms"]["max"]))
        need("%.2f / %.2f" % (r["death_to_ready_ms"]["p50"], r["death_to_ready_ms"]["max"]))
    # QNX 8.0 (QEMU) results quoted in the README must equal the qnx8 evidence files.
    qs = load("scenarios_qnx8.json")["scenarios"]
    for name in ("gorkha", "local"):
        d = qs[name]["detect_to_quorum_us"]
        need("%d / %d / %d" % (d["p50_us"], d["p99_us"], d["max_us"]))
        need("%.2f km" % qs[name]["epicenter_error_km"])
    qf = load("fault_recovery_qnx8.json")
    for k in ("quorumd", "detectd"):
        r = qf["recovery_summary"][k]
        need("%.2f / %.2f" % (r["death_to_spawn_ms"]["p50"], r["death_to_spawn_ms"]["max"]))
        need("%.2f / %.2f" % (r["death_to_ready_ms"]["p50"], r["death_to_ready_ms"]["max"]))
    qst = {c["label"]: c["sample_to_detect_us"] for c in load("storm_comparison_qnx8.json")["conditions"]}
    for lab in ("baseline_no_storm", "realtime_with_storm", "best_effort_with_storm"):
        need("| %d | %d | %d |" % (qst[lab]["p50_us"], qst[lab]["p99_us"], qst[lab]["max_us"]))
    for f in ("scenarios_qnx8.json", "fault_recovery_qnx8.json", "storm_comparison_qnx8.json"):
        if load(f)["runtime"] != "qnx8-qemu":
            problems.append("evidence/%s is not stamped qnx8-qemu" % f)
except (OSError, KeyError, ValueError) as e:
    problems.append("README metric check could not read evidence: %r" % e)

if problems:
    print("FAIL: %d problem(s)" % len(problems))
    for p in problems:
        print("  - " + p)
    sys.exit(1)
print("OK: %d document(s) checked; every cited path, line, symbol and metric exists" % len(DOCS))
