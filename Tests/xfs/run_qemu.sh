#!/usr/bin/env bash
# Tests/xfs/run_qemu.sh -- early smoke path used while bringing up the XFS
# driver.  The full acceptance gate is Tests/xfs_test_all.sh.

set -uo pipefail
cd "$(dirname "$0")/../.." || exit 1

# build_and_run_qemu.sh removes this tracked file when --isolate-cpus is
# absent; put it back after the smoke run.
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
LOG="${XFS_SMOKE_LOG:-/tmp/xeneva-xfs-smoke.log}"
mkdir -p "$FIXTURES" "$(dirname "$LOG")"

for t in mkfs.xfs xfs_db xfs_repair qemu-system-aarch64 clang ld.lld python3; do
	command -v "$t" >/dev/null 2>&1 || { echo "missing $t" >&2; exit 1; }
done

make -C Libs/XEClib llvm >/dev/null 2>&1 || exit 1
make -C BootAA64 llvm >/dev/null 2>&1 || exit 1
make -C KernelAA64 llvm >/dev/null 2>&1 || exit 1
make -C Process/Init llvm >/dev/null 2>&1 || exit 1
make -C Process/xfstest llvm >/dev/null 2>&1 || exit 1
make -C Drivers/virtioblk >/dev/null 2>&1 || exit 1
cp -f Process/Init/init.exe Resources/resources/
cp -f Process/xfstest/xfstest.exe Resources/resources/
cp -f Drivers/virtioblk/virtblk.dll Resources/resources/

IMG=$(XFS_FIXTURES_DIR="$FIXTURES" python3 Tests/xfs/xfs_fixture.py --basic) || {
	echo "fixture generation failed" >&2
	exit 1
}
if [ ! -r "$IMG" ]; then
	echo "fixture image missing: $IMG" >&2
	exit 1
fi
: >"$LOG"
QEMU_TIMEOUT="${QEMU_TIMEOUT:-180}" \
	./Scripts/Linux/build_and_run_qemu.sh --llvm --headless --no-bt --no-audio \
	--no-data-disk --skip-build --disk-ro="$IMG" >"$LOG" 2>&1 </dev/null
rc=$?
if [ "$rc" -ne 0 ] && [ "$rc" -ne 124 ]; then
	echo "QEMU smoke exit $rc (see $LOG)" >&2
	exit 1
fi
if ! grep -a -q -F "[xfstest] alive" "$LOG"; then
	echo "xfstest did not start (see $LOG)" >&2
	exit 1
fi
if ! grep -a -q -F "[xfs]: mounted at" "$LOG"; then
	echo "XFS did not mount in smoke run (see $LOG)" >&2
	exit 1
fi
echo "XFS smoke PASS ($LOG)"
