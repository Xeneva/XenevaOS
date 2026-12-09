#!/usr/bin/env python3
"""HTTP req/s: the same C server on XenevaOS and Alpine Linux ARM64.

Both guests boot under QEMU TCG and run the same static source.  In each
guest one process opens CONNS loopback TCP connections, pipelines 32 HTTP/1.1
GETs per connection, and counts complete responses over the timed window.
The comparison therefore measures the guest TCP stack, poll() path and HTTP
parsing, not two different client programs.

Rounds alternate guest order.  The reported number is the median of the
per-boot req/s values, so one noisy boot cannot move the result.

Example:

    python3 Tests/httpbench/httpbench.py --rounds 3 --seconds 5 --conns 4
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time
import urllib.request
from datetime import datetime
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BUILD = HERE / "build"
RESULTS = HERE / "results"

XENEVA_EXE = BUILD / "httpsrv.exe"
LINUX_EXE = BUILD / "httpsrv-linux-aarch64"
TERM_INIT = BUILD / "init-term.exe"

ALPINE_NAME = "alpine-virt-3.22.2-aarch64.iso"
ALPINE_URL = ("https://dl-cdn.alpinelinux.org/alpine/v3.22/releases/"
              "aarch64/" + ALPINE_NAME)
ALPINE_SHA256 = "096a0ce0d9cf3489d5d284d4e3c55c499727318b11da41f9de726d0f2e11b50c"
ALPINE_LOCAL = HERE / "alpine-virt-aarch64.iso"

XENEVA_MARK = b"HTTPSRV done"
REQPS_RE = re.compile(r"reqps=(\d+)")
TERM_MARK = b"skipping compositor"

XENEVA_QEMU = [
    "-M", "virt,gic-version=2,highmem=off,acpi=off",
    "-accel", "tcg",
    "-cpu", "cortex-a72",
    "-smp", "1",
    "-m", "1024",
    "-display", "none",
    "-serial", "stdio",
    "-monitor", "none",
    "-nic", "none",
    "-no-reboot",
]

ALPINE_QEMU = [
    "-machine", "virt,gic-version=2,highmem=off",
    "-cpu", "cortex-a72",
    "-m", "1024M",
    "-smp", "1",
    "-nographic",
    "-no-reboot",
    "-netdev",
    "user,id=net0,ipv4=on,net=10.0.2.0/24,host=10.0.2.2,"
    "dhcpstart=10.0.2.15,dns=10.0.2.3,ipv6=on,"
    "ipv6-net=fec0::/64,ipv6-host=fec0::2",
    "-device", "virtio-net-pci,netdev=net0",
]


def log(message: str = "") -> None:
    print(message, flush=True)


def _run(cmd: list[str], *, cwd: Path = ROOT, log_path: Path | None = None) -> None:
    if log_path is not None:
        with log_path.open("a") as stream:
            subprocess.run(cmd, cwd=cwd, check=True, stdout=stream,
                           stderr=subprocess.STDOUT)
    else:
        subprocess.run(cmd, cwd=cwd, check=True)


def _have(name: str) -> bool:
    return shutil.which(name) is not None


def require_tools(need_xeneva: bool, need_linux: bool) -> str:
    names = ["qemu-system-aarch64"]
    if need_xeneva:
        names += ["make", "clang", "clang++", "ld.lld", "mkfs.vfat",
                  "mmd", "mcopy"]
    if need_linux:
        try:
            import pexpect  # noqa: F401
        except ImportError as exc:
            raise RuntimeError("missing python package: pexpect") from exc
    missing = [name for name in names if not _have(name)]
    if missing:
        raise RuntimeError("missing tools: " + ", ".join(missing))
    return shutil.which("qemu-system-aarch64")


def firmware_path(arg: Path | None) -> Path:
    candidates = [arg] if arg else [
        Path("/usr/share/AAVMF/AAVMF_CODE.fd"),
        Path("/usr/share/qemu-efi-aarch64/QEMU_EFI.fd"),
        Path("/usr/share/edk2/aarch64/QEMU_EFI.fd"),
    ]
    for candidate in candidates:
        if candidate and candidate.is_file():
            return candidate.resolve()
    raise RuntimeError("ARM64 UEFI firmware not found; pass --firmware")


def find_alpine_iso(arg: Path | None, *, yes: bool) -> Path:
    candidates = []
    if arg:
        candidates.append(arg)
    env = os.environ.get("NETBENCH_ISO")
    if env:
        candidates.append(Path(env))
    candidates += [ALPINE_LOCAL, ROOT / "Tests/netbench/alpine-virt-aarch64.iso"]
    for candidate in candidates:
        if candidate and candidate.is_file():
            return candidate.resolve()
    if not yes:
        raise RuntimeError(
            "Alpine ISO not found.\n"
            f"  Download it once (~77 MiB): {ALPINE_URL}\n"
            f"  or pass --alpine-iso PATH, set NETBENCH_ISO, or use --yes."
        )
    log(f"downloading {ALPINE_NAME} (~77 MiB)")
    dest = ALPINE_LOCAL
    part = dest.with_suffix(".part")
    digest = hashlib.sha256()
    try:
        request = urllib.request.Request(ALPINE_URL,
                                         headers={"User-Agent": "httpbench/1.0"})
        with urllib.request.urlopen(request) as response, part.open("wb") as fh:
            total = int(response.headers.get("Content-Length") or 0)
            done = 0
            while True:
                chunk = response.read(256 * 1024)
                if not chunk:
                    break
                fh.write(chunk)
                digest.update(chunk)
                done += len(chunk)
                if total and done % (8 * 1024 * 1024) < 256 * 1024:
                    log(f"  {done * 100 // total:3d}%  "
                        f"{done / (1024 * 1024):6.1f} MiB")
        if digest.hexdigest() != ALPINE_SHA256:
            raise RuntimeError("Alpine ISO checksum mismatch")
        part.replace(dest)
    except BaseException:
        part.unlink(missing_ok=True)
        raise
    return dest.resolve()


def build_term_init() -> None:
    """Compile the TERM init out-of-tree, without touching Process/Init."""
    if TERM_INIT.is_file() and TERM_MARK in TERM_INIT.read_bytes():
        newest = max(
            (path.stat().st_mtime for path in
             list((ROOT / "Process/Init").glob("*.cpp")) +
             list((ROOT / "Process/Init").glob("*.s"))),
            default=0,
        )
        if TERM_INIT.stat().st_mtime >= newest:
            return
    obj = BUILD / "init-term"
    obj.mkdir(parents=True, exist_ok=True)
    target = "--target=aarch64-unknown-windows"
    flags = [
        "clang++", target, "-Wall", "-Wextra", "-ffreestanding",
        "-fno-stack-protector", "-fno-stack-check", "-fno-strict-aliasing",
        "-O2", "-DARCH_ARM64", "-D__TARGET_BOARD_QEMU_VIRT__",
        "-D_USE_DLMALLOC", "-D__STDC_LIMIT_MACROS", "-D__XENEVA_TERM__",
        f"-I{ROOT / 'Libs/XEClib/includes'}",
        f"-I{ROOT / 'Libs/XEClib/includes/c++'}",
        f"-I{ROOT / 'BaseHdr'}",
    ]
    log("building TERM init (out of tree)")
    for source, out in (("_init.cpp", "init.o"), ("splash.cpp", "splash.o")):
        subprocess.run(flags + ["-c", str(ROOT / "Process/Init" / source),
                                "-o", str(obj / out)], check=True)
    subprocess.run(
        ["clang", target, "-ffreestanding", "-fno-stack-protector",
         "-fno-stack-check", "-O2", "-DARCH_ARM64",
         "-D__TARGET_BOARD_QEMU_VIRT__", "-D_USE_DLMALLOC",
         "-D__STDC_LIMIT_MACROS", "-D__XENEVA_TERM__",
         f"-I{ROOT / 'Libs/XEClib/includes'}", f"-I{ROOT / 'BaseHdr'}",
         "-c", str(ROOT / "Process/Init/crt0arm64.s"),
         "-o", str(obj / "crt0.o")],
        check=True,
    )
    subprocess.run(
        ["clang++", target, "-fuse-ld=lld", "-nostdlib",
         "-Wl,-entry:_aumain", "-Wl,-base:0x600000000",
         "-Wl,-subsystem:native",
         str(obj / "init.o"), str(obj / "splash.o"), str(obj / "crt0.o"),
         str(ROOT / "Libs/XEClib/libXEClib.a"), "-o", str(TERM_INIT)],
        check=True,
    )
    if TERM_MARK not in TERM_INIT.read_bytes():
        raise RuntimeError("TERM init build did not produce the TERM marker")


def build(args) -> None:
    BUILD.mkdir(parents=True, exist_ok=True)
    if not args.skip_build:
        log_path = BUILD / "build.log"
        if not args.skip_xeneva:
            for path, cmd in (
                (ROOT / "Libs/XEClib/libXEClib.a",
                 ["make", "-C", "Libs/XEClib", "llvm"]),
                (ROOT / "BootAA64/Build/EFI/BOOT/BOOTAA64.efi",
                 ["make", "-C", "BootAA64", "llvm"]),
                (ROOT / "KernelAA64/KernelAA64.exe",
                 ["make", "-C", "KernelAA64", "-j", str(args.jobs),
                  "BLEED=0", "GPUSRV=0", "SOAK=0", "DEBUG_ALLOC=0",
                  "STATIC_COMPONENTS=0", "llvm"]),
            ):
                if not path.is_file():
                    log(f"building {path.name}")
                    _run(cmd, log_path=log_path)
            virtblk = ROOT / "Drivers/virtioblk/virtblk.dll"
            if not virtblk.is_file():
                log("building virtio-blk driver")
                _run(["make", "-C", "Drivers/virtioblk"], log_path=log_path)
        targets = ["host"]
        if not args.skip_linux:
            targets.append("linux-guest")
        if not args.skip_xeneva:
            targets.append("xeneva")
        log("building httpsrv (" + ", ".join(targets) + ")")
        _run(["make", "-C", str(HERE)] + targets)
    needed = []
    if not args.skip_linux:
        needed.append(LINUX_EXE)
    if not args.skip_xeneva:
        needed.append(XENEVA_EXE)
    for binary in needed:
        if not binary.is_file():
            raise RuntimeError(f"missing benchmark binary {binary}")
    if not args.skip_xeneva:
        build_term_init()
        for required in (TERM_INIT,
                         ROOT / "BootAA64/Build/EFI/BOOT/BOOTAA64.efi",
                         ROOT / "KernelAA64/KernelAA64.exe",
                         ROOT / "Libs/XEClib/libXEClib.a"):
            if not required.is_file():
                raise RuntimeError(
                    f"missing Xeneva artifact {required}; build the tree first")


def _mkfs_fat(image: Path, size_mib: int) -> None:
    with image.open("wb") as stream:
        stream.truncate(size_mib * 1024 * 1024)
    subprocess.run(["mkfs.vfat", "-F", "32", str(image)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def _mcopy(src: Path, image: Path, dest: str) -> None:
    subprocess.run(["mcopy", "-o", "-i", str(image), str(src), dest],
                   check=True)


def prepare_xeneva(work: Path, seconds: int, conns: int,
                    port: int) -> list[str]:
    initrd = work / "initrd.img"
    esp = work / "esp.img"
    disk0 = work / "disk-none.img"
    disk1 = work / "disk-writeback.img"
    _mkfs_fat(initrd, 64)
    _mcopy(TERM_INIT, initrd, "::/init.exe")
    _mcopy(XENEVA_EXE, initrd, "::/httpsrv.exe")
    for extra, dest in ((ROOT / "Resources/resources/audrv.cnf", "::/audrv.cnf"),
                        (ROOT / "Drivers/virtioblk/virtblk.dll", "::/virtblk.dll")):
        if extra.is_file():
            _mcopy(extra, initrd, dest)
    shell = work / "shell.cnf"
    shell.write_text(f"httpsrv --self {port} {seconds} {conns}\n",
                     encoding="utf-8")
    _mcopy(shell, initrd, "::/shell.cnf")
    _mkfs_fat(esp, 128)
    subprocess.run(["mmd", "-i", str(esp), "::/EFI", "::/EFI/BOOT",
                    "::/EFI/XENEVA"], check=True)
    _mcopy(ROOT / "BootAA64/Build/EFI/BOOT/BOOTAA64.efi", esp,
           "::/EFI/BOOT/BOOTAA64.EFI")
    _mcopy(ROOT / "KernelAA64/KernelAA64.exe", esp, "::/EFI/XENEVA/xnkrnl.exe")
    _mcopy(initrd, esp, "::/initrd2.img")
    nomenu = work / "NOMENU"
    nomenu.touch()
    _mcopy(nomenu, esp, "::/NOMENU")
    for disk in (disk0, disk1):
        _mkfs_fat(disk, 64)
    return [
        "-drive", f"file={esp},if=none,format=raw,id=boot",
        "-device", "virtio-blk-pci,drive=boot,disable-legacy=on",
        "-device", "ramfb", "-serial", "null",
        "-drive", f"file={disk0},if=none,format=raw,id=disk-none,cache=none",
        "-device", "virtio-blk-pci,drive=disk-none,disable-legacy=on,"
                   "serial=httpbench-none",
        "-drive", f"file={disk1},if=none,format=raw,id=disk-writeback,"
                  "cache=writeback",
        "-device", "virtio-blk-pci,drive=disk-writeback,disable-legacy=on,"
                   "serial=httpbench-writeback",
    ]


def run_qemu(argv: list[str], log_path: Path, timeout: int,
             markers: tuple[bytes, ...]) -> str:
    """Run QEMU until a marker appears, it exits, or the deadline expires."""
    log_path.parent.mkdir(parents=True, exist_ok=True)
    found = False
    with log_path.open("wb") as stream:
        proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        import selectors

        selector = selectors.DefaultSelector()
        selector.register(proc.stdout, selectors.EVENT_READ)
        deadline = time.monotonic() + timeout
        pending = b""
        reason = "timeout"
        try:
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    reason = "timeout"
                    break
                if not selector.select(min(remaining, 0.5)):
                    if proc.poll() is not None:
                        reason = "exited"
                        break
                    continue
                chunk = os.read(proc.stdout.fileno(), 65536)
                if not chunk:
                    reason = "exited"
                    break
                stream.write(chunk)
                stream.flush()
                merged = pending + chunk
                if any(marker in merged for marker in markers):
                    found = True
                    reason = "marker"
                    break
                pending = merged[-64:]
        finally:
            selector.close()
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
    return reason if not found else "marker"


def parse_reqps(log_path: Path) -> int:
    text = log_path.read_text(encoding="utf-8", errors="replace")
    match = REQPS_RE.search(text)
    if not match:
        raise RuntimeError(f"no HTTPSRV reqps line in {log_path}")
    return int(match.group(1))


def run_xeneva(args, drives: list[str], work: Path, round_no: int,
               timeout: int) -> int:
    log_path = work / f"xeneva-r{round_no}.log"
    argv = [args.qemu] + XENEVA_QEMU + ["-bios", str(args.firmware)] + drives
    log(f"  xeneva boot {round_no}: {log_path.name}")
    reason = run_qemu(argv, log_path, timeout, (XENEVA_MARK,))
    reqps = parse_reqps(log_path)
    if reason != "marker":
        log(f"  xeneva boot {round_no}: {reason}, parsed req/s {reqps}")
    return reqps


def start_http_server(directory: Path, work: Path) -> tuple[subprocess.Popen, int, Path]:
    with socket.socket() as probe:
        probe.bind(("", 0))
        port = probe.getsockname()[1]
    log_path = work / "host-http.log"
    stream = log_path.open("w")
    proc = subprocess.Popen(
        [sys.executable, "-u", "-m", "http.server", str(port),
         "--bind", "0.0.0.0", "--directory", str(directory)],
        stdout=stream, stderr=subprocess.STDOUT,
    )
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"host HTTP server exited; see {log_path}")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return proc, port, stream
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"host HTTP server did not start; see {log_path}")


def run_alpine(args, iso: Path, work: Path, round_no: int, http_port: int,
               timeout: int) -> int:
    sys.path.insert(0, str(ROOT / "Tests/netbench"))
    import linux_guest

    log_path = work / f"alpine-r{round_no}.log"
    argv = ([args.qemu] + ALPINE_QEMU + ["-bios", str(args.firmware),
                                         "-cdrom", str(iso)])
    guest = None
    log(f"  alpine boot {round_no}: {log_path.name}")
    try:
        guest = linux_guest.Guest(argv, log_path, timeout)
        guest.wait_login()
        guest.run("ip link set lo up; ip link set eth0 up", 60, check=True)
        guest.run("udhcpc -i eth0", 90)
        guest.run(
            f"wget -q -O /tmp/httpsrv http://10.0.2.2:{http_port}/"
            f"{LINUX_EXE.name}", timeout=120, check=True)
        guest.run("chmod +x /tmp/httpsrv", 30, check=True)
        out = guest.run(
            f"/tmp/httpsrv --self {args.port} {args.seconds} {args.conns}",
            timeout=max(60, args.seconds + 60), check=True)
        match = REQPS_RE.search(out)
        if not match:
            raise RuntimeError(f"no reqps in Alpine output: {out!r}")
        return int(match.group(1))
    finally:
        if guest is not None:
            try:
                guest.send("poweroff -f")
            except Exception:
                pass
            guest.close()


def median_of_rounds(values: list[int]) -> int:
    return int(statistics.median(values)) if values else 0


def write_artifacts(work: Path, report: dict) -> None:
    stamp = report["timestamp"].replace(":", "").replace("-", "")
    (work / f"httpbench-{stamp}.json").write_text(
        json.dumps(report, indent=2) + "\n", encoding="utf-8")
    with (work / f"httpbench-{stamp}-samples.csv").open(
            "w", newline="", encoding="utf-8") as stream:
        import csv

        writer = csv.writer(stream)
        writer.writerow(["guest", "round", "reqps"])
        for guest, values in report["rounds"].items():
            for index, value in enumerate(values, 1):
                writer.writerow([guest, index, value])
    log(f"artifacts: {work}")


def report_table(report: dict) -> str:
    rounds = report["config"]["rounds"]
    guests = [name for name in ("xeneva", "alpine")
              if name in report["rounds"]]
    header = ["guest"] + [f"round {i}" for i in range(1, rounds + 1)] + ["median"]
    rows = [header]
    for guest in guests:
        values = report["rounds"][guest]
        rows.append([guest] + [str(v) for v in values] +
                    [str(median_of_rounds(values))])
    widths = [max(len(row[i]) for row in rows) for i in range(len(header))]
    lines = []
    for index, row in enumerate(rows):
        lines.append("  ".join(cell.ljust(widths[i])
                               for i, cell in enumerate(row)))
        if index == 0:
            lines.append("  ".join("-" * width for width in widths))
    if "xeneva" in report["rounds"] and "alpine" in report["rounds"]:
        x = median_of_rounds(report["rounds"]["xeneva"])
        a = median_of_rounds(report["rounds"]["alpine"])
        if a:
            lines.append("")
            lines.append(f"Xeneva / Alpine: {x / a:.2f}x "
                         f"({(x - a) / a * 100:+.1f}% requests/sec)")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--seconds", type=int, default=5)
    parser.add_argument("--conns", type=int, default=4)
    parser.add_argument("--port", type=int, default=8080,
                        help="guest TCP port (loopback)")
    parser.add_argument("--timeout", type=int, default=180,
                        help="per-boot deadline in seconds")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--skip-xeneva", action="store_true")
    parser.add_argument("--skip-linux", action="store_true")
    parser.add_argument("--alpine-iso", type=Path)
    parser.add_argument("-y", "--yes", action="store_true",
                        help="download the Alpine ISO without prompting")
    parser.add_argument("--firmware", type=Path)
    parser.add_argument("--output-dir", type=Path, default=RESULTS)
    parser.add_argument("--no-artifacts", action="store_true")
    args = parser.parse_args(argv)
    if args.rounds < 1 or args.seconds < 1 or args.conns < 1:
        parser.error("--rounds, --seconds and --conns must be positive")
    if args.skip_xeneva and args.skip_linux:
        parser.error("both guests are skipped")

    args.qemu = require_tools(need_xeneva=not args.skip_xeneva,
                              need_linux=not args.skip_linux)
    args.firmware = firmware_path(args.firmware)
    iso = None if args.skip_linux else find_alpine_iso(args.alpine_iso,
                                                       yes=args.yes)
    build(args)

    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="httpbench.", dir=args.output_dir))
    log(f"benchmark artifacts: {work}")

    xeneva_drives = None
    if not args.skip_xeneva:
        xeneva_work = work / "xeneva"
        xeneva_work.mkdir(parents=True, exist_ok=True)
        xeneva_drives = prepare_xeneva(
            xeneva_work, args.seconds, args.conns, args.port)
        log("xeneva image ready")

    http_server = None
    http_stream = None
    http_port = None
    rounds: dict[str, list[int]] = {}
    if not args.skip_xeneva:
        rounds["xeneva"] = []
    if not args.skip_linux:
        rounds["alpine"] = []
    try:
        if not args.skip_linux:
            http_server, http_port, http_stream = start_http_server(BUILD, work)
            log(f"host HTTP server: 10.0.2.2:{http_port}")
        for index in range(1, args.rounds + 1):
            order = ["xeneva", "alpine"] if index % 2 else ["alpine", "xeneva"]
            log(f"round {index}/{args.rounds}")
            for guest in order:
                if guest == "xeneva" and not args.skip_xeneva:
                    reqps = run_xeneva(args, xeneva_drives, work, index,
                                       args.timeout)
                    rounds["xeneva"].append(reqps)
                    log(f"  xeneva: {reqps} req/s")
                elif guest == "alpine" and not args.skip_linux:
                    reqps = run_alpine(args, iso, work, index, http_port,
                                       args.timeout)
                    rounds["alpine"].append(reqps)
                    log(f"  alpine: {reqps} req/s")
    finally:
        if http_server is not None:
            http_server.terminate()
            try:
                http_server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                http_server.kill()
        if http_stream is not None:
            http_stream.close()

    timestamp = datetime.now().isoformat(timespec="seconds")
    report = {
        "timestamp": timestamp,
        "config": {
            "rounds": args.rounds,
            "seconds": args.seconds,
            "conns": args.conns,
            "port": args.port,
            "xeneva_machine": " ".join(XENEVA_QEMU),
            "alpine_machine": " ".join(ALPINE_QEMU),
            "firmware": str(args.firmware),
            "qemu": subprocess.check_output([args.qemu, "--version"],
                                            text=True).splitlines()[0],
            "host": os.uname().machine,
        },
        "rounds": rounds,
        "median": {name: median_of_rounds(values)
                   for name, values in rounds.items()},
        "logs": str(work),
    }
    log("")
    log(report_table(report))
    if not args.no_artifacts:
        write_artifacts(work, report)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"httpbench: {error}")
