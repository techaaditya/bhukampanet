#!/usr/bin/env bash
set -u

echo "=== BhukampaNet Environment Diagnostics ==="
echo "Host OS/Arch : $(uname -sm)"

pass_count=0
warn_count=0

check_cmd() {
    local label="$1"
    local cmd="$2"
    local hint="$3"
    if command -v "$cmd" >/dev/null 2>&1; then
        local ver
        ver=$("$cmd" --version 2>&1 | head -n 1 || true)
        printf "[PASS] %-18s %s (%s)\n" "$label" "$(command -v "$cmd")" "$ver"
        pass_count=$((pass_count + 1))
    else
        printf "[WARN] %-18s not found. %s\n" "$label" "$hint"
        warn_count=$((warn_count + 1))
    fi
}

if command -v gcc >/dev/null 2>&1; then
    check_cmd "Host C Compiler" "gcc" ""
elif command -v clang >/dev/null 2>&1; then
    check_cmd "Host C Compiler" "clang" ""
else
    printf "[WARN] %-18s neither gcc nor clang found on PATH.\n" "Host C Compiler"
    warn_count=$((warn_count + 1))
fi

check_cmd "GNU Make" "make" "Install make (e.g. build-essential / msys2 / w64devkit)."

if [ -n "${QNX_HOST:-}" ] && [ -n "${QNX_TARGET:-}" ]; then
    printf "[PASS] %-18s QNX_HOST=%s\n" "QNX Env" "$QNX_HOST"
    printf "       %-18s QNX_TARGET=%s\n" "" "$QNX_TARGET"
    pass_count=$((pass_count + 1))
else
    printf "[WARN] %-18s QNX_HOST / QNX_TARGET unset. Run: source ~/qnx800/qnxsdp-env.sh (or qnxsdp-env.bat on Windows).\n" "QNX Env"
    warn_count=$((warn_count + 1))
fi

if command -v qcc >/dev/null 2>&1; then
    qcc_ver=$(qcc -V 2>&1 | tr '\n' ' ' | sed 's/  */ /g')
    printf "[PASS] %-18s %s (%s)\n" "QNX qcc" "$(command -v qcc)" "$qcc_ver"
    pass_count=$((pass_count + 1))
else
    printf "[WARN] %-18s not found. Source QNX SDP 8.0 environment first.\n" "QNX qcc"
    warn_count=$((warn_count + 1))
fi

check_cmd "QEMU x86_64" "qemu-system-x86_64" "Install QEMU x86_64 to boot QNX 8.0 QSTI."

if command -v python3 >/dev/null 2>&1; then
    check_cmd "Python 3" "python3" ""
elif command -v python >/dev/null 2>&1; then
    check_cmd "Python" "python" ""
else
    printf "[WARN] %-18s python3/python not found.\n" "Python 3"
    warn_count=$((warn_count + 1))
fi

check_cmd "Node.js" "node" "Install Node.js >= 18."
check_cmd "npm" "npm" "Install npm."

echo "Git Remotes  :"
git remote -v 2>/dev/null || echo "  (none)"

echo "=== Summary: $pass_count PASS, $warn_count WARN ==="
exit 0
