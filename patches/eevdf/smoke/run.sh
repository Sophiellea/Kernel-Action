#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
image=$(realpath "$1")
engine=${2:?expected cfs, eevdf or eevdf-nodefer}
log=$(realpath -m "$3")
cpus=${4:-4}
source_dir=$(cd "$(dirname "$0")" && pwd -P)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$tmp/root"/{dev,proc,sys,cg}
options=(-DTEST_RFKILL)
loglevel=6
cp "$RUNNER_TEMP/rfkill.ko" "$tmp/root/rfkill.ko"
aarch64-linux-gnu-gcc "${options[@]}" -static -O2 -Wall -Wextra -Werror "$source_dir/init.c" -o "$tmp/root/init"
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
    -append "earlycon=pl011,mmio32,0x09000000 console=ttyAMA0,115200n8 loglevel=$loglevel panic=1 rdinit=/init" \
    > "$log" 2>&1 || rc=$?
tail -110 "$log"
if (( rc != 0 )) || grep -Eq 'Kernel panic|BUG:|Oops:|WARNING: CPU:|SCHED_SMOKE_FAIL|Unable to handle kernel|soft lockup|rcu.*stall|KASAN:|UBSAN:' "$log"; then
    echo "::error::QEMU boot or kernel checks failed (rc=$rc)"
    exit 1
fi
grep -Fq "SCHED_SMOKE_CPUS=$cpus" "$log"
grep -Eq "^SCHED_SMOKE_ENGINE=$engine[[:space:]]*$" "$log"
grep -Fq 'SCHED_SMOKE_REMOTE_UPDATES=128' "$log"
grep -Fq 'SCHED_SMOKE_WORKERS=12' "$log"
grep -Fq 'SCHED_SMOKE_PASS' "$log"
grep -Fq 'OTHER_BUILD_RFKILL_REJECTION_REPRODUCED' "$log"
grep -Fq 'rfkill: exports protected symbol rfkill_alloc' "$log"
