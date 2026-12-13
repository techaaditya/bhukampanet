#!/usr/bin/env python3
"""Deterministic 5-station Nepal seismic scenario generator for BhukampaNet.

Writes, for each scenario, a compact binary file (64-byte header followed by
float32 frames of 5 station samples in g at 100 Hz), a human-readable CSV copy,
and a single `scenario_truth.json` holding the ground truth (arrival times,
realised peaks, SHA-256 of every file) that the C unit tests and evidence
scripts compare against.

The signals are synthetic: sums of sinusoids with fixed-seed random phases,
shaped by P- and S-wave envelopes whose arrival times come straight from
straight-ray hypocentral travel times (Vp = 6.0 km/s, Vs = 3.45 km/s). Peak
amplitudes follow a simple magnitude/distance attenuation law chosen to land
in the published range for the 2015 Gorkha event (~0.2 g in the Kathmandu
basin). They are NOT recordings. Use data/import_cesmd_csv.py to ingest real
strong-motion records into the same binary format.

Pure standard library; no numpy required.

Usage:
    python3 data/generate_scenarios.py            # (re)generate everything
    python3 data/generate_scenarios.py --check    # verify committed files
"""
import argparse
import hashlib
import json
import math
import os
import random
import struct
import sys

# ---- Wire format: must match qnx/common/bhukampa_proto.h -------------------
MAGIC = 0x43534B42          # "BKSC" little-endian
VERSION = 1
NUM_STATIONS = 5
RATE_HZ = 100
HEADER_FMT = "<6I4f24s"     # 64 bytes
HEADER_BYTES = struct.calcsize(HEADER_FMT)
FRAME_FMT = "<5f"
FRAME_BYTES = struct.calcsize(FRAME_FMT)
assert HEADER_BYTES == 64 and FRAME_BYTES == 20

# ---- Physical model --------------------------------------------------------
VP_KMS = 6.0
VS_KMS = 3.45
REF_LAT, REF_LON = 27.7172, 85.3240
KM_PER_DEG_LAT = 110.574
KM_PER_DEG_LON = 98.5465

# Same order as BHUKAMPA_STATIONS in bhukampa_proto.h.
STATIONS = [
    ("NP-GRK", 28.2305, 84.7314),
    ("NP-NWK", 27.9130, 85.1646),
    ("NP-KTM", 27.7172, 85.3240),
    ("NP-DHK", 27.6195, 85.5386),
    ("NP-HTD", 27.4287, 85.0322),
]

NOISE_WHITE_G = 0.00030     # white-noise sigma
MICROSEISM = ((0.20, 0.00020), (0.35, 0.00015))  # (Hz, amplitude g)

OUT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "scenarios")


def to_xy(lat, lon):
    return ((lon - REF_LON) * KM_PER_DEG_LON, (lat - REF_LAT) * KM_PER_DEG_LAT)


def hypo_dist_km(lat, lon, depth_km, stn_lat, stn_lon):
    ex, ey = to_xy(lat, lon)
    sx, sy = to_xy(stn_lat, stn_lon)
    return math.sqrt((ex - sx) ** 2 + (ey - sy) ** 2 + depth_km ** 2)


def pga_s_g(mag, hypo_km):
    """Simple attenuation law, clipped to a physical range (g)."""
    log_pga = 0.45 * (mag - 6.0) - 1.1 * math.log10(hypo_km + 15.0) + 0.70
    return min(1.0, 10.0 ** log_pga)


def ambient_noise(rng, n_samples):
    """Himalayan microseismic background: white noise + two slow tones."""
    tones = [(f, a, rng.uniform(0.0, 2.0 * math.pi)) for f, a in MICROSEISM]
    out = []
    for i in range(n_samples):
        t = i / RATE_HZ
        v = rng.gauss(0.0, NOISE_WHITE_G)
        for f, a, ph in tones:
            v += a * math.sin(2.0 * math.pi * f * t + ph)
        out.append(v)
    return out


