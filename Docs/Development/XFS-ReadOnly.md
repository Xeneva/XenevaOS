# XFS v5 Driver (AArch64)

`KernelAA64/Fs/XFS` mounts CRC-enabled XFS v5 filesystems and exposes them
through the existing Aurora VFS.  The mount/read path is complete.  The first
write milestone supports in-place overwrites of already allocated, written
data extents and creation of one-block regular files in shortform directories.
Both write paths update on-disk metadata synchronously without an XFS
transaction or log intent; they are not crash-consistent yet.

## Supported subset

| Property | Accepted value |
|---|---|
| Superblock | XFS v5 (`sb_versionnum & 0xF == 5`), CRC enabled |
| Block size | 4096 bytes |
| Sector size | 512 bytes |
| Inode size | 512 bytes |
| Directory block size | `sb_dirblklog == 0` |
| Log | internal, `sb_logstart != 0` |
| Realtime device | none (`sb_rblocks == 0`) |
| `sb_features_ro_compat` | `FINOBT`, `RMAPBT`, `REFLINK`, `INOBTCNT` |
| `sb_features_incompat` | `FTYPE`, `SPINODES`, `META_UUID`, `BIGTIME`, `NREXT64` |

The driver rejects v4 filesystems, non-4K blocks, non-512 sectors/inodes,
external logs, realtime devices, metadir, parent pointers, exchangerange,
zoned RT, BORG directories, unknown feature bits, `NEEDSREPAIR`, free/hole
inodes, malformed btrees, bad CRCs, and a dirty log.  Rejection is fail-closed
and produces a single `[xfs]: mount failed: ...` line.

On AArch64, filesystem I/O is relative to the selected GPT partition and
cannot cross its end. USB replacement media stays offline to ordinary
requests during revalidation. The native transport drains outstanding I/O,
requires unchanged block size and capacity, and XFS checks the partition,
superblock, AG0, log and root before publishing the volume again. XFS handles
opened before removal must be reopened. Existing filesystems without a
revalidation callback are not automatically rebound to replacement media.

## On-disk details that matter

- All metadata integers are big-endian except CRC fields, which are
  little-endian CRC32C values stored as `~crc`.
- The AG headers are 512-byte sectors 1/2/3 of each allocation group.
- Inode number decode: `agno = ino >> (agblklog + inopblog)`,
  `agbno = (ino >> inopblog) & ((1 << agblklog) - 1)`, and offset
  `ino & (inopblock - 1)`.
- Inobt records cover 64 inodes, but `ir_startino` only has to be aligned to
  an inode block (8 inodes); records may start at offsets such as 32 inside an
  AG.  Sparse records use the low 16 bits of `ir_u` as a 4-inode hole mask.
- bmbt records are `{startoff, startblock, blockcount, unwritten}` packed into
  two big-endian 64-bit words.  Holes and delayed-allocation startblocks read
  as zeros; unwritten extents also read as zeros.
- Directory data addresses are byte offsets divided by eight.  The block
  format embeds its leaf entries immediately before the 8-byte block tail;
  leaf/node formats use the separate leaf and free spaces.
- The log verifier requires a clean unmount record with a matching UUID,
  physically consistent LSN and tail bounds, and no later sector-cycle
  evidence. It verifies the record CRC except for the initial unchecked
  bootstrap record emitted by `mkfs.xfs`. It does not replay the log.
- Long-format btree CRC lives at byte 64 of the block (the short-format CRC is
  at byte 52).  The v5 btree headers are 72 and 56 bytes respectively.

## Architecture

| File | Responsibility |
|---|---|
| `BaseHdr/Fs/XFS/xfs_format.h` | Packed on-disk structs, constants, endian/CRC accessors |
| `BaseHdr/Fs/XFS/xfs.h` | Mount/inode/cache state and driver API |
| `KernelAA64/Fs/XFS/xfs_crc32c.c` | Reflected CRC32C, verify/update, self-test |
| `xfs_buf.c` | 32-entry metadata cache plus 64 MiB direct-mapped file-data cache |
| `xfs_mount.c` | Superblock/AG validation, mount, VFS registration |
| `xfs_btree.c` | Short inobt and long bmbt validation and lookup |
| `xfs_inode.c` | Inode decode, CRC/identity checks, copy-out cache, inobt check |
| `xfs_dir.c` | Shortform/block/leaf/node lookup and readdir |
| `xfs_vfs.c` | Iterative path/symlink resolution, VFS callbacks, in-place writes |
| `xfs_write.c` | One-inode/one-block allocation, shortform create, counter updates |
| `xfs_log.c` | Internal-log clean/unmount scan |

### Write milestone

`XfsWrite` overwrites bytes inside an allocated, written extent. Full aligned
blocks go out in runs; partial blocks are read, modified and written back.
When a write grows the file, the inode's `di_size` and CRC are updated.
Local-format data forks are modified in the inode literal area by the same
path.  Extent writes do not allocate blocks.

