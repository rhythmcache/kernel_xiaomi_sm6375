#!/bin/sh
# Run as root inside the QEMU guest: ./zram_stress.sh ./zram_ioctl_test
# Destroys the contents of zram0 and the backing device.
set -eu

TEST=${1:?usage: $0 /path/to/zram_ioctl_test [backing_dev]}
BDEV=${2:-/dev/vdb}
DEV=/dev/zram0
Z=/sys/block/zram0
STATE=/sys/kernel/debug/zram/zram0/block_state
PIDS=

fail() { echo "FAIL: $*" >&2; exit 1; }

stop_jobs() {
	for p in $PIDS; do kill "$p" 2>/dev/null || true; wait "$p" 2>/dev/null || true; done
	PIDS=
	for f in /sys/devices/system/cpu/cpu[1-9]*/online; do
		[ -w "$f" ] && echo 1 > "$f" 2>/dev/null || true
	done
}

cleanup() {
	stop_jobs
	swapoff $DEV 2>/dev/null || true
	echo 1 > $Z/reset 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 1' INT TERM

setup() {
	swapoff $DEV 2>/dev/null || true
	echo 1 > $Z/reset
	echo lz4 > $Z/comp_algorithm
	echo "algo=zstd priority=1" > $Z/recomp_algorithm
	echo "$BDEV" > $Z/backing_dev
	echo 1 > $Z/compressed_writeback
	echo 128M > $Z/disksize
}

# mm_stat: orig compr used limit max same compacted huge
mm() { awk -v n="$1" '{print $n}' $Z/mm_stat; }
bd_writes() { awk '{print $3}' $Z/bd_stat; }
expect() { [ "$2" -eq "$3" ] || fail "$1: got $2, want $3"; }

write_ref() {
	pids=
	for off in 0 4 8 12; do
		dd if=/tmp/ref of=$DEV bs=1M count=4 skip=$off seek=$off \
		   oflag=direct 2>/dev/null &
		pids="$pids $!"
	done
	for p in $pids; do wait "$p" || fail "write"; done
}

check() {
	dd if=$DEV bs=1M count=16 iflag=direct 2>/dev/null | cmp - /tmp/ref ||
		fail "data mismatch: $1"
	echo "ok   $1"
}

# ---- preflight
[ "$(getconf PAGESIZE)" -eq 4096 ] || fail "script assumes 4K pages"
mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug
[ -r /proc/config.gz ] || fail "need CONFIG_IKCONFIG_PROC to verify debug options"
for o in PROVE_LOCKING DEBUG_ATOMIC_SLEEP KASAN; do
	zcat /proc/config.gz | grep -qx "CONFIG_$o=y" || fail "CONFIG_$o is off"
done
dmesg -C

# 4M same-filled, 4M incompressible, 8M compressible
{
	dd if=/dev/zero bs=1M count=4
	dd if=/dev/urandom bs=1M count=4
	yes "0123456789abcdef0123456789abcdef" | head -c 8388608
} > /tmp/ref 2>/dev/null
expect "ref size" "$(wc -c < /tmp/ref)" 16777216

# ---- 1. per-CPU counters under parallel writes
setup
write_ref
expect orig "$(mm 1)" 16777216
expect same "$(mm 6)" 1024
expect huge "$(mm 8)" 1024
check "lz4 shared read path"

# ---- 2. incompressible marking (the 'tried' fix)
echo type=huge > $Z/recompress
n=$(awk '$3 ~ /n/' $STATE | wc -l)
[ "$n" -ge 1024 ] || fail "only $n slots marked incompressible"
check "after huge recompress"

# ---- 3. zstd recompression and exclusive read path
before=$(mm 2)
echo all > $Z/idle
echo type=idle > $Z/recompress
[ "$(mm 2)" -lt "$before" ] || fail "recompression saved nothing"
expect "orig after recompress" "$(mm 1)" 16777216
expect "huge after recompress" "$(mm 8)" 1024
check "zstd read path"

# ---- 4. writeback, then force the bitmap cursor to wrap
blocks=$(( $(cat /sys/class/block/${BDEV##*/}/size) / 8 ))
echo all > $Z/idle
echo idle > $Z/writeback
[ "$(bd_writes)" -gt 0 ] || fail "nothing written back"
check "backing device read (zstd)"
rounds=0
while [ "$(bd_writes)" -le "$blocks" ]; do
	rounds=$((rounds + 1))
	[ $rounds -le 100 ] || fail "$BDEV too large to wrap, use a smaller one"
	write_ref
	echo all > $Z/idle
	echo idle > $Z/writeback
done
check "bitmap wrap-around ($rounds rounds, lz4 from backing device)"

# ---- 5. counters return to zero
dd if=/dev/zero of=$DEV bs=1M count=16 oflag=direct 2>/dev/null
expect "compr after zeroing" "$(mm 2)" 0
expect "same after zeroing" "$(mm 6)" 4096
expect "huge after zeroing" "$(mm 8)" 0
if command -v blkdiscard >/dev/null; then
	blkdiscard $DEV
	expect "orig after discard" "$(mm 1)" 0
	[ "$(awk '{print $4}' $Z/io_stat)" -ge 4096 ] || fail "notify_free too low"
else
	echo "SKIP discard counters: no blkdiscard"
fi
echo "ok   counters"

# ---- 6. ioctl test with recompression and CPU hotplug running
setup
mkswap $DEV >/dev/null
swapon $DEV

cpus=
for f in /sys/devices/system/cpu/cpu[1-9]*/online; do
	[ -w "$f" ] && cpus="$cpus $f"
done
[ -n "$cpus" ] || fail "need -smp 2 or more"

rm -f /tmp/recomp_ok /tmp/hotplug_fail
( while :; do
	echo all > $Z/idle 2>/dev/null || true
	echo type=idle > $Z/recompress 2>/dev/null && echo . >> /tmp/recomp_ok || true
	sleep 1
done ) &
PIDS="$!"
( while :; do
	for f in $cpus; do
		echo 0 > $f || echo x >> /tmp/hotplug_fail
		sleep 1
		echo 1 > $f || echo x >> /tmp/hotplug_fail
		sleep 1
	done
done ) &
PIDS="$PIDS $!"

"$TEST" $DEV 32 60 || fail "zram_ioctl_test"
stop_jobs
[ -s /tmp/recomp_ok ] || fail "background recompression never succeeded"
[ ! -s /tmp/hotplug_fail ] || fail "CPU hotplug failed"
swapoff $DEV

# ---- kernel log
if dmesg | grep -E 'BUG:|WARNING:|KASAN|Oops|inconsistent lock state'; then
	fail "kernel reported problems"
fi
echo PASS
