#!/usr/bin/env bash
# Copy the QNX build and the scenario files to a running QNX 8.0 target (QEMU).
#
#   make qnx-x86_64 && scripts/deploy_qemu.sh
#
# Environment: QNX_TARGET_HOST (localhost)  QNX_SSH_PORT (2222)  QNX_SSH_USER (root)
#              QNX_REMOTE_DIR (/tmp/bhukampa)  QNX_BUILD_DIR (build/qnx-x86_64)
# The QEMU guest must forward host port $QNX_SSH_PORT to its sshd (port 22), e.g.
#   -nic user,hostfwd=tcp::2222-:22
#
# BhukampaNet is an engineering prototype, not a certified life-safety system.
set -euo pipefail

cd "$(dirname "$0")/.."

host="${QNX_TARGET_HOST:-localhost}"
port="${QNX_SSH_PORT:-2222}"
user="${QNX_SSH_USER:-root}"
remote="${QNX_REMOTE_DIR:-/tmp/bhukampa}"
build="${QNX_BUILD_DIR:-build/qnx-x86_64}"

need=(supervisord quorumd detectd seismorm sensord stormd bhukampa_ctl)
for b in "${need[@]}"; do
    [[ -f "$build/$b" ]] || { echo "error: $build/$b not found - run 'make qnx-x86_64' first (needs the QNX SDP qcc)" >&2; exit 1; }
done
shopt -s nullglob
scen=(data/scenarios/*.bin)
[[ ${#scen[@]} -eq 4 ]] || { echo "error: expected 4 scenario files in data/scenarios, found ${#scen[@]}" >&2; exit 1; }

ssh_opts=(-p "$port" -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR)
scp_opts=(-P "$port" -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR)
target="$user@$host"

echo "[deploy] target $target:$port -> $remote"
ssh "${ssh_opts[@]}" "$target" "mkdir -p '$remote/bin' '$remote/data/scenarios' '$remote/run'" \
    || { echo "error: cannot reach the target over ssh (is QEMU up with hostfwd to port 22 and key auth set?)" >&2; exit 1; }

for b in "${need[@]}"; do
    [[ -f "$build/$b" ]] && scp "${scp_opts[@]}" "$build/$b" "$target:$remote/bin/$b" >/dev/null
done
# bridged is optional until Phase 05.
[[ -f "$build/bridged" ]] && scp "${scp_opts[@]}" "$build/bridged" "$target:$remote/bin/bridged" >/dev/null
scp "${scp_opts[@]}" "${scen[@]}" "$target:$remote/data/scenarios/" >/dev/null
ssh "${ssh_opts[@]}" "$target" "chmod +x '$remote'/bin/*"

# Smoke test: the binaries must run on the target architecture (usage exits 2).
set +e
ssh "${ssh_opts[@]}" "$target" "'$remote/bin/bhukampa_ctl' >/dev/null 2>&1"
rc=$?
set -e
if [[ $rc -ne 2 ]]; then
    echo "error: bhukampa_ctl did not run on the target (exit $rc): wrong architecture build?" >&2
    exit 1
fi
echo "[deploy] OK: binaries and scenarios are on the target. Next:"
echo "         scripts/run_qnx_benchmarks.sh --mode qnx"