def oscillator(rng, f_lo, f_hi, n_tones=7):
    """Fixed-seed random multi-tone: returns f(tau) with unit-order amplitude."""
    tones = [(rng.uniform(f_lo, f_hi), rng.uniform(0.4, 1.0),
              rng.uniform(0.0, 2.0 * math.pi)) for _ in range(n_tones)]

    def raw(tau):
        return sum(w * math.sin(2.0 * math.pi * fq * tau + ph)
                   for fq, w, ph in tones)

    # Normalise to unit peak over 40 s so `amp_g` is the true envelope peak.
    norm = max(abs(raw(i / RATE_HZ)) for i in range(40 * RATE_HZ))

    def f(tau):
        return raw(tau) / norm
    return f


def add_phase(sig, rng, t_onset, amp_g, f_lo, f_hi, rise_s, decay_s, until_s=None):
    """Add one seismic phase (P or S) starting at t_onset (s)."""
    osc = oscillator(rng, f_lo, f_hi)
    i0 = max(0, int(math.ceil(t_onset * RATE_HZ)))
    for i in range(i0, len(sig)):
        t = i / RATE_HZ
        if until_s is not None and t >= until_s:
            break
        tau = t - t_onset
        env = (1.0 - math.exp(-tau / rise_s)) * math.exp(-tau / decay_s)
        sig[i] += amp_g * env * osc(tau)


def earthquake(name, seed, duration_s, lat, lon, depth_km, mag, t0_s):
    rng = random.Random(seed)
    n = int(round(duration_s * RATE_HZ))
    traces, truth = [], {}
    for idx, (sid, s_lat, s_lon) in enumerate(STATIONS):
        sig = ambient_noise(rng, n)
        r = hypo_dist_km(lat, lon, depth_km, s_lat, s_lon)
        t_p = t0_s + r / VP_KMS
        t_s = t0_s + r / VS_KMS
        a_s = pga_s_g(mag, r)
        a_p = 0.30 * a_s
        # P phase: impulsive onset, ~6 s decaying coda (about 30% of S peak).
        add_phase(sig, rng, t_p, a_p, 2.0, 8.0, 0.25, 6.0)
        # S / surface phase: stronger, lower frequency, longer duration.
        add_phase(sig, rng, t_s, a_s, 0.8, 4.0, 0.8, 4.0 + 1.2 * (mag - 6.0) * 2.0)
        traces.append(sig)
        truth[sid] = {"hypocentral_km": round(r, 3),
                      "p_arrival_s": round(t_p, 3),
                      "s_arrival_s": round(t_s, 3),
                      "model_pga_s_g": round(a_s, 4)}
    meta = {"type": "earthquake", "epicenter_lat": lat, "epicenter_lon": lon,
            "depth_km": depth_km, "magnitude": mag, "origin_time_s": t0_s,
            "vp_kms": VP_KMS, "vs_kms": VS_KMS, "stations": truth}
    return traces, meta, lat, lon, depth_km, mag


def truck(seed, duration_s, t_start_s, peak_g, stn_index):
    rng = random.Random(seed)
    n = int(round(duration_s * RATE_HZ))
    traces = [ambient_noise(rng, n) for _ in STATIONS]
    # Broadband, impulsive local transient: 1-15 Hz, fast rise, 3 s duration.
    osc = oscillator(rng, 1.0, 15.0, n_tones=12)
    dur = 3.0
    for i in range(int(t_start_s * RATE_HZ), min(n, int((t_start_s + dur) * RATE_HZ))):
        tau = i / RATE_HZ - t_start_s
        env = (1.0 - math.exp(-tau / 0.05)) * math.exp(-tau / 1.2)
        traces[stn_index][i] += peak_g * env * osc(tau)
    meta = {"type": "local_noise", "station": STATIONS[stn_index][0],
            "transient_start_s": t_start_s, "transient_duration_s": dur,
            "nominal_peak_g": peak_g}
    return traces, meta, 0.0, 0.0, 0.0, 0.0


def quiet(seed, duration_s):
    rng = random.Random(seed)
    n = int(round(duration_s * RATE_HZ))
    traces = [ambient_noise(rng, n) for _ in STATIONS]
    return traces, {"type": "quiet"}, 0.0, 0.0, 0.0, 0.0


