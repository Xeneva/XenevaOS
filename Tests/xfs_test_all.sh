#!/usr/bin/env bash
# Tests/xfs_test_all.sh -- XFS read-only acceptance gate plus optional
# write/stress/benchmark gates.
#
# The fixtures are built with mkfs.xfs -p (populate from a directory), so no
# loop mount or root privilege is needed.  XFS_REQUIRE_ROOT=1 preserves the
# old explicit-root contract for environments that want it.
#
# Four QEMU boots cover the positive feature matrix, corrupted-directory
# handling, and every mount rejection.  Images are SHA256-compared before and
# after the guest runs.

set -uo pipefail
cd "$(dirname "$0")/.." || exit 1

# build_and_run_qemu.sh removes Resources/resources/cores.cnf unless
# --isolate-cpus is passed.  That file is tracked in this tree; preserve it
# across the gate so a successful test run leaves the worktree unchanged.
CORES_CNF="Resources/resources/cores.cnf"
CORES_BAK=""
cleanup_cores() {
	if [ -n "$CORES_BAK" ] && [ -f "$CORES_BAK" ]; then
		cp -f "$CORES_BAK" "$CORES_CNF"
		chmod 644 "$CORES_CNF"
		rm -f "$CORES_BAK"
	fi
}
cleanup_harness() {
	cleanup_cores
	rm -f Resources/resources/xfstest.exe
}
if [ -f "$CORES_CNF" ]; then
	CORES_BAK=$(mktemp)
	cp "$CORES_CNF" "$CORES_BAK"
fi
trap cleanup_harness EXIT INT TERM

FIXTURES="${XFS_FIXTURES_DIR:-/tmp/xeneva-xfs}"
LOGDIR="${XFS_LOG_DIR:-/tmp/xeneva-xfs-logs}"
QEMU_TIMEOUT="${QEMU_TIMEOUT:-300}"
fails=0

ok()  { printf '  %-52s ok\n' "$1"; }
bad() { printf '  %-52s FAILED (%s)\n' "$1" "${2:-}"; fails=$((fails + 1)); }

if [ "${XFS_REQUIRE_ROOT:-0}" = "1" ] && [ "$(id -u)" -ne 0 ]; then
	echo "XFS TEST SKIP: root required for loop mounts"
	exit 77
fi

for t in mkfs.xfs xfs_db xfs_bmap xfs_repair qemu-system-aarch64 clang ld.lld python3; do
	if ! command -v "$t" >/dev/null 2>&1; then
		echo "XFS TEST FAIL: missing $t" >&2
		exit 1
	fi
done

