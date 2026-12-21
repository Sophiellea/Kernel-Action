#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
image=$(realpath "$1")
engine=${2:?specify the scheduler variant}
log=$(realpath -m "$3")
cpus=${4:-4}
source_dir=$(cd "$(dirname "$0")" && pwd -P)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$tmp/root"/{dev,proc,sys,cg}
options=()
bore_options=()
boot_mode=
live=0
stress=0
groups_test=0
timing_test=0
hotplug=0
cross_test=0
case "$engine" in
    bore703-cross) engine=eevdf; bore_options+=(-DTEST_BORE -DTEST_BORE_LIVE -DTEST_HOTPLUG -DTEST_BORE_CROSS); live=1; hotplug=1; cross_test=1 ;;
    bore703-hotplug-off) engine=eevdf; bore_options+=(-DTEST_BORE_OFF -DTEST_HOTPLUG); boot_mode=0; hotplug=1 ;;
    bore703-hotplug-live) engine=eevdf; bore_options+=(-DTEST_BORE -DTEST_BORE_LIVE -DTEST_HOTPLUG); live=1; hotplug=1 ;;
    bore703-timing) engine=eevdf; bore_options+=(-DTEST_BORE -DTEST_BORE_LIVE -DTEST_BORE_TIMING); live=1; timing_test=1 ;;
    bore703-groups) engine=eevdf; bore_options+=(-DTEST_BORE -DTEST_BORE_LIVE -DTEST_BORE_GROUPS); live=1; groups_test=1 ;;
    bore703-stress) engine=eevdf; bore_options+=(-DTEST_BORE -DTEST_BORE_LIVE -DTEST_BORE_STRESS); live=1; stress=1 ;;
    bore703-live) engine=eevdf; bore_options+=(-DTEST_BORE -DTEST_BORE_LIVE); live=1 ;;
    bore703)     engine=eevdf; bore_options+=(-DTEST_BORE) ;;
    bore703-on)  engine=eevdf; bore_options+=(-DTEST_BORE_ON); boot_mode=1 ;;
    bore703-off) engine=eevdf; bore_options+=(-DTEST_BORE_OFF); boot_mode=0 ;;
esac
loglevel=5
if (( live )); then loglevel=7; fi
case "${HOUJI_CFS:-baseline}" in
    tmpfs|trace|paired) options+=(-DTEST_TMPFS); loglevel=6 ;;
esac
if [[ "${HOUJI_CFS:-baseline}" == paired ]]; then
    options+=(-DTEST_RFKILL)
    cp "$RUNNER_TEMP/rfkill.ko" "$tmp/root/rfkill.ko"
fi
aarch64-linux-gnu-gcc "${options[@]}" "${bore_options[@]}" -static -O2 -Wall -Wextra -Werror "$source_dir/init.c" -o "$tmp/root/init"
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
    -append "earlycon=pl011,mmio32,0x09000000 console=ttyAMA0,115200n8 loglevel=$loglevel panic=1 rdinit=/init${boot_mode:+ sched_bore=$boot_mode}" \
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
if (( live )); then
    grep -Fq 'BORE_LIVE_INPUTS_PASS rejected=7 mode=0644' "$log"
    grep -Fq 'BORE_LIVE gen=0 enabled=1' "$log"
    grep -Fq 'BORE_LIVE gen=1 enabled=0' "$log"
    grep -Fq 'BORE_LIVE gen=2 enabled=1' "$log"
    grep -Fq 'BORE_LIVE_SWITCH_PASS transitions=2 repeats=3 waiter_cleared=1' "$log"
fi
if (( hotplug )); then
    if (( live )); then
        expected='steps=11 transitions=4 generation=6'
    else
        expected='steps=3 transitions=0 generation=0'
    fi
    grep -Eq "^BORE_HOTPLUG_PASS $expected slice_mismatches=0[[:space:]]*$" "$log" || {
        echo "::error::CPU hotplug or base slice scaling check failed"
        exit 1
    }