# (file stem, scenario_id, header name, builder)
SCENARIOS = [
    ("gorkha_2015_m78", 0, "gorkha_2015_m78",
     lambda: earthquake("gorkha", 20150425, 35.0, 28.2305, 84.7314, 15.0, 7.8, 0.0)),
    ("kathmandu_local_m62", 1, "kathmandu_local_m62",
     lambda: earthquake("local", 20261215, 30.0, 27.80, 85.85, 10.0, 6.2, 3.0)),
    ("truck_false_alarm", 2, "truck_false_alarm",
     lambda: truck(20260101, 25.0, 6.0, 0.09, 2)),
    ("quiet_baseline", 3, "quiet_baseline",
     lambda: quiet(20260202, 25.0)),
]


def encode(scn_id, name, traces, lat, lon, depth, mag):
    n = len(traces[0])
    header = struct.pack(HEADER_FMT, MAGIC, VERSION, NUM_STATIONS, RATE_HZ, n,
                         scn_id, lat, lon, depth, mag,
                         name.encode("ascii").ljust(24, b"\0"))
    body = bytearray()
    # float32 round-trip so the CSV shows exactly what is in the .bin.
    frames = []
    for i in range(n):
        frame = struct.pack(FRAME_FMT, *(traces[k][i] for k in range(NUM_STATIONS)))
        body += frame
        frames.append(struct.unpack(FRAME_FMT, frame))
    return header + bytes(body), frames


def encode_csv(frames):
    lines = ["t_s," + ",".join(s[0] for s in STATIONS)]
    for i, fr in enumerate(frames):
        lines.append("%.2f,%s" % (i / RATE_HZ, ",".join("%.7f" % v for v in fr)))
    return ("\n".join(lines) + "\n").encode("ascii")


def rms(x):
    return math.sqrt(sum(v * v for v in x) / len(x))


def build_all():
    """Returns {filename: bytes} plus the truth dictionary."""
    files, truth = {}, {}
    for stem, scn_id, name, builder in SCENARIOS:
        traces, meta, lat, lon, depth, mag = builder()
        blob, frames = encode(scn_id, name, traces, lat, lon, depth, mag)
        csv = encode_csv(frames)
        n = len(frames)
        assert len(blob) == HEADER_BYTES + n * FRAME_BYTES
        stats = {}
        for k, (sid, _, _) in enumerate(STATIONS):
            col = [fr[k] for fr in frames]
            stats[sid] = {"peak_abs_g": round(max(abs(v) for v in col), 5),
                          "rms_first_2s_g": round(rms(col[:200]), 6)}
        files[stem + ".bin"] = blob
        files[stem + ".csv"] = csv
        meta.update({"file": stem + ".bin", "scenario_id": scn_id,
                     "num_frames": n, "duration_s": n / RATE_HZ,
                     "sample_rate_hz": RATE_HZ, "bytes": len(blob),
                     "sha256": hashlib.sha256(blob).hexdigest(),
                     "csv_sha256": hashlib.sha256(csv).hexdigest(),
                     "realised": stats})
        truth[stem] = meta
    truth_doc = {"generator": "data/generate_scenarios.py", "synthetic": True,
                 "scenarios": truth}
    files["scenario_truth.json"] = (json.dumps(truth_doc, indent=2, sort_keys=True) + "\n").encode("ascii")
    return files, truth_doc


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--check", action="store_true",
                    help="regenerate in memory and compare with files on disk")
    ap.add_argument("--out", default=OUT_DIR, help="output directory")
    args = ap.parse_args(argv)

    files, truth = build_all()

    if args.check:
        bad = 0
        for fname, data in sorted(files.items()):
            path = os.path.join(args.out, fname)
            try:
                with open(path, "rb") as fh:
                    same = fh.read() == data
            except OSError:
                same = False
            print("%-6s %s" % ("OK" if same else "DIFF", fname))
            bad += 0 if same else 1
        return 1 if bad else 0

    os.makedirs(args.out, exist_ok=True)
    for fname, data in sorted(files.items()):
        with open(os.path.join(args.out, fname), "wb") as fh:
            fh.write(data)
    for stem, meta in sorted(truth["scenarios"].items()):
        print("%-22s %6d frames  %8d bytes  sha256 %s" %
              (meta["file"], meta["num_frames"], meta["bytes"], meta["sha256"][:16]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
