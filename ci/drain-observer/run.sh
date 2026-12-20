#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
image=$(realpath "$1")
variant=${2:?expected old or fixed}
log=$(realpath -m "$3")
cpus=${4:-4}
source_dir=$(cd "$(dirname "$0")" && pwd -P)
[[ "$variant" == old || "$variant" == fixed ]] || exit 2
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$tmp/root"/{dev,proc,sys}
aarch64-linux-gnu-gcc -static -O2 -Wall -Wextra -Werror "$source_dir/init.c" -o "$tmp/root/init"
(
    cd "$tmp/root"
    sudo mknod -m 600 dev/console c 5 1
    sudo mknod -m 600 dev/ttyAMA0 c 204 64
    sudo mknod -m 666 dev/null c 1 3
    find . -print0 | cpio --null -o --format=newc --owner=0:0 | gzip -1 > "$tmp/initrd.gz"
)
rc=0
timeout --kill-after=10s 240s qemu-system-aarch64 \
    -machine virt,gic-version=3 -cpu cortex-a57 -accel tcg,thread=multi \
    -smp "$cpus" -m 2048 -nodefaults -nic none -no-reboot -display none -monitor none -serial stdio \
    -kernel "$image" -initrd "$tmp/initrd.gz" \
    -append 'earlycon=pl011,mmio32,0x09000000 console=ttyAMA0,115200n8 loglevel=5 panic=1 rdinit=/init' \
    > "$log" 2>&1 || rc=$?
tail -75 "$log"
if (( rc != 0 )) || grep -Eq 'Kernel panic|BUG:|Oops:|WARNING: CPU:|DRAIN_OBSERVER_FAIL|Unable to handle kernel|soft lockup|rcu.*stall|KASAN:|UBSAN:|bad: scheduling from the idle thread' "$log"; then
    echo "::error::QEMU boot or kernel checks failed (rc=$rc)"
    exit 1
fi
python3 - "$log" "$variant" "$cpus" <<'PY'
from pathlib import Path
import re
import sys

log = Path(sys.argv[1]).read_text(errors="replace")
metrics = {k: int(v) for k, v in re.findall(r"^DRAIN_([A-Z]+)=(\d+)\s*$", log, re.M)}
print("DRAIN_RESULT", sys.argv[2], metrics)
if ("DRAIN_OBSERVER_PASS" not in log or metrics["ONLINE"] != int(sys.argv[3]) or
        metrics["DONE"] != 1 or metrics["ERRORS"] or not metrics["BEFORE"] or
        metrics["LEAVES"] < metrics["BEFORE"]):
    raise SystemExit("no qualifying delayed-only stopper transition, or observer error")
if sys.argv[2] == "old":
    passed = (metrics["PICKS"] == metrics["IDLE"] == 1 and
              metrics["ALONE"] == metrics["CLEANED"] == 0)
else:
    passed = (metrics["PICKS"] == metrics["IDLE"] == 0 and
              metrics["ALONE"] == 1 and metrics["CLEANED"] == metrics["LEAVES"])
if not passed:
    raise SystemExit("unexpected stopper transition for " + sys.argv[2])
PY