fi
if (( cross_test )); then
    [[ "$cpus" == 4 && $(grep -c '^BORE_CROSS round=' "$log") -eq 16 ]]
    grep -Eq '^BORE_CROSS_PASS rounds=16 generation=22 online=4 overlaps=[0-9]+[[:space:]]*$' "$log"
    grep -Eq '^BORE_LIVE_LONG_PASS transitions=1000 writers=2 writes=2000 waiter_checks=1000 busy_checks=1000 overlaps=[0-9]+ avail_before_kb=[0-9]+ avail_after_kb=[0-9]+ generation=1022[[:space:]]*$' "$log"
fi
if (( timing_test )); then
    cases=3
    if (( cpus == 4 )); then cases=6; fi
    [[ $(grep -c '^BORE_LIVE_TIMING gen=' "$log") -eq $((4 * cases)) ]]
    grep -Fq "BORE_LIVE_TIMING_PASS groups=$cases transitions=$((4 * cases)) generation=$((2 + 4 * cases)) affinity_restored=1" "$log"
fi
if (( groups_test )); then
    grep -Fq 'BORE_LIVE_GROUPS_PASS transitions=16 moves=32 weights=32 renice=32 idle=16 restores=16 generation=18' "$log"
    [[ $(grep -c '^BORE_LIVE_QUEUE gen=' "$log") -eq 12 ]]
    grep -Fq 'BORE_LIVE_QUEUE_PASS levels=3 transitions=12 generation=30' "$log"
fi
if (( stress )); then
    migrations=0
    if (( cpus > 1 )); then migrations=128; fi
    grep -Fq 'BORE_LIVE_PI_PASS boosts=2 releases=2 generation=4' "$log"
    grep -Fq "BORE_LIVE_STRESS_PASS transitions=128 writers=2 writes=256 forks=128 migrations=$migrations sleepers=72 busy=8 generation=132" "$log"
fi
if [[ -n "$boot_mode" ]]; then
    grep -Eq "^BORE_BOOT enabled=$boot_mode generation=0 sysctl_mode=0444 delay_dequeue=1 base_slice_ns=[1-9][0-9]*[[:space:]]*$" "$log"
fi
if (( ${#bore_options[@]} )); then
    grep -Eq '^SCHED_SMOKE_BORE=7\.0\.3[[:space:]]*$' "$log"
fi
if [[ "$boot_mode" == 0 ]]; then
    grep -Eq '^BORE_OFF nice=0 cpu_ns=[0-9]+ burst_ns=0 penalty_q8=0 score=0 weight=1048576[[:space:]]*$' "$log"
    grep -Eq '^BORE_OFF nice=5 cpu_ns=[0-9]+ burst_ns=0 penalty_q8=0 score=0 weight=343040[[:space:]]*$' "$log"
    grep -Fq 'BORE_OFF_NICE0_NICE5_PASS' "$log"
elif (( ${#bore_options[@]} )); then
    grep -Fq 'BORE_ACTIVE burst_ns=' "$log"
    grep -Fq 'BORE_FUTEX_WAIT_WAKE_EAGAIN_PASS' "$log"
    grep -Fq 'BORE_FUTEX_PRIVATE_EINTR_TIMEOUT_EAGAIN_TIMER_PASS' "$log"
    grep -Fq 'BORE_NICE19_IDLE_OTHER_SLEEP_PASS' "$log"
    grep -Fq 'BORE_WAKE sleeps=' "$log"
fi
if (( ${#options[@]} )); then
    grep -Fq 'TMPFS_XATTR_ACL_PASS' "$log"
    if [[ "$HOUJI_CFS" == trace || "$HOUJI_CFS" == paired ]]; then
        grep -Fq 'HOUJI_AUDIO trace=1' "$log"
        if [[ "$HOUJI_CFS" == paired ]]; then
            grep -Fq 'GKI_RFKILL_LOAD_PASS' "$log"
        fi
    elif grep -Fq 'HOUJI_AUDIO trace=1' "$log"; then
        echo "::error::Unexpected trace in TMPFS control"
        exit 1
    fi
fi
