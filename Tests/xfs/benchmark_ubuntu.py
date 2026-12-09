#!/usr/bin/env python3
"""Ubuntu ARM64 cloud-image command line and guest XFS benchmark seed.

The public entry point only prepares files owned by ``work``.  In particular,
``image`` is inspected read-only and is used as the backing file for a fresh
qcow2 overlay; it is never opened for writing.
"""

from __future__ import annotations

import base64
import json
from pathlib import Path
import subprocess
import textwrap


_GUEST_SCRIPT = r'''#!/usr/bin/env python3
"""Run the Linux-side XFS benchmark from a NoCloud guest."""

from __future__ import annotations

import mmap
import os
from pathlib import Path
import platform
import subprocess
import sys
import time

SERIALS = (("none", "xfsbench-none"), ("writeback", "xfsbench-writeback"))
BYTES = 64 * 1024 * 1024
REQUEST = 1 * 1024 * 1024
RUNS = 5
PAGE = mmap.PAGESIZE
MOUNT = Path("/mnt/xfsbench")
FILE_NAME = "bench.bin"
INITIAL = bytes(((i * 29 + 11) & 0xFF) for i in range(REQUEST))
WRITTEN = bytes([0xA7]) * REQUEST


def _open_console():
    try:
        return open("/dev/ttyAMA0", "w", buffering=1)
    except OSError:
        return sys.stdout


CONSOLE = _open_console()


def emit(line):
    CONSOLE.write(line + "\n")
    CONSOLE.flush()


def command(args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True)


def disk_for(serial):
    link = Path("/dev/disk/by-id") / ("virtio-" + serial)
    if not link.exists():
        raise RuntimeError("missing disk " + str(link))
    return link


def write_cache(serial):
    device = disk_for(serial).resolve().name
    queue = Path("/sys/class/block") / device / "queue/write_cache"
    try:
        value = queue.read_text().strip()
    except OSError as exc:
        value = "unavailable:" + str(exc)
    emit("linux-bench write-cache serial=%s value=%s" % (serial, value))
    return value


def check_file(path, expected):
    with path.open("rb", buffering=0) as source:
        remaining = BYTES
        while remaining:
            chunk = source.read(min(REQUEST, remaining))
            if len(chunk) != min(REQUEST, remaining):
                raise RuntimeError("short benchmark file")
            if chunk != expected:
                raise RuntimeError("benchmark pattern mismatch")
            remaining -= len(chunk)


def fill_buffer(buffer, pattern):
    # mmap starts page aligned.  Filling the complete mapping both prefaults
    # every page and gives O_DIRECT a fully initialized aligned request.
    view = memoryview(buffer)
    view[:] = pattern
    view.release()
    for offset in range(0, REQUEST, PAGE):
        buffer[offset] = buffer[offset]


def timed_read(fd, buffer):
    view = memoryview(buffer)
    start = time.perf_counter_ns()
    for offset in range(0, BYTES, REQUEST):
        count = os.preadv(fd, [view], offset)
        if count != REQUEST:
            raise RuntimeError("short O_DIRECT read")
    elapsed = time.perf_counter_ns() - start
    view.release()
    return elapsed


def timed_write(fd, buffer):
    view = memoryview(buffer)
    start = time.perf_counter_ns()
    for offset in range(0, BYTES, REQUEST):
        count = os.pwritev(fd, [view], offset)
        if count != REQUEST:
            raise RuntimeError("short O_DIRECT write")
    elapsed = time.perf_counter_ns() - start
    sync_start = time.perf_counter_ns()
    os.fdatasync(fd)
    sync_ns = time.perf_counter_ns() - sync_start
    view.release()
    return elapsed, sync_ns


def mount_disk(serial):
    MOUNT.mkdir(parents=True, exist_ok=True)
    command(["mount", "-t", "xfs", "-o", "nouuid", str(disk_for(serial)), str(MOUNT)])


def unmount_disk():
    command(["umount", str(MOUNT)])


def benchmark(mode, serial):
    write_cache(serial)
    mount_disk(serial)
    path = MOUNT / FILE_NAME
    fd = -1
    buffer = None
    try:
        flags = os.O_RDWR | os.O_DIRECT
        fd = os.open(path, flags)
        buffer = mmap.mmap(-1, REQUEST, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS,
                           prot=mmap.PROT_READ | mmap.PROT_WRITE)
        fill_buffer(buffer, INITIAL)
        for run in range(RUNS):
            elapsed = timed_read(fd, buffer)
            emit("linux-bench mode=%s op=read run=%d bytes=%d ns=%d" %
                 (mode, run, BYTES, elapsed))
        # Check all data outside the timed passes, without prewarming reads.
        check_file(path, INITIAL)
        fill_buffer(buffer, WRITTEN)
        for run in range(RUNS):
            elapsed, sync_ns = timed_write(fd, buffer)
            emit("linux-bench mode=%s op=write run=%d bytes=%d ns=%d sync_ns=%d" %
                 (mode, run, BYTES, elapsed, sync_ns))
        os.close(fd)
        fd = -1
        buffer.close()
        buffer = None
        # Verify the resulting contents without charging the timed operations.
        check_file(path, WRITTEN)
    finally:
        if fd >= 0:
            os.close(fd)
        if buffer is not None:
            buffer.close()
        cleanup_failed = sys.exc_info()[0] is not None
        try:
            unmount_disk()
        except Exception:
            # Preserve the original benchmark exception when cleanup is also
            # unsuccessful; report cleanup failure when the benchmark itself
            # succeeded.
            if not cleanup_failed:
                raise


def main():
    emit("linux-bench guest arch=%s kernel=%s" %
         (platform.machine(), platform.release()))
    for mode, serial in SERIALS:
        benchmark(mode, serial)


if __name__ == "__main__":
    rc = 0
    try:
        main()
    except Exception as exc:
        rc = 1
        emit("linux-bench error=%s" % str(exc).replace("\n", " "))
    emit("LINUX_XFSBENCH_DONE rc=%d" % rc)
    raise SystemExit(rc)
'''


