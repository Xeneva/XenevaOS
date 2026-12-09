#!/usr/bin/env sh
set -eu
cd "$(dirname "$0")"
out="${TMPDIR:-/tmp}/xfs_unit"
cc -std=c11 -Wall -Wextra -Werror -idirafter ../../BaseHdr -I. \
	test_xfs_format.c ../../KernelAA64/Fs/XFS/xfs_crc32c.c -o "$out"
"$out"
