#!/bin/sh
set -u

VARIANTS="plain lz4 ztail_4k ztail_64k frag allfrag dedupe dedupe_frag legacy_frag"

prep_images() {
	OUT_DIR="$1"
	SRC_DIR="${OUT_DIR}/src"
	mkdir -p "$OUT_DIR" "$SRC_DIR/many_files"

	echo "mkfs.erofs version: $(mkfs.erofs --version 2>&1 | head -n1)"
	command -v dump.erofs >/dev/null 2>&1 || { echo "ERROR: dump.erofs not found"; exit 1; }

	python3 - "$SRC_DIR" <<'PYEOF' || exit 1
import os, random, sys

src = sys.argv[1]
rng = random.Random(20261228)

def write_file(name, data):
    with open(os.path.join(src, name), "wb") as f:
        f.write(data)

def text(n):
    out = bytearray()
    while len(out) < n:
        out += b"erofs-%d " % rng.randrange(1000)
    return bytes(out[:n])

def randbytes(n):
    return rng.randbytes(n) if hasattr(rng, "randbytes") else bytes(rng.getrandbits(8) for _ in range(n))

# Compressible boundary sizes: 0, 1, 4095, 4096, 4097, 65535, 65536, 65537
for name, sz in [
    ("empty.bin", 0),
    ("p1.bin", 1),
    ("p4095.bin", 4095),
    ("p4096.bin", 4096),
    ("p4097.bin", 4097),
    ("c65535.bin", 65535),
    ("c65536.bin", 65536),
    ("c65537.bin", 65537),
]:
    write_file(name, text(sz))

# Incompressible random files to cover uncompressed/PLAIN tails
write_file("rand_small.bin", randbytes(1500))
write_file("rand_multi.bin", randbytes(13579))

# Long zero runs + mixed data
write_file("zeros.bin", b"\x00" * 65536 + b"EROFS_TAIL" + b"\x00" * 16384)

# Repeated compressible blocks at unaligned offsets (triggers secondary bvec copies)
blk = text(4096)
write_file("unaligned.bin", b"HEAD" + blk * 8 + b"MID" + blk * 8 + b"TAIL")

# Identical & shifted-offset compressible files for dedupe
dup = text(65536)
write_file("dedupe_a.bin", dup)
write_file("dedupe_b.bin", b"x" * 123 + dup)

# Larger compressible file for big pcluster & readahead
write_file("big.bin", text(262144))

# Symlink
os.symlink("p1.bin", os.path.join(src, "link_p1"))

# 2000-entry directory for erofs_readdir readahead
many = os.path.join(src, "many_files")
for i in range(1, 2001):
    with open(os.path.join(many, f"f_{i}.txt"), "w") as f:
        f.write(f"entry_{i}\n")
PYEOF

	(cd "$SRC_DIR" && find . -type f | sort | xargs sha256sum) > "$OUT_DIR/manifest.sha256" || exit 1

	build_variant() {
		vname="$1"
		shift
		expect_feat="$1"
		shift
		img="$OUT_DIR/${vname}.img"

		if ! mkfs.erofs "$@" "$img" "$SRC_DIR" >/dev/null 2>&1; then
			echo "SKIP $vname (mkfs.erofs rejected flags: $*)"
			touch "$OUT_DIR/${vname}.skip"
			rm -f "$img"
			return 0
		fi
		if [ -n "$expect_feat" ]; then
			if ! dump.erofs -s "$img" 2>/dev/null | grep -qiE "$expect_feat"; then
				echo "SKIP $vname (dump.erofs -s missing '$expect_feat'; got: $(dump.erofs -s "$img" 2>/dev/null | tr '\n' ' '))"
				touch "$OUT_DIR/${vname}.skip"
				rm -f "$img"
				return 0
			fi
		fi
		if command -v fsck.erofs >/dev/null 2>&1; then
			rm -rf "$OUT_DIR/fsck_out"
			if ! fsck_err=$(fsck.erofs --extract="$OUT_DIR/fsck_out" "$img" 2>&1); then
				echo "SKIP $vname (fsck.erofs --extract failed: $fsck_err)"
				touch "$OUT_DIR/${vname}.skip"
				rm -rf "$img" "$OUT_DIR/fsck_out"
				return 0
			fi
			if ! (cd "$OUT_DIR/fsck_out" && sha256sum -c "$OUT_DIR/manifest.sha256" >/dev/null 2>&1); then
				echo "SKIP $vname (fsck.erofs --extract failed manifest; mkfs.erofs produced corrupt image)"
				touch "$OUT_DIR/${vname}.skip"
				rm -rf "$img" "$OUT_DIR/fsck_out"
				return 0
			fi
			rm -rf "$OUT_DIR/fsck_out"
		fi
		echo "BUILT $vname ($(wc -c < "$img") bytes)"
	}

	build_variant plain ""
	build_variant lz4 "lz4" -zlz4hc
	build_variant ztail_4k "ztailpacking" -zlz4hc -C 4096 -Eztailpacking
	build_variant ztail_64k "ztailpacking" -zlz4hc -C 65536 -Eztailpacking
	build_variant frag "fragments" -zlz4hc -Efragments,ztailpacking
	build_variant allfrag "fragments" -zlz4hc -Eall-fragments
	build_variant dedupe "" -zlz4hc -Ededupe
	build_variant dedupe_frag "dedupe|fragments" -zlz4hc -Ededupe,fragments
	build_variant legacy_frag "fragments" -zlz4hc -Elegacy-compress,fragments,ztailpacking

	if [ -f "$OUT_DIR/dedupe.img" ] && [ -f "$OUT_DIR/lz4.img" ]; then
		dsz=$(wc -c < "$OUT_DIR/dedupe.img")
		lsz=$(wc -c < "$OUT_DIR/lz4.img")
		echo "dedupe.img ($dsz bytes) vs lz4.img ($lsz bytes)"
		if [ "$dsz" -ge "$lsz" ]; then
			echo "SKIP dedupe (dedupe.img not smaller than lz4.img; deduplication not active)"
			touch "$OUT_DIR/dedupe.skip"
			rm -f "$OUT_DIR/dedupe.img"
		fi
	fi

	rm -rf "$SRC_DIR"
}

