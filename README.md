# BhukampaNet

> *Seconds before the S-wave hits — deterministic multi-node earthquake early warning on QNX 8.0.*

[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)
[![Target: QNX SDP 8.0](https://img.shields.io/badge/Target-QNX%20SDP%208.0-0EA5E9.svg)](#)

**BhukampaNet** is a deterministic 5-station seismic early-warning mesh, causal $v_p$-cone consensus engine, 2D TDOA epicenter solver, and Kathmandu Valley S-wave countdown network built natively in C11 for **QNX SDP 8.0** (`x86_64` QEMU & `aarch64le` Raspberry Pi 5 cross-build).

> **Research Prototype Disclaimer:** BhukampaNet is an engineering prototype built for the QNX Global Hackathon 2026 and is not a certified life-safety system; do not rely on it for operational earthquake protection.

## Architecture (Overview)

- **Real-Time QNX 8.0 Core (`qnx/`):** 7 isolated C11 processes (`supervisord`, `quorumd`, `detectd`, `sensord`, `seismorm`, `bridged`, `stormd`) using `SCHED_FIFO`, `_NTO_CHF_FIXED_PRIORITY`, `TIMER_ABSTIME` 100 Hz pulses, `/dev/bhukampa/*` Resource Manager + `devctl()`, `shm_open`/`mmap` state latches, `ClockCycles()`, `posix_spawn` + `waitid`, `procmgr_ability()`, and `slog2c`.
- **Host Telemetry Bridge (`host/`):** Python FastAPI WebSocket bridge, offline store-and-forward queue, SHA-256 ledger verifier, and HTML forensic report exporter.
- **Observatory Command Deck (`dashboard/`):** Vite + React + TypeScript + Leaflet P/S wavefront map + 5 synchronized 100 Hz Canvas seismographs.

## Quick Build

```bash
# Host POSIX build & unit tests
make host && make test

# QNX SDP 8.0 cross-compile (x86_64 QEMU & aarch64le RPi 5)
source ~/qnx800/qnxsdp-env.sh
make qnx-x86_64
make qnx-arm64
```

*Full verified benchmark evidence, architecture details, and the QNX 8.0 Codelab will be populated across Phases 01–08.*