def _run(*args: str) -> None:
    subprocess.run(list(args), check=True)


def _seed_files(work: Path) -> None:
    user_data = work / "user-data"
    meta_data = work / "meta-data"
    network_config = work / "network-config"
    user_payload = base64.b64encode(_GUEST_SCRIPT.encode("utf-8")).decode("ascii")
    user_data.write_text(
        "#cloud-config\n"
        "network:\n"
        "  config: disabled\n"
        "ssh_pwauth: false\n"
        "disable_root: true\n"
        "write_files:\n"
        "  - path: /opt/xfsbench_guest.py\n"
        "    owner: root:root\n"
        "    permissions: '0755'\n"
        "    encoding: b64\n"
        "    content: |\n"
        + textwrap.indent(user_payload, "      ")
        + "\n"
        "runcmd:\n"
        "  - [python3, /opt/xfsbench_guest.py]\n",
        encoding="utf-8",
    )
    meta_data.write_text(
        "instance-id: xfsbench-ubuntu-arm64\n"
        "local-hostname: xfsbench-ubuntu\n",
        encoding="utf-8",
    )
    network_config.write_text(
        "version: 2\n"
        "ethernets: {}\n",
        encoding="utf-8",
    )


def ubuntu_boot_args(work: Path, image: Path, qemu_img: str) -> list[str]:
    """Prepare an Ubuntu ARM64 root overlay and NoCloud seed.

    The returned arguments intentionally contain only the two modern
    ``virtio-blk-pci`` drives.  The caller owns machine, firmware, console,
    display, network, and benchmark-fixture arguments.
    """
    work = Path(work)
    image = Path(image)
    work.mkdir(parents=True, exist_ok=True)
    if not image.is_file():
        raise FileNotFoundError(image)

    info = subprocess.run(
        [qemu_img, "info", "--output=json", str(image)],
        check=True,
        stdout=subprocess.PIPE,
        text=True,
    )
    details = json.loads(info.stdout)
    source_format = details.get("format")
    if not isinstance(source_format, str) or not source_format:
        raise RuntimeError("qemu-img info did not report an image format")

    overlay = work / "ubuntu-overlay.qcow2"
    seed = work / "ubuntu-seed.iso"

    _run(qemu_img, "create", "-f", "qcow2", "-F", source_format,
         "-b", str(image.resolve()), str(overlay))
    _seed_files(work)
    _run(
        "xorriso", "-as", "mkisofs", "-output", str(seed),
        "-volid", "CIDATA", "-joliet", "-rock",
        str(work / "user-data"),
        str(work / "meta-data"),
        str(work / "network-config"),
    )

    return [
        "-drive",
        "if=none,id=ubuntu-root,format=qcow2,file=" + str(overlay).replace(",", ",,"),
        "-device",
        "virtio-blk-pci,drive=ubuntu-root,serial=xfsbench-ubuntu,"
        "bootindex=1,disable-legacy=on",
        "-drive",
        "if=none,id=ubuntu-seed,format=raw,readonly=on,file=" + str(seed).replace(",", ",,"),
        "-device",
        "virtio-blk-pci,drive=ubuntu-seed,serial=xfsbench-seed,"
        "bootindex=2,disable-legacy=on",
    ]


__all__ = ["ubuntu_boot_args"]


if __name__ == "__main__":
    raise SystemExit("import ubuntu_boot_args from this module")
