# BhukampaNet

> *Seconds before the S-wave hits: deterministic multi-node earthquake early warning on QNX 8.0.*

[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)
[![Target: QNX SDP 8.0](https://img.shields.io/badge/Target-QNX%20SDP%208.0-0EA5E9.svg)](#evidence-of-qnx-80-use)

BhukampaNet is a five-station seismic early-warning mesh for Nepal written in C11 as seven isolated QNX processes.
A causal P-wave-cone consensus engine decides whether triggers are one earthquake or unrelated noise, a 2-D TDOA
solver locates the epicenter, and a Kathmandu Valley countdown shows how many seconds each hospital and the airport
have before the S-wave arrives. A supervisor resurrects any process you `kill -9` mid-quake without losing the alert,
and every decision is written to a SHA-256 hash-chained ledger you can verify independently.

> **Prototype disclaimer.** BhukampaNet is an engineering prototype built for the QNX Global Hackathon 2026 and is
> not a certified life-safety system; do not rely on it for operational earthquake protection. All seismic data in
> this repository is synthetic.

## Where this stands (read this first)

| | Status |
|---|---|
| C11 sources for all seven processes, CLI, host bridge, dashboard | Written, built with `-Wall -Wextra -Werror`, unit and end-to-end tested |
| Tests | 4,346 C checks plus 19 Python and 14 TypeScript tests, all passing on the host simulation |
| Cross-compiled with `qcc` against the real QNX SDP 8.0 | **Yes, compile and link only.** All 8 binaries build for x86_64 and aarch64le with qcc 12.2.0 and `-Wall -Wextra -Werror` ([`evidence/qnx_build_sdp8.txt`](evidence/qnx_build_sdp8.txt)). The first compile found two real mismatches, now fixed |
| Run on QNX 8.0 (QEMU) | **Not yet.** Compiling is not running. Every number in this README is stamped `host-posix-sim` |
| Real-time isolation under CPU overload measured | **No.** See [Results](#verified-results-host-simulation-only) |

`evidence/*_qnx8.json` (runtime stamp `qnx8-qemu`) will appear when the QNX run is done; the benchmark harness
refuses to save a result under a runtime name the target did not report itself, so a simulation cannot be relabelled
as QNX.

## Architecture

```mermaid
flowchart LR
  subgraph QNX["QNX 8.0 target (QEMU x86_64 or aarch64le)"]
    SUP["supervisord<br/>prio 62<br/>posix_spawn + waitid"]
    SEN["sensord<br/>prio 45<br/>10 ms timer pulse"]
    DET["detectd<br/>prio 50<br/>DSP + STA/LTA"]
    QUO["quorumd<br/>prio 55<br/>cone consensus + TDOA"]
    RM["seismorm<br/>prio 25<br/>/dev/bhukampa/*"]
    BRG["bridged<br/>prio 12<br/>procmgr_ability locked"]
    STM["stormd<br/>prio 10<br/>CPU load"]
    SHM[("shared-memory vault<br/>seqlock state latches<br/>SHA-256 ledger")]
    SEN -- "MsgSend frame" --> DET
    DET -- "MsgSend trigger" --> QUO
    QUO --> SHM
    RM --- SHM
    BRG -. "read-only map" .-> SHM
    SUP -. "respawn" .-> SEN & DET & QUO & RM & BRG
  end
  BRG -- "JSONL over TCP 9100" --> HOST["host/bridge_server.py<br/>FastAPI + WebSocket"]
  HOST --> UI["dashboard/<br/>React + Leaflet + Canvas"]
  HOST --> REP["HTML incident report<br/>+ verify_ledger.py"]
```

| Process | Source | Role |
|---|---|---|
| `supervisord` | [`qnx/supervisord/main.c`](qnx/supervisord/main.c) | Spawns, reaps and respawns workers; executes operator requests |
| `sensord` | [`qnx/sensord/main.c`](qnx/sensord/main.c) | 100 Hz feeder driven by absolute-deadline timer pulses |
| `detectd` | [`qnx/detectd/main.c`](qnx/detectd/main.c) | Band-pass, STA/LTA trigger, Pd/tau_c estimator |
| `quorumd` | [`qnx/quorumd/main.c`](qnx/quorumd/main.c) | Causal consensus, TDOA, alert latch, ledger |
| `seismorm` | [`qnx/seismorm/main.c`](qnx/seismorm/main.c) | `/dev/bhukampa/*` resource manager |
| `bridged` | [`qnx/bridged/main.c`](qnx/bridged/main.c) | Read-only telemetry streamer, least-privilege |
| `stormd` | [`qnx/stormd/main.c`](qnx/stormd/main.c) | CPU contention generator for the determinism experiment |

How the decision works ([`qnx/common/quorum.c`](qnx/common/quorum.c)): two stations are consistent with one source only if
`|t_i - t_j| <= distance / 5.2 km/s + 1.5 s`. One station is a local watch; two is a latched regional alert dispatched
exactly once; three or more is a confirmed quake. A lone trigger is rejected as noise after
`max(6 s, causal window to the nearest other station)`. The epicenter comes from a 40x40 coarse and 20x20 fine grid
search (Vp 6.0 km/s, depth 15 km). Magnitude uses illustrative, **uncalibrated** coefficients and is shown with an
asterisk everywhere; do not read it as an accurate magnitude.

## Verified results (host simulation only)

Source files: [`evidence/scenarios_host.json`](evidence/scenarios_host.json),
[`evidence/fault_recovery_host.json`](evidence/fault_recovery_host.json),
[`evidence/storm_comparison_host.json`](evidence/storm_comparison_host.json). Runtime stamp: `host-posix-sim`,
speed 1x. Real-time priorities were **not** granted on this host. These show the logic works; they are not QNX
timing evidence.

### Detection scenarios (all four pass their checks)

| Scenario | Outcome | Epicenter error vs synthetic truth | TUTH S-wave lead at regional alert | Trigger-to-quorum p50 / p99 / max (us) |
|---|---|---|---|---|
| Gorkha 2015 M7.8 | Confirmed quake, 1 alert, 1 dispatch | 1.00 km | 13.9 s | 172 / 286 / 286 |
| Kathmandu M6.2 | Confirmed quake | 6.18 km | 3.1 s | 150 / 336 / 336 |
| Truck false alarm | Noise rejected, stays NOMINAL | n/a | n/a | n/a |
| Quiet baseline | No triggers | n/a | n/a | n/a |

The Gorkha lead time (13.9 s) is the margin at the regional alert from the first two stations; the full five-station
fix is what gives the 1.00 km error.

### Self-healing: 10 `kill -9` during a confirmed quake (5 `quorumd`, 5 `detectd`)

All seven checks passed: every kill respawned, restarts equal kills, the alert tier never dropped, exactly one alert
and one dispatch, ledger chain intact, every recovery recorded in the ledger, epicenter still within 12 km.

| Process | Death to respawn p50 / max (ms) | Death to ready p50 / max (ms) |
|---|---|---|
| `quorumd` | 6.75 / 8.87 | 16.24 / 17.70 |
| `detectd` | 6.02 / 7.67 | 13.16 / 19.55 |

### CPU storm: not valid isolation evidence

12 storm threads, sample-to-detect latency (us). The harness's own warning in the file reads: *`SCHED_FIFO` was NOT
granted ... so the comparison does not demonstrate real-time isolation.* The three rows differ by noise, not by
protection.

| Condition | p50 | p99 | max |
|---|---|---|---|
| Baseline, no storm | 142 | 491 | 1342 |
| "Real-time" with storm (priorities not granted) | 135 | 340 | 6871 |
| Best-effort with storm | 125 | 701 | 1434 |

This experiment is the main reason to run on QNX.

## Evidence of QNX 8.0 use

BhukampaNet is designed around QNX-native mechanisms, listed with file and line in
[`docs/QNX_EVIDENCE.md`](docs/QNX_EVIDENCE.md): `_NTO_CHF_FIXED_PRIORITY` channels, synchronous
`MsgSend`/`MsgReceive`/`MsgReply`, `SIGEV_PULSE_INIT` with `TIMER_ABSTIME` pulses, `resmgr_attach` with `iofunc_*`
and `devctl`, `shm_open` + `mmap` seqlock latches, a `SCHED_FIFO` + `mlockall` priority ladder, `ClockCycles()` with
`SYSPAGE_ENTRY(qtime)`, `posix_spawn` + `waitid` death reaping, `procmgr_ability()` capability dropping and `slog2c`
logging. That document also states plainly that all of it now compiles and links against the real SDP 8.0 but none of it has
been run on QNX yet, and gives the command that proves each one on the target.

## Build and run

**Toolchain:** QNX SDP 8.0, `qcc`. **Targets:** QEMU `x86_64` (`-Vgcc_ntox86_64`) and `aarch64le`
(`-Vgcc_ntoaarch64le`, Raspberry Pi 5). Flags: `-std=gnu11 -O2 -Wall -Wextra -Werror -D_QNX_SOURCE`, linked with
`-lm -lslog2 -lsocket`.

```bash
# QNX (needs the SDP)
source ~/qnx800/qnxsdp-env.sh
make qnx-x86_64 && make qnx-arm64
scripts/deploy_qemu.sh                          # scp to a running QEMU target (ssh on host port 2222)
scripts/run_qnx_benchmarks.sh --mode qnx        # writes evidence/*_qnx8.json

# Host simulation (no QNX required)
make host && make test                          # C unit tests
make test-py                                    # needs: pip install -r host/requirements.txt -r host/requirements-dev.txt
scripts/run_qnx_benchmarks.sh --mode host       # writes evidence/*_host.json (speed 1x takes a few minutes)

# Live demo on the host simulation
build/host/supervisord -N -b build/host -- -d data/scenarios -s 0 -l &   # host-simulation stack
python3 host/bridge_server.py &
cd dashboard && npm install && npm run dev      # http://localhost:5173

# No target at all: replay a recorded host-simulation capture (read-only, labelled as a replay)
python3 host/bridge_server.py --replay evidence/gorkha_host_capture.jsonl.gz

# Independent ledger check and report
build/host/bhukampa_ctl ledger > ledger.json && python3 host/verify_ledger.py ledger.json
python3 scripts/check_docs.py                   # every cited file, line and metric must exist
```

## Dashboard

`dashboard/` is a single-viewport observatory: a Leaflet map with an offline coordinate grid, live P (6.0 km/s) and
S (3.45 km/s) wavefronts drawn at their true surface radius for a 15 km source depth, facility S-wave countdowns,
five 100 Hz canvas seismographs, a latency histogram with a pinnable reference, the supervisor restart count, and
a ledger drawer that verifies the SHA-256 chain on the bridge host (Python) and in the browser (WebCrypto).
Controls: four scenarios, CPU storm, kill `quorumd`, offline-sync simulation, reset, export report. Every value on
screen is a field of the telemetry stream; the runtime badge reads `POSIX SIM` or `QNX 8.0 QEMU LIVE`, or says
`RECORDED ... REPLAY` and disables the controls when viewing a capture. No third-party map tiles are loaded unless you
set `VITE_TILE_URL`.

## Documents

* [`docs/CODELAB.md`](docs/CODELAB.md): zero to a self-healing real-time system on QNX 8.0 in QEMU, with a verification tag on every step
* [`docs/QNX_EVIDENCE.md`](docs/QNX_EVIDENCE.md): QNX mechanism to source line map, and what is and is not proven
* [`evidence/`](evidence/): benchmark result files and the replay capture

## Repository layout

```text
qnx/        seven daemons, bhukampa_ctl, shared library code (qnx/common)
host/       bridge_server.py, verify_ledger.py, report_generator.py
dashboard/  Vite + React + TypeScript observatory
data/       deterministic scenario generator and the four synthetic scenarios
tests/      C unit tests and the Python bridge tests
scripts/    benchmark harness, QEMU deploy, documentation checker
evidence/   measured results, each stamped with the runtime that produced it
```

## License

MIT, see [LICENSE](LICENSE).
