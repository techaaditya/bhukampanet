#!/usr/bin/env bash
# BhukampaNet benchmark runner: three reproducible experiments -> evidence/*.json
#
#   scripts/run_qnx_benchmarks.sh --mode host            local POSIX simulation (CI sanity)
#   scripts/run_qnx_benchmarks.sh --mode qnx             QNX 8.0 QEMU target over ssh
#
# Experiments (see scripts/bench.py for the details and the exact checks):
#   1. 4-scenario verification suite  -> evidence/scenarios_<tag>.json
#   2. CPU storm: SCHED_FIFO vs best-effort -> evidence/storm_comparison_<tag>.json
#   3. mid-quake kill -9 of detectd/quorumd -> evidence/fault_recovery_<tag>.json
# <tag> is "host" or "qnx8". Each file carries the runtime the daemons themselves
# report ("host-posix-sim" / "qnx8-qemu"), a UTC timestamp and hardware details.
#
# Options: --only scenarios,storm,fault   --speed N (1 = valid timing, default)
#          --kill-repeats N   --storm-threads N   --out DIR
# QNX target (see scripts/deploy_qemu.sh): QNX_TARGET_HOST (localhost),
#   QNX_SSH_PORT (2222), QNX_SSH_USER (root), QNX_REMOTE_DIR (/tmp/bhukampa),
#   QEMU_FLAGS (recorded verbatim in the evidence; set it to your qemu command line).
#
# BhukampaNet is an engineering prototype, not a certified life-safety system.
set -euo pipefail

cd "$(dirname "$0")/.."

mode=""
args=("$@")
for ((i = 0; i < ${#args[@]}; i++)); do
    if [[ "${args[$i]}" == "--mode" ]]; then
        mode="${args[$((i + 1))]:-}"
    fi
done
if [[ "$mode" != "host" && "$mode" != "qnx" ]]; then
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
    echo "error: --mode host|qnx is required" >&2
    exit 2
fi

command -v python3 >/dev/null 2>&1 || { echo "error: python3 is required" >&2; exit 1; }

if [[ "$mode" == "host" ]]; then
    for b in supervisord quorumd detectd seismorm sensord stormd bhukampa_ctl; do
        [[ -x "build/host/$b" ]] || { echo "error: build/host/$b missing - run 'make host' first" >&2; exit 1; }
    done
    echo "[bench] HOST SIMULATION: results are stamped host-posix-sim and are NOT QNX evidence"
else
    echo "[bench] QNX target ${QNX_TARGET_HOST:-localhost}:${QNX_SSH_PORT:-2222} (deploy first: scripts/deploy_qemu.sh)"
fi

exec python3 scripts/bench.py "$@"