xfs_ver=$(mkfs.xfs -V 2>&1 | awk '{print $3}' | head -1)
xfs_major=${xfs_ver%%.*}
xfs_rest=${xfs_ver#*.}
xfs_minor=${xfs_rest%%.*}
if ! { [ "$xfs_major" -gt 6 ] 2>/dev/null ||
	{ [ "$xfs_major" -eq 6 ] 2>/dev/null && [ "$xfs_minor" -ge 17 ]; }; }; then
	echo "XFS TEST FAIL: mkfs.xfs >= 6.17 required for -p directory populate (found ${xfs_ver:-unknown})" >&2
	exit 1
fi

mkdir -p "$LOGDIR" "$FIXTURES"
BUILD_LOG="$LOGDIR/build.log"
: >"$BUILD_LOG"

echo "build"
if [ -n "${CLEAN:-}" ]; then
	make -C Libs/XEClib clean >>"$BUILD_LOG" 2>&1 || bad "clean XEClib" "make"
	make -C BootAA64 clean >>"$BUILD_LOG" 2>&1 || bad "clean BootAA64" "make"
	make -C KernelAA64 clean >>"$BUILD_LOG" 2>&1 || bad "clean KernelAA64" "make"
	for app in Init xfstest; do
		make -C "Process/$app" clean >>"$BUILD_LOG" 2>&1
	done
	make -C Drivers/virtioblk clean >>"$BUILD_LOG" 2>&1
fi

build_one() {
	local label="$1"; shift
	if ! ( "$@" ) >>"$BUILD_LOG" 2>&1; then
		bad "build $label" "see $BUILD_LOG"
		return 1
	fi
	ok "build $label"
}
build_one "XEClib" make -C Libs/XEClib llvm
build_one "BootAA64" make -C BootAA64 llvm
build_one "KernelAA64" make -C KernelAA64 llvm
build_one "Init" make -C Process/Init llvm
build_one "xfstest" make -C Process/xfstest llvm
build_one "virtblk" make -C Drivers/virtioblk
if [ "$fails" -ne 0 ]; then
	echo "build failed; stopping" >&2
	exit 1
fi
cp -f Process/Init/init.exe Resources/resources/ >>"$BUILD_LOG" 2>&1
cp -f Process/xfstest/xfstest.exe Resources/resources/ >>"$BUILD_LOG" 2>&1
cp -f Drivers/virtioblk/virtblk.dll Resources/resources/ >>"$BUILD_LOG" 2>&1

echo "host unit"
if Tests/xfs/run_unit.sh >"$LOGDIR/unit.log" 2>&1; then
	if grep -q "xfs_format: all checks passed" "$LOGDIR/unit.log"; then
		ok "xfs_format unit test"
	else
		bad "xfs_format unit test" "missing pass line"
	fi
else
	bad "xfs_format unit test" "non-zero exit"
fi

echo "fixtures"
if [ "${XFS_REUSE_FIXTURES:-0}" = "1" ]; then
	export XFS_REUSE_FIXTURES=1
fi
if ! XFS_FIXTURES_DIR="$FIXTURES" python3 Tests/xfs/xfs_fixture.py >>"$LOGDIR/fixtures.log" 2>&1; then
	bad "fixture generation" "see $LOGDIR/fixtures.log"
	exit 1
fi
ok "fixtures in $FIXTURES"

run_boot_mode() {  # mode name timeout disk...
	local mode="$1" name="$2" timeout="$3"; shift 3
	local log="$LOGDIR/$name.log"
	: >"$log"
	local args=(--llvm --headless --no-bt --no-audio --no-data-disk --skip-build)
	local flag="--disk-ro"
	[ "$mode" = "rw" ] && flag="--disk"
	local d
	for d in "$@"; do
		args+=("$flag=$d")
	done
	QEMU_TIMEOUT="$timeout" ./Scripts/Linux/build_and_run_qemu.sh "${args[@]}" \
		>"$log" 2>&1 </dev/null
	local rc=$?
	if [ "$rc" -eq 0 ] || [ "$rc" -eq 124 ]; then
		ok "QEMU $name exited ($rc)"
	else
		bad "QEMU $name exit" "got $rc"
	fi
	BOOT_LOG="$log"
}
run_boot()    { run_boot_mode ro "$@"; }
run_boot_rw() { run_boot_mode rw "$@"; }

count_of() { grep -a -c -F "$1" "$2" 2>/dev/null || true; }
has()      { grep -a -q -F "$1" "$2"; }
has_re()   { grep -a -q -E "$1" "$2"; }
need_count() {
	local label="$1" pat="$2" file="$3" want="$4" got
	got=$(count_of "$pat" "$file")
	if [ "$got" -eq "$want" ]; then ok "$label ($got)"; else bad "$label" "got $got want $want"; fi
}
need() {
	local label="$1" pat="$2" file="$3"
	if has "$pat" "$file"; then ok "$label"; else bad "$label" "missing: $pat"; fi
}
need_re() {
	local label="$1" pat="$2" file="$3"
	if has_re "$pat" "$file"; then ok "$label"; else bad "$label" "missing: $pat"; fi
}
no_fails() {
	local file="$1"
	if has "[xfstest] FAIL" "$file"; then bad "no xfstest FAIL" "found"; else ok "no xfstest FAIL"; fi
}

D="$FIXTURES"
BOOT_LOG=
echo "boot 1: positive matrix"
run_boot positive "$QEMU_TIMEOUT" "$D/xfs_default.img" "$D/xfs_strict.img" "$D/xfs_multiag.img"
L1="$BOOT_LOG"
need "crc32c self-test" "[xfs]: crc32c self-test passed" "$L1"
need_count "three XFS mounts" "[xfs]: mounted at" "$L1" 3
need_re "positive summary" "\[xfstest\] SUMMARY 3 fixtures, [0-9]+ ok, 0 failed" "$L1"
for p in "short symlink" "remote symlink" "sparse holes" "bmbt extents" "hardlink" "deep path" "multiag: extent ag" "read-only content unchanged" "read-only create rejected"; do
	need "PASS $p" "[xfstest] PASS $p" "$L1"
done
need "partial read cursor" "[xfstest] PASS partial read cursor" "$L1"
need "write rejected" "[xfs]: write rejected: read-only filesystem" "$L1"
no_fails "$L1"

echo "boot 2: corrupted directory, root, inobt"
run_boot corrupt "$QEMU_TIMEOUT" "$D/xfs_baddir.img" "$D/xfs_badroot.img" "$D/xfs_badbtree.img"
L2="$BOOT_LOG"
need_count "one XFS mount" "[xfs]: mounted at" "$L2" 1
need_re "corrupt summary" "\[xfstest\] SUMMARY 1 fixtures?, [0-9]+ ok, 0 failed" "$L2"
need "baddir rejected" "[xfs]: corrupt directory block" "$L2"
need "baddir PASS" "[xfstest] PASS baddir: corrupt directory rejected" "$L2"
need "badroot log" "[xfs]: mount failed: root inode CRC mismatch" "$L2"
need "badbtree log" "[xfs]: mount failed: corrupt inobt block" "$L2"
need_count "exactly two mount failures" "[xfs]: mount failed:" "$L2" 2
no_fails "$L2"

echo "boot 3: superblock, version, incompat"
run_boot reject3 180 "$D/xfs_badsb.img" "$D/xfs_v4.img" "$D/xfs_parent.img"
L3="$BOOT_LOG"
need_count "no XFS mount" "[xfs]: mounted at" "$L3" 0
need "badsb log" "[xfs]: mount failed: superblock CRC mismatch" "$L3"
need "v4 log" "[xfs]: mount failed: unsupported version 4" "$L3"
need "parent log" "[xfs]: mount failed: unsupported incompat features 0x80" "$L3"
need_count "exactly three mount failures" "[xfs]: mount failed:" "$L3" 3
need_re "empty summary" "\[xfstest\] SUMMARY 0 fixtures, 0 ok, 0 failed" "$L3"
no_fails "$L3"

echo "boot 4: blocksize, dirty log"
run_boot reject4 180 "$D/xfs_badblock.img" "$D/xfs_dirty.img"
L4="$BOOT_LOG"
need_count "no XFS mount" "[xfs]: mounted at" "$L4" 0
need "badblock log" "[xfs]: mount failed: unsupported blocksize 2048" "$L4"
need "dirty log" "[xfs]: mount failed: log is dirty" "$L4"
need_count "exactly two mount failures" "[xfs]: mount failed:" "$L4" 2
need_re "empty summary" "\[xfstest\] SUMMARY 0 fixtures, 0 ok, 0 failed" "$L4"
no_fails "$L4"

if [ "${XFS_STRESS:-0}" = "1" ]; then
	echo "stress: 10,000-entry directory + 64 MiB file"
	if ! XFS_FIXTURES_DIR="$FIXTURES" python3 Tests/xfs/stress.py >>"$LOGDIR/stress-fixture.log" 2>&1; then
		bad "stress fixture" "see log"
	else
		ok "stress fixture"
		run_boot stress "$QEMU_TIMEOUT" "$D/xfs_stress.img"
		LS="$BOOT_LOG"
		need "stress mounted" "[xfs]: mounted at" "$LS"
		need "stress fixture found" "[xfstest] found fixture stress" "$LS"
		need_re "stress summary" "\[xfstest\] SUMMARY 1 fixture, [0-9]+ ok, 0 failed" "$LS"
		no_fails "$LS"
		if ( cd / && sha256sum -c "$FIXTURES/stress.sha256" ) >"$LOGDIR/stress-sha.log" 2>&1; then
			ok "stress image unchanged"
		else
			bad "stress image SHA256" "see log"
		fi
	fi
fi

if [ "${XFS_WRITE:-0}" = "1" ]; then
	echo "write: in-place extents and shortform create"
	if ! XFS_FIXTURES_DIR="$FIXTURES" python3 Tests/xfs/xfs_fixture.py --write \
			>>"$LOGDIR/write-fixture.log" 2>&1; then
		bad "write fixture" "see log"
	else
		ok "write fixture"
		run_boot_rw write "$QEMU_TIMEOUT" "$D/xfs_write.img"
		LW="$BOOT_LOG"
		need "write mounted" "[xfs]: mounted at" "$LW"
		need "write fixture found" "[xfstest] found fixture write" "$LW"
		need "cached block overwrite PASS" "[xfstest] PASS in-place write cached blocks" "$LW"
		need "write mid-file PASS" "[xfstest] PASS in-place write mid-file" "$LW"
		need "create file PASS" "[xfstest] PASS created file write" "$LW"
		need "partial write usercopy PASS" "[xfstest] PASS partial write usercopy" "$LW"
		need_re "write summary" "\[xfstest\] SUMMARY 1 fixture, [0-9]+ ok, 0 failed" "$LW"
		no_fails "$LW"
		if xfs_repair -n "$D/xfs_write.img" >"$LOGDIR/repair-write.log" 2>&1; then
			ok "xfs_repair -n after write"
		else
			bad "xfs_repair -n after write" "see log"
		fi
	fi
fi

if [ "${XFS_BENCH:-0}" = "1" ]; then
	echo "benchmark: 64 MiB sequential read, QEMU cache=${XENEVA_DISK_CACHE:-none}"
	if ! XFS_FIXTURES_DIR="$FIXTURES" python3 Tests/xfs/xfs_fixture.py --bench \
			>>"$LOGDIR/bench-fixture.log" 2>&1; then
		bad "bench fixture" "see log"
	else
		ok "bench fixture"
		_saved_cache="${XENEVA_DISK_CACHE-}"
		export XENEVA_DISK_CACHE="${XENEVA_DISK_CACHE:-none}"
		run_boot bench "$QEMU_TIMEOUT" "$D/xfs_bench.img"
		LB="$BOOT_LOG"
		if [ -n "$_saved_cache" ]; then
			export XENEVA_DISK_CACHE="$_saved_cache"
		else
			unset XENEVA_DISK_CACHE
		fi
		need "bench mounted" "[xfs]: mounted at" "$LB"
		need_re "bench summary" "\[xfstest\] SUMMARY 1 fixture, [0-9]+ ok, 0 failed" "$LB"
		no_fails "$LB"
		for run in 0 1 2 3 4; do
			need "read benchmark run $run" "[xfsbench] run $run" "$LB"
		done
		median=$(grep -a -o 'mibps [0-9]*' "$LB" |
			awk '{print $2}' | sort -n | sed -n '3p')
		bench_min="${XFS_BENCH_MIN_MIBPS:-0}"
		if [ -n "$median" ] && [ "$median" -ge "$bench_min" ]; then
			ok "benchmark median $median MiB/s (min $bench_min)"
		else
			bad "benchmark median" "got ${median:-none}, want >=$bench_min"
		fi
		if xfs_repair -n "$D/xfs_bench.img" >"$LOGDIR/repair-bench.log" 2>&1; then
			ok "xfs_repair -n bench"
		else
			bad "xfs_repair -n bench" "see log"
		fi
	fi
fi

if [ "${XFS_BENCH_WRITE:-0}" = "1" ]; then
	echo "benchmark: 64 MiB sequential read and in-place overwrite, QEMU cache=${XENEVA_DISK_CACHE:-none}"
	if ! XFS_FIXTURES_DIR="$FIXTURES" python3 Tests/xfs/xfs_fixture.py --bench-write \
			>>"$LOGDIR/bench-write-fixture.log" 2>&1; then
		bad "bench-write fixture" "see log"
	else
		ok "bench-write fixture"
		_saved_cache="${XENEVA_DISK_CACHE-}"
		export XENEVA_DISK_CACHE="${XENEVA_DISK_CACHE:-none}"
		run_boot_rw benchwrite "$QEMU_TIMEOUT" "$D/xfs_bench_rw.img"
		LBW="$BOOT_LOG"
		if [ -n "$_saved_cache" ]; then
			export XENEVA_DISK_CACHE="$_saved_cache"
		else
			unset XENEVA_DISK_CACHE
		fi
		need "bench-write mounted" "[xfs]: mounted at" "$LBW"
		need_re "bench-write summary" "\[xfstest\] SUMMARY 1 fixture, [0-9]+ ok, 0 failed" "$LBW"
		no_fails "$LBW"
		for run in 0 1 2 3 4; do
			need "benchmark read run $run" "[xfsbench] run $run" "$LBW"
			need "benchmark write run $run" "[xfsbench-write] run $run" "$LBW"
			need_re "benchmark sync run $run" "\\[xfsbench-sync\\] run $run us [0-9]+ rc 0" "$LBW"
		done
		if xfs_repair -n "$D/xfs_bench_rw.img" >"$LOGDIR/repair-bench-write.log" 2>&1; then
			ok "xfs_repair -n bench-write"
		else
			bad "xfs_repair -n bench-write" "see log"
		fi
	fi
fi

echo "immutability"
if ( cd / && sha256sum -c "$FIXTURES/before.sha256" ) >"$LOGDIR/sha256.log" 2>&1; then
	ok "image SHA256 unchanged"
else
	bad "image SHA256" "see $LOGDIR/sha256.log"
fi
for name in default strict multiag; do
	if xfs_repair -n "$D/xfs_$name.img" >"$LOGDIR/repair-$name.log" 2>&1; then
		ok "xfs_repair -n $name"
	else
		bad "xfs_repair -n $name" "see log"
	fi
done

echo
if [ "$fails" -eq 0 ]; then
	echo "XFS TEST PASS"
	exit 0
fi
echo "XFS TEST FAIL ($fails checks)"
exit 1