run_guest() {
	IMG_DIR="$1"
	MNT="$2"
	RESULTS=""
	FAIL=0

	mkdir -p "$MNT"
	for v in $VARIANTS; do
		if [ -f "$IMG_DIR/${v}.skip" ]; then
			RESULTS="${RESULTS}${v}:SKIPPED\n"
			FAIL=1
			continue
		fi
		img="$IMG_DIR/${v}.img"
		if [ ! -f "$img" ]; then
			RESULTS="${RESULTS}${v}:FAIL(missing_img)\n"
			FAIL=1
			continue
		fi

		echo "=== Testing EROFS variant: $v ==="
		V_RC=0
		mount -t erofs -o loop "$img" "$MNT" || V_RC=1
		if [ "$V_RC" -eq 0 ]; then
			(cd "$MNT" && cut -d' ' -f3- "$IMG_DIR/manifest.sha256" | xargs -n 8 -P 4 sha256sum) > /tmp/got.sha256 || { echo "[$v] sha256sum failed"; V_RC=1; }
			if [ "$V_RC" -eq 0 ]; then
				sort "$IMG_DIR/manifest.sha256" > /tmp/exp.sorted
				sort /tmp/got.sha256 > /tmp/got.sorted
				if ! cmp -s /tmp/exp.sorted /tmp/got.sorted; then
					echo "[$v] checksum mismatch:"
					diff -u /tmp/exp.sorted /tmp/got.sorted | head -n 40
					V_RC=1
				fi
			fi
		fi
		if [ "$V_RC" -eq 0 ]; then
			echo 3 > /proc/sys/vm/drop_caches
			/usr/local/bin/erofs_test "$MNT" 4 1337 || { echo "[$v] erofs_test failed"; V_RC=1; }
		fi
		if [ "$V_RC" -eq 0 ]; then
			echo 3 > /proc/sys/vm/drop_caches
			(cd "$MNT" && sha256sum -c "$IMG_DIR/manifest.sha256" >/dev/null) || { echo "[$v] post-drop_caches sha256sum -c failed"; V_RC=1; }
		fi
		umount "$MNT" || { echo "[$v] umount failed"; V_RC=1; }

		# Quick mount/unmount loop to exercise shrinker & packed_inode teardown
		if [ "$V_RC" -eq 0 ]; then
			for n in 1 2 3; do
				mount -t erofs -o loop "$img" "$MNT" && umount "$MNT" || { V_RC=1; break; }
			done
		fi

		if [ "$V_RC" -eq 0 ]; then
			RESULTS="${RESULTS}${v}:PASS\n"
		else
			RESULTS="${RESULTS}${v}:FAIL\n"
			FAIL=1
		fi
	done

	echo "=== EROFS MATRIX SUMMARY ==="
	printf "%b" "$RESULTS"
	return "$FAIL"
}

if [ "${1:-}" = "--prep" ]; then
	prep_images "$2"
else
	run_guest "${1:-/opt/erofs-test}" "${2:-/mnt/erofs}"
fi
