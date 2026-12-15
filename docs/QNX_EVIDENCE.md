# QNX 8.0 Evidence Map

Every QNX-native mechanism BhukampaNet relies on, with the exact source location. The line numbers
are resolved by script and re-checked by `python3 scripts/check_docs.py` (run it before trusting a row).

## Honest status

| Question | Answer |
|---|---|
| Implemented in the source at the cited line? | **Yes**, every row below. |
| Compiled with `qcc` against the real QNX SDP 8.0 headers? | **Yes, compile and link only.** All 8 binaries build for x86_64 (`gcc_ntox86_64`) and for aarch64le (`gcc_ntoaarch64le`) with qcc 12.2.0 and `-Wall -Wextra -Werror`. The record is `evidence/qnx_build_sdp8.txt`. The first compile found two real mismatches (resmgr handler OCB type in `seismorm`, missing `-lsocket` for `bridged`), fixed in commit `68fb5a7`. |
| Run on QNX 8.0 (QEMU)? | **Yes, x86_64 under QEMU software emulation** (no hardware acceleration on the test machine). Results are in `evidence/scenarios_qnx8.json`, `evidence/fault_recovery_qnx8.json` and `evidence/storm_comparison_qnx8.json`, plus `evidence/pidin_qnx8.txt`, `evidence/dev_bhukampa_status.json` and `evidence/gorkha_qnx8_capture.jsonl.gz`, all stamped `qnx8-qemu` by the target. aarch64le (Raspberry Pi 5) is compile-only. |
| Real-time isolation measured? | **Yes, inside the QNX guest.** `SCHED_FIFO` was granted; sample-to-detect p99 under storm is 782 us real-time vs 14674 us best-effort (`evidence/storm_comparison_qnx8.json`). The host-simulation storm run (`evidence/storm_comparison_host.json`) still shows no isolation because Docker cannot grant `SCHED_FIFO`. The QNX numbers come from an emulated CPU, not bare metal. |

The last column says what to run on the QNX target to prove each row. The run above exercised the stack as a whole
(`pidin` priorities, `/dev/bhukampa/status`, `bridged` ability lock, quorum, self-healing); individual rows below
are still a procedure you can repeat, not a separate per-row measurement.

## Mechanism map

