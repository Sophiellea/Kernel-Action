#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
image=$(realpath "$1")
engine=${2:?expected eevdf}
log=$(realpath -m "$3")
cpus=${4:-4}
[[ "$engine" == eevdf && "$cpus" == 4 ]] || exit 2
source_dir=$(cd "$(dirname "$0")" && pwd -P)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$tmp/root"/{dev,proc,sys,cg}
aarch64-linux-gnu-gcc -static -O2 -Wall -Wextra -Werror "$source_dir/init.c" -o "$tmp/root/init"
(
    cd "$tmp/root"
    sudo mknod -m 600 dev/console c 5 1
    sudo mknod -m 600 dev/ttyAMA0 c 204 64
    sudo mknod -m 666 dev/null c 1 3
    find . -print0 | cpio --null -o --format=newc --owner=0:0 | gzip -1 > "$tmp/initrd.gz"
)
rc=0
timeout --kill-after=10s 300s qemu-system-aarch64 \
    -machine virt,gic-version=3 -cpu cortex-a57 -accel tcg,thread=multi \
    -smp "$cpus" -m 2048 -nodefaults -nic none -no-reboot -display none -monitor none -serial stdio \
    -kernel "$image" -initrd "$tmp/initrd.gz" \
    -append 'earlycon=pl011,mmio32,0x09000000 console=ttyAMA0,115200n8 loglevel=5 panic=1 rdinit=/init' \
    > "$log" 2>&1 || rc=$?
tail -140 "$log"
if (( rc != 0 )) || grep -Eq 'Kernel panic|BUG:|Oops:|WARNING: CPU:|SCHED_SMOKE_FAIL|Unable to handle kernel|soft lockup|rcu.*stall|KASAN:|UBSAN:|bad: scheduling from the idle thread|DRAIN_STRESS_FAILED_AT|PROBE_TIMEOUT' "$log"; then
    echo "::error::QEMU boot or kernel checks failed (rc=$rc)"
    exit 1
fi
python3 - "$log" <<'PY'
from pathlib import Path
import re
import sys

lines = Path(sys.argv[1]).read_text(errors="replace").splitlines()
metrics = {}
for line in lines:
    if not re.match(r"^(PROBE|OBS|SCHED_SMOKE|DRAIN_STRESS)_", line) or "=" not in line:
        continue
    key, value = line.split("=", 1)
    if key in metrics:
        raise SystemExit(f"duplicate serial counter {key}")
    metrics[key] = value

for marker in ("SCHED_SMOKE_INIT", "SCHED_SMOKE_GROUP_READY",
               "DRAIN_STRESS_PASS", "SCHED_SMOKE_PASS"):
    if lines.count(marker) != 1:
        raise SystemExit(f"expected one {marker}")

expected = {
    "PROBE_DONE": 1, "PROBE_ERRORS": 0, "OBS_LINK": 0,
    "PROBE_ATTEMPTS": 96, "PROBE_CALLBACKS": 96, "PROBE_DEST": 24,
    "SCHED_SMOKE_CPUS": 4, "SCHED_SMOKE_ENGINE": "eevdf",
    "SCHED_SMOKE_REMOTE_UPDATES": 128, "SCHED_SMOKE_WORKERS": 12,
    "DRAIN_STRESS_EXPECTED": 144, "DRAIN_STRESS_MOVED": 144,
    "DRAIN_STRESS_SLEEP_MASKS": 48, "DRAIN_STRESS_FAST_WAKE_REQUESTS": 48,
    "DRAIN_STRESS_ERRORS": 0, "OBS_READY": 1,
    "OBS_MISMATCH": 0, "OBS_DUPLICATE": 0, "OBS_WRONG_CPU": 0, "OBS_VISIBLE": 0,
}
errors = []
for key, value in expected.items():
    if metrics.get(key) != str(value):
        errors.append(f"{key}: expected {value}, got {metrics.get(key)!r}")
for key in ("PROBE_EARLY", "PROBE_MOVE", "PROBE_STOP", "PROBE_DOUBLE",
            "PROBE_ALONE", "OBS_RELINK", "OBS_SLEEPS", "OBS_EARLY", "OBS_MOVE", "OBS_STOP",
            "DRAIN_STRESS_FUTEX_WAKES"):
    if not re.fullmatch(r"[1-9]\d*", metrics.get(key, "")):
        errors.append(f"{key}: no observed event")
# A proc sample can miss every transition. Require valid sampling records
# and use the independent in-kernel event counters for coverage.
for key, limit in (("SCHED_SMOKE_DELAYED_SAMPLES", 128),
                   ("DRAIN_STRESS_DELAY_SAMPLES", 48),
                   ("DRAIN_STRESS_FUTEX_WAKES", 144)):
    if not re.fullmatch(r"\d+", metrics.get(key, "")) or int(metrics[key]) > limit:
        errors.append(f"{key}: missing or out of range")
if errors:
    raise SystemExit("\n".join(errors))
print("Four-CPU smoke, futex migration and queue observations passed.")
PY
