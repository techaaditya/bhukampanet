#!/usr/bin/env python3
"""Convert strong-motion ASCII/CSV records into a BhukampaNet scenario .bin.

Accepts the usual shapes of CESMD / PEER / KATNP downloads:

  single       one acceleration value per line
  time-accel   "time, accel" per line (sample rate derived from the time column)
  flat         several acceleration values per line (CESMD "V1/V2" ASCII style)

Non-numeric header lines are skipped. Each of the five station slots is given
with --station ID=FILE. Records are demeaned, converted to g, linearly resampled
to 100 Hz and padded/trimmed to a common length. Stations without a record are
filled with deterministic ambient noise (--fill-noise) or left at zero.

Example:
    python3 data/import_cesmd_csv.py --out data/scenarios/real_event.bin \\
        --name real_event --units cm/s2 --src-rate 200 --fill-noise \\
        --station NP-KTM=KATNP_Z.csv --station NP-NWK=NWK_Z.csv

The output is the exact format read by sensord: 64-byte header + float32
frames of 5 stations (see qnx/common/bhukampa_proto.h). Real recordings carry
no ground-truth epicentre, so the header epicentre/magnitude fields are 0
unless you pass --epicenter and --magnitude.
"""
import argparse
import os
import random
import re
import statistics
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from generate_scenarios import (  # noqa: E402
    FRAME_FMT, HEADER_FMT, MAGIC, NUM_STATIONS, RATE_HZ, STATIONS, VERSION,
    ambient_noise)

G_TO = {"g": 1.0, "mg": 1e-3, "cm/s2": 1.0 / 980.665, "gal": 1.0 / 980.665,
        "m/s2": 1.0 / 9.80665}
NUM = re.compile(r"[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?")


def parse_record(path, layout, src_rate):
    """Return (samples_in_source_units, sample_rate_hz)."""
    rows = []
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            toks = [t for t in re.split(r"[,\s;]+", line.strip()) if t]
            if not toks or not all(NUM.fullmatch(t) for t in toks):
                continue  # header / comment / blank line
            rows.append([float(t) for t in toks])
    if not rows:
        raise ValueError("%s: no numeric data found" % path)

    if layout == "auto":
        widths = {len(r) for r in rows[:-1]} or {len(rows[0])}
        w = max(widths)
        layout = "single" if w == 1 else "time-accel" if w == 2 else "flat"

    if layout == "single":
        data = [r[0] for r in rows]
        rate = src_rate
    elif layout == "time-accel":
        t = [r[0] for r in rows if len(r) >= 2]
        data = [r[1] for r in rows if len(r) >= 2]
        if len(t) < 2:
            raise ValueError("%s: too few time-accel rows" % path)
        dts = [b - a for a, b in zip(t, t[1:]) if b > a]
        rate = src_rate or 1.0 / statistics.median(dts)
    else:  # flat
        data = [v for r in rows for v in r]
        rate = src_rate
    if not rate:
        raise ValueError("%s: sample rate unknown, pass --src-rate" % path)
    return data, float(rate)


def resample(x, src_rate, dst_rate=RATE_HZ):
    if abs(src_rate - dst_rate) < 1e-9:
        return list(x)
    n_out = int((len(x) - 1) / src_rate * dst_rate) + 1
    out = []
    for i in range(n_out):
        pos = i * src_rate / dst_rate
        k = int(pos)
        frac = pos - k
        nxt = x[k + 1] if k + 1 < len(x) else x[k]
        out.append(x[k] * (1.0 - frac) + nxt * frac)
    return out


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--out", required=True, help="output .bin path")
    ap.add_argument("--name", required=True, help="scenario name (<= 23 chars)")
    ap.add_argument("--station", action="append", default=[], metavar="ID=FILE",
                    help="station id (NP-GRK, NP-NWK, NP-KTM, NP-DHK, NP-HTD) and file")
    ap.add_argument("--units", choices=sorted(G_TO), default="g")
    ap.add_argument("--layout", choices=("auto", "single", "time-accel", "flat"),
                    default="auto")
    ap.add_argument("--src-rate", type=float, default=0.0,
                    help="source sample rate in Hz (derived for time-accel)")
    ap.add_argument("--no-demean", action="store_true")
    ap.add_argument("--fill-noise", action="store_true",
                    help="fill missing stations/padding with ambient noise")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--scenario-id", type=int, default=0)
    ap.add_argument("--epicenter", nargs=2, type=float, metavar=("LAT", "LON"),
                    default=(0.0, 0.0))
    ap.add_argument("--magnitude", type=float, default=0.0)
    ap.add_argument("--depth-km", type=float, default=0.0)
    args = ap.parse_args(argv)

    if len(args.name) > 23:
        ap.error("--name must be at most 23 characters")
    ids = [s[0] for s in STATIONS]
    series = {}
    for spec in args.station:
        sid, _, path = spec.partition("=")
        if sid not in ids or not path:
            ap.error("bad --station %r (ids: %s)" % (spec, ", ".join(ids)))
        try:
            data, rate = parse_record(path, args.layout, args.src_rate)
        except (OSError, ValueError) as exc:
            ap.error(str(exc))
        scale = G_TO[args.units]
        data = [v * scale for v in data]
        if not args.no_demean:
            mean = sum(data) / len(data)
            data = [v - mean for v in data]
        series[sid] = resample(data, rate)
    if not series:
        ap.error("at least one --station is required")

    n = max(len(v) for v in series.values())
    rng = random.Random(args.seed)
    cols = []
    for sid in ids:
        x = series.get(sid)
        if x is None:
            if not args.fill_noise:
                x = [0.0] * n
            else:
                x = ambient_noise(rng, n)
        elif len(x) < n:
            pad = ambient_noise(rng, n - len(x)) if args.fill_noise else [0.0] * (n - len(x))
            x = x + pad
        cols.append(x)

    header = struct.pack(HEADER_FMT, MAGIC, VERSION, NUM_STATIONS, RATE_HZ, n,
                         args.scenario_id, args.epicenter[0], args.epicenter[1],
                         args.depth_km, args.magnitude,
                         args.name.encode("ascii").ljust(24, b"\0"))
    body = b"".join(struct.pack(FRAME_FMT, *(cols[k][i] for k in range(NUM_STATIONS)))
                    for i in range(n))
    with open(args.out, "wb") as fh:
        fh.write(header + body)
    print("wrote %s: %d frames (%.2f s), %d bytes, %d/%d stations from records"
          % (args.out, n, n / RATE_HZ, len(header) + len(body), len(series), NUM_STATIONS))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