| # | QNX 8.0 mechanism | Source (file:line) | Symbol | What it does here | QNX proof procedure |
|---|---|---|---|---|---|
| 1 | Fixed-priority IPC channel | [`qnx/common/ipc.c:49`](../qnx/common/ipc.c#L49) | `ChannelCreate(_NTO_CHF_FIXED_PRIORITY` | Every server channel (detectd, quorumd) is created fixed-priority so a low-priority client cannot lend its priority to the server (no inversion). | `pidin -p detectd` shows the server thread at its own priority while a prio-10 `stormd` client sends |
| 2 | Synchronous MsgSend | [`qnx/common/ipc.c:139`](../qnx/common/ipc.c#L139) | `return MsgSend(cl->coid` | Client side of every frame/trigger message; blocks until the server replies. | `pidin` state column: REPLY-blocked clients |
| 3 | MsgReceive | [`qnx/common/ipc.c:67`](../qnx/common/ipc.c#L67) | `MsgReceive(srv->chid` | Server receive loop. | `pidin` state RECEIVE-blocked servers |
| 4 | MsgReply | [`qnx/common/ipc.c:82`](../qnx/common/ipc.c#L82) | `MsgReply(token, status` | Replies (and carries the quorumd persist-before-reply ordering). | `slog2info` + ledger timestamps |
| 5 | ConnectAttach (side channel) | [`qnx/common/ipc.c:113`](../qnx/common/ipc.c#L113) | `ConnectAttach(ND_LOCAL_NODE, pid, chid` | Clients attach to the (pid, chid) a server published in the shared-memory vault; EBADF/ESRCH after a restart triggers a re-read of the slot. | kill -9 quorumd, observe sensord/detectd reconnect with no manual step |
| 6 | EBADF restart pattern | [`qnx/common/ipc.c:35`](../qnx/common/ipc.c#L35) | `err == EBADF \|\| err == ESRCH` | Classifies the errors a stale connection returns after the server was respawned. | `bhukampa_ctl fault kill-quorumd`; `slog2info | grep reconnect` |
| 7 | Kernel pulse timer | [`qnx/sensord/main.c:281`](../qnx/sensord/main.c#L281) | `SIGEV_PULSE_INIT(&ev, coid` | 10 ms tick delivered as a pulse to a private channel. | `slog2info` sensord stop line: ticks, lateness |
| 8 | Absolute-deadline timer | [`qnx/sensord/main.c:295`](../qnx/sensord/main.c#L295) | `timer_settime(tid, TIMER_ABSTIME` | Absolute deadlines: no cumulative drift, a late tick does not push later ticks. | sensord lateness avg/max in the stop line |
| 9 | Pulse receive | [`qnx/sensord/main.c:303`](../qnx/sensord/main.c#L303) | `MsgReceive(chid, &pulse` | sensord blocks on the pulse channel. | `pidin` shows sensord RECEIVE-blocked |
| 10 | Resource manager (dispatch) | [`qnx/seismorm/main.c:5`](../qnx/seismorm/main.c#L5) | `dispatch_create()` | seismorm owns the /dev/bhukampa/* namespace. | `ls /dev/bhukampa` |
| 11 | iofunc init | [`qnx/seismorm/main.c:242`](../qnx/seismorm/main.c#L242) | `iofunc_func_init(_RESMGR_CONNECT_NFUNCS` | Default connect/io handlers, then overridden for open and devctl. | `cat /dev/bhukampa/status` |
| 12 | resmgr_attach | [`qnx/seismorm/main.c:260`](../qnx/seismorm/main.c#L260) | `resmgr_attach(dpp, &rattr, path` | Registers status, mesh, ledger, stats, ctl. | `ls -l /dev/bhukampa` |
| 13 | devctl handler | [`qnx/seismorm/main.c:172`](../qnx/seismorm/main.c#L172) | `static int io_devctl(resmgr_context_t` | Validates magic, range, size and write access before touching state. | `bhukampa_ctl scenario gorkha`; a bad code returns exit 2 |
| 14 | devctl client | [`qnx/common/bk_snapshot.c:491`](../qnx/common/bk_snapshot.c#L491) | `devctl(fd, DCMD_BHUKAMPA_FAULT` | How bridged and bhukampa_ctl reach seismorm without sharing memory writes. | `bhukampa_ctl fault storm-on` |
| 15 | devctl command codes | [`qnx/common/bhukampa_proto.h:282`](../qnx/common/bhukampa_proto.h#L282) | `#define DCMD_BHUKAMPA_RESET` | RESET, SCENARIO, FAULT, GET_STATS. | `bhukampa_ctl get-stats` |
| 16 | shm_open (create, single initialiser) | [`qnx/common/rt_util.c:128`](../qnx/common/rt_util.c#L128) | `shm_open(BHUKAMPA_SHM_NAME, O_RDWR \| O_CREAT \| O_EXCL` | O_EXCL elects exactly one initialiser when several daemons start together. | `ls /dev/shmem/bhukampa_shm` |
| 17 | mmap of the vault | [`qnx/common/rt_util.c:172`](../qnx/common/rt_util.c#L172) | `mmap(NULL, sizeof(bhukampa_shm_t), PROT_READ \| PROT_WRITE` | One mapped struct holds every state latch; it outlives any single process. | kill -9 any daemon: tier and alert id survive (fault_recovery evidence) |
| 18 | Read-only vault mapping | [`qnx/common/rt_util.c:212`](../qnx/common/rt_util.c#L212) | `shm_open(BHUKAMPA_SHM_NAME, O_RDONLY` | bridged (network facing) maps the vault read-only. | bridged cannot write the vault: write faults, not corruption |
| 19 | Seqlock writer | [`qnx/common/bhukampa_shm.h:51`](../qnx/common/bhukampa_shm.h#L51) | `static inline void shm_write_begin` | Single-writer-per-section seqlock; readers never block the writer. | `test_snapshot_ctl` seqlock cases |
| 20 | Seqlock bounded reader | [`qnx/common/bhukampa_shm.h:73`](../qnx/common/bhukampa_shm.h#L73) | `static inline uint64_t shm_read_begin` | Bounded spin so a reader cannot hang on a writer killed mid-update. | kill -9 during a burst; readers keep returning |
| 21 | SCHED_FIFO | [`qnx/common/rt_util.c:60`](../qnx/common/rt_util.c#L60) | `sched_setscheduler(0, SCHED_FIFO` | Every daemon sets its rung of the priority ladder. | `pidin` (priority and scheduling-policy columns) lists each process |
| 22 | Priority ladder | [`qnx/common/bhukampa_proto.h:39`](../qnx/common/bhukampa_proto.h#L39) | `#define BHUKAMPA_PRIO_SUPERVISORD` | supervisord 62, quorumd 55, detectd 50, sensord 45, seismorm 25, bridged 12, stormd 10. | `pidin` priority column |
| 23 | mlockall | [`qnx/common/rt_util.c:65`](../qnx/common/rt_util.c#L65) | `mlockall(MCL_CURRENT \| MCL_FUTURE)` | No page faults in the real-time path. | slog2 shows no 'mlockall failed' warning |
| 24 | ClockCycles | [`qnx/common/rt_util.c:48`](../qnx/common/rt_util.c#L48) | `ClockCycles() * 1000000000ULL` | All latency numbers come from the cycle counter. | evidence/*_qnx8.json `runtime: qnx8-qemu` |
| 25 | SYSPAGE_ENTRY(qtime) | [`qnx/common/rt_util.c:46`](../qnx/common/rt_util.c#L46) | `SYSPAGE_ENTRY(qtime)->cycles_per_sec` | Cycle-to-nanosecond conversion. | same |
| 26 | posix_spawn | [`qnx/supervisord/main.c:116`](../qnx/supervisord/main.c#L116) | `posix_spawn(pid_out, path` | Spawns workers with a cleared signal mask and SCHED_OTHER so children never inherit FIFO 62. | `pidin` after a respawn: respawned workers show their own priority, not 62 |
| 27 | waitid kernel death reaping | [`qnx/supervisord/main.c:504`](../qnx/supervisord/main.c#L504) | `waitid(P_ALL, 0, &info, WEXITED)` | Blocks until the kernel reports any child death; no polling. | fault_recovery_qnx8.json death_to_spawn_ms |
| 28 | Operator request channel | [`qnx/supervisord/main.c:355`](../qnx/supervisord/main.c#L355) | `sigwait(set, &sig)` | kill/storm requests arrive as SIGUSR1 plus a mailbox word, so bridged needs no signal or spawn ability. | dashboard Kill quorumd |
| 29 | procmgr_ability dropping | [`qnx/bridged/main.c:136`](../qnx/bridged/main.c#L136) | `int rc = procmgr_ability(0,` | Denies and locks PRIORITY, SPAWN and SIGNAL for root and non-root; bridged refuses to run if it fails. | inspect the process abilities on the target (verify the exact tool on the SDP); try `kill` or `setprio` from bridged and expect EPERM |
| 30 | slog2 registration | [`qnx/common/rt_util.c:89`](../qnx/common/rt_util.c#L89) | `slog2_register(&cfg, &slog_buf` | Structured RTOS logging buffer. | `slog2info` |
| 31 | slog2c | [`qnx/common/rt_util.c:100`](../qnx/common/rt_util.c#L100) | `slog2c(NULL, 0, sev, buf)` | Every log line on QNX. | `slog2info | grep bhukampa` |

## Priority ladder

Higher number = higher priority. All real-time processes use `SCHED_FIFO`; the order is a design decision:

| Priority | Process | Reason |
|---|---|---|
| 62 | `supervisord` | Must always be able to reap and respawn, even when a worker spins. |
| 55 | `quorumd` | Final decision and alert latch. |
| 50 | `detectd` | DSP and trigger generation. |
| 45 | `sensord` | 100 Hz feeder (a timer pulse, not a busy loop). |
| 25 | `seismorm` | `/dev/bhukampa/*`; status reads must never delay detection. |
| 12 | `bridged` | Network facing; below everything it observes. |
| 10 | `stormd` | CPU contention generator (protected mode). |

`supervisord` clears the signal mask and drops children to `SCHED_OTHER` before `posix_spawn`, so a worker that
fails to obtain its own priority can never run at 62 by inheritance.

## Message flow

```
sensord --MsgSend(frame)--> detectd --MsgSend(trigger)--> quorumd --> shared-memory vault (alert, ledger)
   ^ timer pulse (10 ms, TIMER_ABSTIME)                                   |
                                         seismorm (/dev/bhukampa/*)  <----+---->  bridged (read-only map) --TCP--> host
```

quorumd writes the alert to the vault **before** replying to detectd. If quorumd dies between the two, the
restarted process recomputes its state from the vault and a duplicate trigger is absorbed, so an alert is
dispatched once.

## What is deliberately not claimed

* No latency figure here is from real hardware: the QNX 8.0 runs used QEMU software emulation on one emulated CPU.
* Nothing was run on a Raspberry Pi 5; that target is compile-only.
* `sensord` reports seconds-scale tick lateness under this emulation, so a stable 100 Hz cadence is not claimed.
* The estimated magnitude uses illustrative, uncalibrated coefficients on synthetic data.
