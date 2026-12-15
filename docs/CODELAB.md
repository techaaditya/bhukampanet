# From Zero to a Self-Healing Real-Time Multi-Process System on QNX 8.0 in QEMU (No Hardware Required)

You will build, run, break and measure a small real-time system: a 100 Hz sensor feeder, a detector, a decision
process, a `/dev/` resource manager, a supervisor that resurrects anything you `kill -9`, and a hardened network
bridge. The system is **BhukampaNet**, a five-station earthquake early-warning prototype, but every technique here
transfers to any QNX multi-process design.

> BhukampaNet is an engineering prototype and not a certified life-safety system; do not rely on it for operational
> earthquake protection. The seismic data is synthetic.

## How to read the verification tags

This tutorial separates what has been run from what has not. Nothing is presented as QNX output unless it came from
QNX. The QNX runs were done on an x86_64 guest under QEMU **software emulation** (no hardware acceleration), so
timings are emulated-CPU figures.

| Tag | Meaning |
|---|---|
| **[host: verified]** | Run on the POSIX host simulation (`host-posix-sim`, Docker, gcc 14). The output shown is a real capture. |
| **[QNX: verified]** | Run on QNX 8.0 (x86_64, QEMU TCG). The output or numbers shown are real captures kept in `evidence/`. |
| **[QNX: procedure]** | The command to run on QNX 8.0 and what to look for. Not run yet; no output is shown. |

The host simulation is useful for logic (state machines, recovery, the ledger) but proves **nothing** about real-time
behaviour: Docker Desktop will not grant `SCHED_FIFO`, so the host "determinism" numbers are not isolation evidence.
Steps 2, 5 and 6 are where QNX is the whole point, so they are the ones to run on QNX first.

## Contents