`XfsCreateFile` currently supports a regular file in a shortform parent
(`di_format == XFS_DINODE_FMT_LOCAL`) on a filesystem with FINOBT, RMAPBT,
REFLINK, and INOBTCNT all clear.  The `--xfs-root` image intentionally enables
those optional btrees and its populated root directory is not shortform, so
creates under that root are expected to fail with `XFS_EINVAL`; the writable
create path is exercised by the `STRICT_MKFS` test fixtures.

It also fails closed when user, group, or project quota accounting is active,
because this milestone does not update dquots.  Those optional btrees need allocation
updates this milestone does not implement, so create fails closed when any is
enabled.  The supported path allocates the first free inode in AG0's inobt,
removes the first AG0 AGFL block from the free-list reserve, zeros that block,
writes a one-extent inode, adds the shortform entry, updates the
inobt/AGI/AGF/AGFL CRCs, and decrements `sb_ifree`/`sb_fdblocks`.  The
allocation is synchronous and unlogged: it changes metadata in place with no
LSN stamps, intent items, or log replay.  A subsequent `xfs_repair -n` is
clean, but a crash between these writes can leave a partially updated
filesystem.  In-place writes to an inode marked
`XFS_DIFLAG2_REFLINK` are also rejected rather than silently modifying shared
extents.

Still unsupported: extending beyond the allocated extent, writing a hole or
unwritten extent, allocating additional extents, creating directories,
removing/renaming names, truncating, log transactions, and crash consistency.
Those operations require the Month-2 allocator/transaction work below.  A
write to a QEMU `--disk-ro` device leaves the image unchanged and XFS reports
`[xfs]: write rejected: read-only filesystem` once per mount. A create on a
read-only device also fails without changing the image.

The metadata cache allocates one physical page per block because the
virtio-blk path converts one buffer to a physical address per request.  The
inode cache returns copies and never hands out cache pointers, so VFS close
paths do not need reference counts.  Lock order is inode cache first, then
metadata cache; there is no inverse path.

The file-data cache is a separate 16384-slot direct-mapped window of 4 KiB
pages (64 MiB per mounted filesystem).  Hits copy under `data_lock`; misses
read one block, swap it into the slot, and free the displaced page after the
lock is dropped.  Data writes invalidate the affected slot.  It is a clean
read cache, so it never needs writeback or log participation.

Sequential reads map runs by extent, copy any cached prefix, and send the
remaining contiguous blocks as one request without filling the file-data
cache. Virtio-blk can borrow the private kernel staging run for DMA instead
of allocating a second buffer and copying the data again. Callers still
copy across the userspace boundary with fault recovery. Metadata and other
buffers use driver-owned bounce pages. A failed reset keeps the DMA frames
pinned so the allocator cannot reuse them.

Virtio-blk honors the device's write-cache setting. On ARM64 XFS,
`_KeFileIoControl(fd, FILE_IOCTL_SYNC, NULL)` flushes completed writes on a
supported device and reports failure if the flush fails. This does not make
the unlogged XFS write paths crash-consistent.

### Sequential benchmark

On a Linux host, run the Ubuntu ARM64 versus Xeneva ARM64 comparison with:

```sh
python3 Tests/xfs/benchmark.py
```

Install Python 3, GNU Make, Clang/LLD and LLVM tools, QEMU AArch64 and
`qemu-img`, AArch64 UEFI firmware, `xorriso`, `mtools`, `dosfstools`, and
`xfsprogs` 6.17 or newer. The automatic Ubuntu image download also uses
`curl`. No host root or SSH is needed. Use `--ubuntu-image PATH` to reuse an
official Ubuntu 24.04 ARM64 cloud image and `--firmware PATH` if UEFI
firmware is not in a standard location.

The launcher builds the ARM64 Xeneva components, stages a minimal boot disk,
and boots both guests one at a time on the same QEMU machine. It checks
full-file readback and runs `xfs_repair -n` on each writable copy. The
comparison, sample timings, images, and serial logs are saved under
`~/.cache/xeneva-xfs` (or `$XDG_CACHE_HOME/xeneva-xfs`). Use `--output-dir`
to choose another filesystem with a few GiB free.

For a Xeneva-only run:

Run five 64 MiB reads and five in-place overwrites, issuing one synchronous
1 MiB request at a time. The Xeneva benchmark reads the ARM architectural
counter and reports device-flush time separately after each write pass.

```sh
XFS_BENCH_WRITE=1 XENEVA_DISK_CACHE=none Tests/xfs_test_all.sh
XFS_BENCH_WRITE=1 XENEVA_DISK_CACHE=writeback Tests/xfs_test_all.sh
```

On Linux, use 1 MiB `O_DIRECT` requests and `fdatasync` after each write pass
on a fresh copy of the same 512 MiB image. QEMU `cache=none` bypasses the
host page cache; both `none` and `writeback` can expose a volatile device
write cache. Compare the writes both with and without the final flush.