0. [Prerequisites and SDP setup](#0-prerequisites-and-sdp-setup)
1. [Boot QNX 8.0 in QEMU (and the eMudhra CA pitfall)](#1-boot-qnx-80-in-qemu)
2. [Step 1: a fixed-priority IPC server](#step-1-a-fixed-priority-ipc-server)
3. [Step 2: deterministic 100 Hz with absolute-deadline pulses](#step-2-deterministic-100-hz-with-absolute-deadline-pulses)
4. [Step 3: a resource manager with `devctl()`](#step-3-a-resource-manager-with-devctl)
5. [Step 4: crash-proof state and self-healing](#step-4-crash-proof-state-and-self-healing)
6. [Step 5: measure determinism under CPU overload](#step-5-measure-determinism-under-cpu-overload)
7. [Step 6: least-privilege network bridge](#step-6-least-privilege-network-bridge)
8. [Troubleshooting appendix](#troubleshooting-appendix)

---

## 0. Prerequisites and SDP setup

* A free myQNX account and **QNX Software Development Platform 8.0** (install the `qcc` toolchain and the QNX 8.0
  Quick Start Target Image, "QSTI"). A Linux host is the smoothest; Windows works through WSL2 or the SDP's own
  shell.
* QEMU with x86_64 system emulation, `ssh`, `scp`, `make`, Python 3.10+.
* Optional, for the host simulation and the dashboard: Docker (or a native gcc 14 and make), Node 20+.

```bash
git clone <this repository> bhukampanet && cd bhukampanet
source ~/qnx800/qnxsdp-env.sh        # adjust to your install path
qcc -V                               # lists the installed compilers
echo "$QNX_HOST"; echo "$QNX_TARGET" # both must be set
```

Build for both targets (the repository cross-builds `x86_64` for QEMU and `aarch64le` for a Raspberry Pi 5):

```bash
make qnx-x86_64      # qcc -Vgcc_ntox86_64
make qnx-arm64       # qcc -Vgcc_ntoaarch64le
```

Flags are `-std=gnu11 -O2 -Wall -Wextra -Werror -D_QNX_SOURCE`, linked with `-lm -lslog2 -lsocket`. On QNX 8.0 the
POSIX threads, timers, shared memory, channels and resource-manager APIs are in `libc`, so do **not** add `-lrt` or
`-lpthread`.

**[QNX: verified compile]** With QNX SDP 8.0 (qcc 12.2.0) both targets build all 8 binaries with `-Werror`; the
record is `evidence/qnx_build_sdp8.txt`. The first real compile found two mismatches that my earlier syntax checks
could not: resource-manager handlers take `RESMGR_OCB_T` (a `void *` unless you define it before the headers), and
`bridged` needs `-lsocket` (so `LDFLAGS_QNX` is `-lm -lslog2 -lsocket`). This proves the code compiles and links
against the real headers. It does not prove it behaves correctly on a QNX kernel; no binary has been run there.

**[host: verified]** The same sources build and pass their unit tests on the host:

```text
$ make host && make test
[host] Built targets: build/host/sensord build/host/detectd build/host/quorumd build/host/seismorm build/host/supervisord build/host/bridged build/host/stormd build/host/bhukampa_ctl
=== Running build/host/test_dsp ===
test_dsp: 3120 checks, 0 failed
=== Running build/host/test_quorum_tdoa ===
183 checks, 0 failed
=== Running build/host/test_sha256_ledger ===
test_sha256_ledger: 378 checks, 0 failed
=== Running build/host/test_snapshot_ctl ===
665 checks, 0 failed
```

If you have no QNX yet, do this and read on; every step names the file to read.

---

## 1. Boot QNX 8.0 in QEMU

Download the **latest** QNX 8.0 Quick Start Target Image from the myQNX portal and unpack it.

### The eMudhra CA pitfall (QSTI up to and including `805r1`)

Older QSTI builds ship a CA bundle that lacks the **eMudhra** root certificate. Symptom: any HTTPS download from
the target (package fetches, `curl https://...`) fails with a certificate verification error even though DNS and
routing are fine, and the same URL works from your host.

The fix that costs nothing: **use a QSTI newer than `805r1`**, which includes the root. If you are stuck on an older
image, do not disable verification on the target; instead download on the host and copy the file in over the
forwarded SSH port (`scp -P 2222 ...`). BhukampaNet never needs the target to reach the internet: everything is
copied from the host in Step 0.

### Boot command

Use one vCPU while you measure priority behaviour (a second emulated CPU adds host-scheduler jitter between vCPUs)
and test `-smp 2` separately if you want to report multi-core numbers. Forward SSH and the telemetry port:

```bash
qemu-system-x86_64 -m 1G -smp 1 -nographic \
  -drive file=<qsti-image>.img,format=raw \
  -nic user,model=virtio-net-pci,hostfwd=tcp::2222-:22,hostfwd=tcp::9100-:9100
```

The drive argument and any machine options come from the readme inside your QSTI; keep them and add the `-smp` and
`-nic` lines above. Then deploy:

```bash
scripts/deploy_qemu.sh        # scp binaries + scenario files, then a smoke test
```

`deploy_qemu.sh` honours `QNX_TARGET_HOST`, `QNX_SSH_PORT` (2222), `QNX_SSH_USER` (root) and `QNX_REMOTE_DIR`
(`/tmp/bhukampa`). Its smoke test runs `bhukampa_ctl` with a bad argument and expects exit status 2.

**[QNX: verified]** This is how the evidence in this repository was produced, without the Quick Start image: build a
VM image from the SDP with `mkqnximage` (run from the SDP's own Windows shell, after `qnxsdp-env.bat`), boot it with a
current QEMU for Windows, and drive it over ssh.

```text
mkqnximage --type=qemu --arch=x86_64 --noprompt --ssh-ident=<your .pub> --graphics=no --cpu=1 --ram=1G --ip=dhcp --build
qemu-system-x86_64 -smp 1 -cpu max -accel tcg -m 1G -drive file=output/disk-qemu.vmdk,if=ide \
  -netdev user,id=n,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=tcp:127.0.0.1:9100-:9100 -device virtio-net-pci,netdev=n \
  -object rng-builtin,id=r -device virtio-rng-pci,rng=r -kernel output/ifs.bin -display none -serial tcp:127.0.0.1:5556,server=on,wait=off
```

The first attempt used `-accel whpx` and QEMU stopped with `WHPX: Unexpected VP exit code 4` on this machine, so the
runs use `-accel tcg` (slow, but correct). Then `ssh -p 2222 root@localhost uname -a` printed:

```text
QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
```

(`evidence/qnx_target_info.txt`). If `scp` fails with a host-key warning on every rebuild, the script already passes
`UserKnownHostsFile=/dev/null` for the throwaway VM.

---

## Step 1: a fixed-priority IPC server

**Idea.** QNX message passing is synchronous: a client `MsgSend()`s and blocks until the server `MsgReply()`s.
By default the server thread that receives the message runs at the **sender's** priority. That is great for a
single request but dangerous in a pipeline: a low-priority telemetry reader sending to your detector would drag the
detector's service thread down to its own priority for the duration of the call (classic priority inversion).

`_NTO_CHF_FIXED_PRIORITY` on the channel tells the kernel not to inherit: the server keeps the priority you gave it.

**Code** ([`qnx/common/ipc.c`](../qnx/common/ipc.c)):

```c
srv->chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY | _NTO_CHF_COID_DISCONNECT);
...
uint64_t word = ((uint64_t)(uint32_t)getpid() << 32) | (uint32_t)srv->chid;
atomic_store_explicit(&shm->ipc.slot[slot], word, memory_order_release);
```

The server publishes `(pid, chid)` in a shared-memory slot instead of using `name_attach()`, because
`name_attach()` cannot set the fixed-priority flag. A client does:

```c
int coid = ConnectAttach(ND_LOCAL_NODE, pid, chid, _NTO_SIDE_CHANNEL, 0);
...
TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
return MsgSend(cl->coid, msg, n, reply, cap);
```

`TimerTimeout()` guards the call so a wedged server can never wedge the sender forever.

**Prove the inversion (what you should see).** Build once as shipped, then once with the flag removed:

1. Run the stack (`scripts/run_qnx_benchmarks.sh --mode qnx` starts it) and start the CPU storm (`bhukampa_ctl fault
   storm-protected`).
2. Look at the server threads with `pidin`. With the flag, `detectd` and `quorumd` keep priorities 50 and 55 while
   being sent to by a priority-10 client.
3. Remove `_NTO_CHF_FIXED_PRIORITY`, rebuild, repeat: the receiving thread runs at the sender's priority while it
   handles that message, and `sample_to_detect` latency grows in the tail under load.

**[QNX: verified]** `pidin` on the target, with the stack running, shows the designed ladder (`f` = `SCHED_FIFO`)
(`evidence/pidin_qnx8.txt`):

```text
supervisord  62f      quorumd  55f      detectd  50f
sensord      45f      seismorm 25f      bridged  12f
```

This check caught a real bug. With a plain `ChannelCreate(0)` the first run showed `sensord` at priority 10, not 45;
with `_NTO_CHF_FIXED_PRIORITY` on its pulse channel it stays at 45. Look at `pidin` after you change a channel flag.
The tail-latency measurement is in Step 5.

**Reconnect gotcha (`EBADF`).** When a server is killed and respawned, a client's old connection id is dead and the
next `MsgSend()` fails with `EBADF` (or `ESRCH`). The client must not treat that as fatal. `is_stale_peer()` in the
same file lists the error codes that mean "re-read the published slot and `ConnectAttach()` again". The server's
new `(pid, chid)` is already in the shared-memory slot, so the retry succeeds without any restart of the client.

---

## Step 2: deterministic 100 Hz with absolute-deadline pulses

**Idea.** A `sleep(10ms)` loop drifts: every iteration adds its own execution time and any lateness to the next
wake-up. Use a kernel timer that delivers a **pulse** to your channel, programmed with an **absolute** first
deadline and a fixed period.

**Code** ([`qnx/sensord/main.c`](../qnx/sensord/main.c)):

```c
int chid = ChannelCreate(0);
int coid = ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0);
struct sigevent ev;
SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, BHUKAMPA_PULSE_TICK, 0);
timer_t tid;
timer_create(CLOCK_MONOTONIC, &ev, &tid);
...
its.it_interval.tv_nsec = (long)period_ns;                 /* 10 ms */
timer_settime(tid, TIMER_ABSTIME, &its, NULL);
```

then the loop is just `MsgReceive(chid, &pulse, ...)`. A late tick does not shift later ticks because each deadline
is `start + k*period`. `sensord` reports tick lateness when it stops.

**[host: verified]** The host build uses `clock_nanosleep(TIMER_ABSTIME)` for the same absolute-deadline behaviour.
A run accelerated 3x (for speed) stops with:

```text
[INF] sensord: stop. ticks=3933 sent=3500 failed=0 blackout_dropped=0 lateness avg=204us max=931us reconnects=1
```

An accelerated run is **not** timing evidence. The real-rate numbers are in `evidence/scenarios_host.json` (1x), and
`evidence/scenarios_qnx8.json` will hold the ones from QNX.

**[QNX: verified, with a caveat]** `sensord` logs its own tick lateness. Under QEMU software emulation it reports
seconds-scale lateness (about 14 s average in the baseline storm run, see `evidence/storm_comparison_qnx8.json`),
so the 100 Hz cadence is **not** held there; the likely cause is the emulated guest timer delivering pulses coarsely,
which I have not confirmed. Per-frame latency is measured separately and is unaffected. Verify the cadence on
accelerated or real hardware before relying on it.

---

## Step 3: a resource manager with `devctl()`

**Idea.** Expose state and control as files under `/dev/bhukampa/`, with the kernel-mediated, typed `devctl()`
interface for commands. A process that only needs to read status can `cat` a node; one that must command uses
`devctl()`.

**Code** ([`qnx/seismorm/main.c`](../qnx/seismorm/main.c)):

```c
dispatch_t *dpp = dispatch_create();
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
io_funcs.read   = io_read;
io_funcs.devctl = io_devctl;
...
iofunc_attr_init(&g_nodes[i].attr, mode, NULL, NULL);
resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &g_nodes[i].attr);
```

Five nodes: `status`, `mesh`, `ledger`, `stats` (read-only, mode 0444, each `open()` takes a consistent snapshot) and
`ctl` (mode 0660, `devctl` only). Command codes are in [`qnx/common/bhukampa_proto.h`](../qnx/common/bhukampa_proto.h)
(`DCMD_BHUKAMPA_RESET`, `_SCENARIO`, `_FAULT`, `_GET_STATS`). `io_devctl` validates the magic number, the command
range, the payload size and the write permission **before** it touches any state.

**[host: verified]** On the host the same document builders feed a file mirror and a control socket, and the CLI
behaves identically:

```text
$ bhukampa_ctl verify
LEDGER OK: 10 entries retained, next seq 10, head f2901eab9e4769c6... (host-posix-sim)
exit=0
$ bhukampa_ctl scenario nope
usage: bhukampa_ctl status|mesh|ledger|stats|get-stats|verify|reset
       bhukampa_ctl scenario <gorkha|local|truck|quiet>
       bhukampa_ctl fault <none|blackout|storm-protected|storm-besteffort|storm-off|kill-detectd|kill-quorumd>
BhukampaNet is an engineering prototype, not a certified life-safety system.
exit=2
$ bhukampa_ctl get-stats
detect-to-quorum samples=10 min=64us p50=108us p99=338us max=338us misses=0 restarts=0 runtime=host-posix-sim
```

`bhukampa_ctl status` prints a JSON document (scenario, alert tier, epicenter, facility S-wave ETAs, process ids)
that is validated against a strict RFC 8259 parser in `tests/test_snapshot_ctl.c`, including truncation safety.

**[QNX: verified]** On the target, `ls -l /dev/bhukampa` lists the five nodes (`ctl`, `ledger`, `mesh`, `stats`,
`status`) and `cat /dev/bhukampa/status` returns the live document with `"runtime":"qnx8-qemu"`, tier
`CONFIRMED_QUAKE` and 5 stations during the Gorkha scenario (`evidence/dev_bhukampa_status.json`). The first real
compile of this code path did need a fix: resource-manager handlers take `RESMGR_OCB_T`, which defaults to `void *`,
so define it before the resmgr headers.

---

## Step 4: crash-proof state and self-healing

### Shared-memory latches

All state lives in one struct mapped from `shm_open()`/`mmap()` ([`qnx/common/rt_util.c`](../qnx/common/rt_util.c)).
It outlives any single process, so a respawned worker re-reads where it left off.

```c
fd = shm_open(BHUKAMPA_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0666);   /* exactly one initialiser */
```

* `O_EXCL` makes exactly one process the initialiser even when five start at once; the others wait for the magic
  number to appear.
* Each section has one writer and a **seqlock** (`shm_write_begin()`/`shm_write_end()` in
  [`bhukampa_shm.h`](../qnx/common/bhukampa_shm.h)). Readers never block writers.
* A writer killed in the middle of an update leaves the counter odd. Readers use a **bounded** spin so they can
  never hang on a dead writer, and every daemon calls `shm_repair_seq()` on its own sections at start-up.
* `quorumd` writes the alert to the vault **before** replying to the detector, so if it dies between the two, the
  restarted process restores the latch and a repeated trigger cannot fire a second dispatch.

### Kernel-reaped self-healing

`supervisord` spawns every worker with `posix_spawn()` and then blocks in `waitid()`; the kernel wakes it the
instant a child dies. No polling.

```c
posix_spawnattr_setsigmask(&attr, &none);            /* children must see SIGTERM at shutdown */
posix_spawnattr_setschedpolicy(&attr, SCHED_OTHER);  /* never inherit supervisord's FIFO 62   */
posix_spawn(pid_out, path, NULL, &attr, argv, environ);
...
waitid(P_ALL, 0, &info, WEXITED)
```

Two real bugs are fixed by those attributes, and both were found by running it: children inherited a blocked
signal mask (so they never saw the shutdown `SIGTERM` and needed `SIGKILL`), and children inherit the parent's
scheduling policy (a worker that failed to obtain its own priority would silently run at 62). A crash-loop guard
gives up on a worker that dies 8 times in 5 s.

**[host: verified]** Kill the decision process in the middle of a confirmed quake and watch it come back with its latch:

```text
[INF] supervisord: quorumd pid 258 killed by signal 9 -> respawned pid 273: death->spawn 7.897 ms (restart #1, host-posix-sim)
[INF] supervisord: quorumd death->ready 16.338 ms
10 PROCESS_RECOVERY quorumd respawn: restored tier=3 alert_id=1 dispatched=1 n=5
11 PROCESS_RECOVERY RECOVERED quorumd (signal 9) pid=273 spawn=7.90ms ready=16.34ms restart#1
```

The automated version (`scripts/bench.py`, 10 kills alternating `quorumd` and `detectd`, mid-quake) passes all seven
checks in `evidence/fault_recovery_host.json`: every kill respawned, restarts equal kills, the tier never dropped,
exactly one alert and one dispatch, the ledger chain intact, every recovery recorded, and the epicenter still within
12 km.

**[QNX: verified]** The same harness against the QNX guest (`scripts/bench.py --mode qnx`, which refuses to run if
the target does not report `runtime: qnx8-qemu`) passes all seven checks too (`evidence/fault_recovery_qnx8.json`):
10 `kill -9`, one alert, one dispatch, ledger intact. Recovery is slower than on the host because the guest CPU is
emulated:

| Process | Death to respawn p50 / max (ms) | Death to ready p50 / max (ms) |
|---|---|---|
| `quorumd` | 59.76 / 73.80 | 221.36 / 270.29 |
| `detectd` | 78.63 / 110.52 | 238.24 / 286.49 |

### A tamper-evident ledger

Each event is chained: `hash = SHA256(prev_hash_hex || seq || ts_ns || event || summary)`. Verify it three
independent ways (C, Python `hashlib`, browser WebCrypto):

```bash
bhukampa_ctl verify                         # C implementation, exit 3 if tampered
bhukampa_ctl ledger > ledger.json
python3 host/verify_ledger.py ledger.json   # exit 0 pass, 3 tamper
```

---

## Step 5: measure determinism under CPU overload

**Idea.** Claims about real-time behaviour need a measurement taken the same way under stress and without it.
`stormd` spins threads on every CPU. `bhukampa_ctl fault storm-protected` runs it **below** the real-time ladder
(priority 10); `storm-besteffort` runs it at equal priority.

Timing uses `ClockCycles()` converted with `SYSPAGE_ENTRY(qtime)->cycles_per_sec`
([`rt_util.c`](../qnx/common/rt_util.c)); the host build uses `CLOCK_MONOTONIC`. Every result file carries the runtime
it came from.

```bash
scripts/run_qnx_benchmarks.sh --mode qnx       # needs a QNX target; saves *_qnx8.json
scripts/run_qnx_benchmarks.sh --mode host      # host simulation; saves *_host.json
```

The priority ladder is a design decision, not decoration:

| Priority | Process |
|---|---|
| 62 | `supervisord` |
| 55 | `quorumd` |
| 50 | `detectd` |
| 45 | `sensord` |
| 25 | `seismorm` |
| 12 | `bridged` |
| 10 | `stormd` |

**What the host run shows, honestly.** `evidence/storm_comparison_host.json` carries this warning from the harness:
`SCHED_FIFO was NOT granted to the workers in 'realtime_with_storm'`. Docker Desktop refuses real-time scheduling even
with `--privileged`, so the "protected" condition was not protected and the file shows **no isolation**. That is the
correct reading of that file; do not quote it as a real-time result.

**[QNX: verified]** On QNX 8.0 the same experiment shows the isolation (`evidence/storm_comparison_qnx8.json`;
`SCHED_FIFO` granted, 2 storm threads, 1 emulated CPU, 3500 samples per condition). Sample-to-detect latency in us:

| Condition | p50 | p99 | max |
|---|---|---|---|
| Baseline, no storm | 191 | 652 | 6427 |
| Real-time priorities with storm | 194 | 782 | 19346 |
| Best-effort with storm | 195 | 14674 | 117967 |

The median barely moves; the tail is where the priorities matter (782 us against 14674 us at p99). This is an
emulated CPU, so read it as a relative result, not a hardware figure.

---

## Step 6: least-privilege network bridge

`bridged` is the only network-facing process. It maps the vault **read-only**, streams newline-delimited JSON on TCP
9100, and accepts a strictly parsed command set. On QNX it also drops abilities right after start-up
([`qnx/bridged/main.c`](../qnx/bridged/main.c)):

```c
int rc = procmgr_ability(0,
    PROCMGR_ADN_ROOT    | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PRIORITY,
    PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PRIORITY,
    ... SPAWN ... SIGNAL ...
    PROCMGR_AID_EOL);
```

If this fails, `bridged` refuses to run unhardened. A compromised bridge therefore cannot change scheduling, spawn a
process or signal another. So how can the dashboard's "Kill quorumd" button work? Through an indirection the bridge
does not need privilege for: the command goes `bridged -> devctl -> seismorm -> a request word in the vault plus
SIGUSR1 -> supervisord`, and only `supervisord` (which holds the abilities) acts, on a whitelist of exactly two
targets.

**[host: verified]** The command parser (`bk_parse_command`) is a flat-object parser capped at 256 bytes: no nesting,
no escapes, no duplicate keys. 26 hostile inputs (including `{"cmd":"kill","target":"../../bin/sh"}`) are rejected in
`tests/test_snapshot_ctl.c`. Commands are rate limited to five per second per client.

**[QNX: procedure]** On the target, confirm the hardening took effect: from a shell running as `bridged`'s user, an
attempt to change priority, spawn or signal must fail with `EPERM`. The `PROCMGR_AID_*` names compile against the
SDP 8.0 headers. On the target `bridged` logs `hardened: PRIORITY, SPAWN and SIGNAL abilities denied and locked`
(**[QNX: verified]**); attempting a forbidden action from inside `bridged` as above has not been tried.

Finally, the host side:

```bash
pip install -r host/requirements.txt
python3 host/bridge_server.py                 # live: bridged on 127.0.0.1:9100
python3 host/bridge_server.py --replay evidence/gorkha_host_capture.jsonl.gz   # no target needed
cd dashboard && npm install && npm run dev    # http://localhost:5173
```

---

## Troubleshooting appendix

| # | Symptom | Cause | Fix |
|---|---|---|---|
| 1 | HTTPS from the QNX target fails with a certificate error | QSTI `<= 805r1` lacks the eMudhra root CA | Use a newer QSTI, or download on the host and `scp` the file in. Do not disable verification. |
| 2 | `SCHED_FIFO 55 not granted` in the logs | The process lacks the privilege, or you are on the host or in Docker | Run as root on QNX. On the host or Docker it is expected; the run is then stamped `host-posix-sim` and is not real-time evidence. |
| 3 | `MsgSend` returns `-1` with `EBADF` or `ESRCH` after a worker restart | The cached connection id belongs to the dead process | Re-read the `(pid, chid)` slot and `ConnectAttach()` again (`is_stale_peer()` in `ipc.c`). |
| 4 | Readers hang after a `kill -9` during a write | A seqlock left odd by the dead writer | Bounded reads plus `shm_repair_seq()` at start-up (already in the code); do not write a naive `while (seq & 1)` loop. |
| 5 | Workers ignore `SIGTERM` and are killed with `SIGKILL` at shutdown | `posix_spawn()` children inherited a blocked signal mask | Spawn with `POSIX_SPAWN_SETSIGMASK` and an empty mask. |
| 6 | Two daemons both "create" the shared memory and one reports a bogus respawn | Create race | `O_CREAT | O_EXCL` to elect one initialiser; the others wait for the magic number. |
| 7 | `-Werror=comment` stops the build on a harmless comment | A `/*` inside a comment (e.g. a path glob) | Reword the comment. |
| 8 | A real Gorkha-like event is rejected as noise | A flat 6 s "lone trigger" timeout is shorter than the 7-9 s travel gap between the first two stations | The timeout is `max(6 s, causal-cone window to the nearest other station)`. |
| 9 | A 3-station epicenter lands about 78 km away | Three nearly collinear stations make a mirror-image solution as good as the real one | A weak prior toward the first-triggered station for n <= 3; plain least squares for n >= 4. |

## What you built

A seven-process real-time system with fixed-priority IPC, absolute-deadline timing, a `/dev` interface, kill-proof
state, kernel-driven recovery, a measured overload experiment, and a bridge that cannot escalate. The next step
is to repeat Step 5 on accelerated or real hardware (including the Raspberry Pi 5 build, which is compile-only here)
and compare it with the emulated numbers above.