This measures sequential I/O to allocated data, not allocation, journaling,
crash recovery, or many-small-file workloads. QEMU TCG throughput varies
with host scheduling and does not predict native ARM storage performance.

`fsys->close` is the cache-cleanup hook used by `vdisk_attach`/`vdisk_detach`
(and by the FAT driver's wrapper).  XFS sets `FS_FLAG_FILE_SYSTEM |
FS_FLAG_DIRECTORY` and deliberately does not set
`FS_FLAG_FILE_SYSTEM_GENERAL`, avoiding the mmap file-cache path.

## VFS limits

- `AuVFSNode.filename` is 32 bytes; directory entries are truncated to 31
  bytes.
- `AuVFSNode.size/pos` are 32-bit; regular files larger than `UINT32_MAX` are
  rejected at open.
- `fileserv` rejects user paths of 128 bytes or more.  XFS symlink targets up
  to 1024 bytes are resolved internally, but the user-visible path must stay
  below the VFS limit.
- `AuVFSNode.first_block` is 32-bit; the current fixtures keep inode numbers
  below that.  A future VFS widening is required for filesystems whose inode
  numbers exceed `UINT32_MAX`.

## Tests

Host:

```sh
Tests/xfs/run_unit.sh
```

The unit test checks on-disk offsets, CRC32C (`"123456789"` ->
`0xE3069283`), bmbt packing, and directory-hash vectors.  It links the same
`xfs_crc32c.c` used by the kernel.

Fixtures are generated with `mkfs.xfs -p` (populate from a directory), so
they do not require root or loop mounts:

```sh
XFS_FIXTURES_DIR=/path/to/images python3 Tests/xfs/xfs_fixture.py
XFS_FIXTURES_DIR=/path/to/images python3 Tests/xfs/xfs_fixture.py --bench
XFS_FIXTURES_DIR=/path/to/images python3 Tests/xfs/xfs_fixture.py --write
XFS_FIXTURES_DIR=/path/to/images python3 Tests/xfs/stress.py
```

`Tests/xfs/run_qemu.sh` is the early one-image smoke path.  The full gate is:

```sh
XFS_FIXTURES_DIR=/path/to/images XFS_REUSE_FIXTURES=1 ./Tests/xfs_test_all.sh
XFS_FIXTURES_DIR=/path/to/images XFS_STRESS=1 ./Tests/xfs_test_all.sh
XFS_FIXTURES_DIR=/path/to/images XFS_WRITE=1 ./Tests/xfs_test_all.sh
XFS_FIXTURES_DIR=/path/to/images XFS_BENCH=1 ./Tests/xfs_test_all.sh
XFS_FIXTURES_DIR=/path/to/images XFS_BENCH_WRITE=1 ./Tests/xfs_test_all.sh
```

The gate builds the kernel, init, xfstest, and `virtblk.dll`; creates the
default/strict/multi-AG images and the negative copies; runs four QEMU boots;
and verifies that every image is byte-identical with `sha256sum` and
`xfs_repair -n` on the clean images.  `XENEVA_QEMU_SMP` defaults to 4.
`XFS_REQUIRE_ROOT=1` retains the explicit-root skip contract; the default
fixture path does not need root. `XFS_WRITE=1` adds the read-write boot:
cached-block overwrite, partial I/O, shortform file creation, device flush,
and `xfs_repair -n` after exit. `XFS_BENCH_WRITE=1` runs five sequential read
and five overwrite passes on a separate writable 512 MiB image, timing the
flush separately and running `xfs_repair -n` afterward. The benchmark defaults
to `cache=none`; set `XENEVA_DISK_CACHE=writeback` to measure host caching.

Expected negative lines include:

```
[xfs]: mount failed: superblock CRC mismatch
[xfs]: mount failed: unsupported version 4
[xfs]: mount failed: unsupported incompat features 0x80
[xfs]: mount failed: unsupported blocksize 2048
[xfs]: mount failed: log is dirty
[xfs]: mount failed: root inode CRC mismatch
[xfs]: mount failed: corrupt inobt block
[xfs]: corrupt directory block
[xfs]: write rejected: read-only filesystem
```

## Month-2 handoff

The one-block allocation milestone deliberately stops before general
allocation and transaction support.  The next write work is:

1. log replay/transactions, LSN stamping, and a dirty-log mount path;
2. general AGFL/bnobt/cntbt allocation and free (the current create removes
   only one AGFL block and does not touch the free-space btrees);
3. finobt/inobtcount maintenance and inode free;
4. SF/block/leaf/node directory add/remove and extent allocation;
5. fault injection at every metadata write, with `xfs_repair` clean after
   every simulated crash.

Reuse the Month-1 validators, CRC helpers, metadata cache, and inode
copy-out API rather than forking a second parser.
