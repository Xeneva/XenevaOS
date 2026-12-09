# httpbench — HTTP req/s on XenevaOS vs Alpine Linux ARM64

One command boots both guests under QEMU TCG and runs the **same C HTTP
server** in each. In each guest one process opens loopback connections,
pipelines 32 HTTP/1.1 GETs per connection, and counts completed responses
over a fixed window. The comparison therefore measures the guest TCP stack,
`poll()` path and HTTP parsing, not two different client programs.

## Layout

| File | Purpose |
|---|---|
| `httpsrv.c` | HTTP/1.1 keep-alive server, client-only mode, and combined loopback req/s self-bench; one source for XenevaOS and ARM64 Linux |
| `Makefile` | `host`, `linux-guest` (static aarch64) and `xeneva` (PE) builds |
| `httpbench.py` | Builds, boots both guests, alternates rounds, parses req/s, writes the table and JSON/CSV |

## Prerequisites

```bash
# Debian/Ubuntu package names; adjust for your distribution
sudo apt install qemu-system-arm qemu-efi-aarch64 mtools gcc-aarch64-linux-gnu
python3 -m pip install --user pexpect
```

- ARM64 UEFI firmware, auto-detected from `/usr/share/AAVMF/`,
  `/usr/share/qemu-efi-aarch64/` or `/usr/share/edk2/aarch64/`; override
  with `--firmware PATH`.
- The Alpine control ISO (3.22.2 aarch64, ~77 MiB). Lookup order:
  1. `--alpine-iso PATH`
  2. `$NETBENCH_ISO`
  3. `Tests/httpbench/alpine-virt-aarch64.iso`
  4. `Tests/netbench/alpine-virt-aarch64.iso`
  5. download to item 3 when `-y`/`--yes` is passed

  ```bash
  python3 Tests/httpbench/httpbench.py --yes --rounds 3
  ```

  The download is SHA-256 verified. The ISO is covered by the repository's
  `*.iso` ignore rule.
- XenevaOS ARM64 artifacts: `BootAA64/Build/EFI/BOOT/BOOTAA64.efi`,
  `KernelAA64/KernelAA64.exe` and `Libs/XEClib/libXEClib.a`. The harness
  builds missing XEClib/BootAA64/KernelAA64 pieces when `--skip-build` is
  not passed. The guest init is compiled out of tree with
  `-D__XENEVA_TERM__` so `/shell.cnf` is honored; `Process/Init` is not
  modified.

## Usage

```bash
# canonical: 3 interleaved rounds, 5 s per boot, 4 connections
python3 Tests/httpbench/httpbench.py --rounds 3 --seconds 5 --conns 4

# one guest only
python3 Tests/httpbench/httpbench.py --rounds 3 --skip-xeneva
python3 Tests/httpbench/httpbench.py --rounds 3 --skip-linux

# reuse existing builds
python3 Tests/httpbench/httpbench.py --skip-build --rounds 1 --seconds 3

# standalone binaries without booting a guest
make -C Tests/httpbench host linux-guest xeneva
```

No host port is forwarded into a guest. The host runs a short-lived HTTP
server on a free port only to transfer the Linux probe into the Alpine
guest. The Xeneva boot attaches two empty virtio-blk disks because the
current kernel's virtio-blk probe faults without a data disk after the boot
ESP.

## What each boot does

- QEMU `virt,gic-version=2,highmem=off`, `cortex-a72`, 1 vCPU,
  1024 MiB, TCG. The server is single-threaded, so one vCPU keeps the
  measurement free of TCG vCPU-thread contention.
- XenevaOS: no NIC. A 64 MiB FAT initrd contains the TERM init,
  `httpsrv.exe`, the driver config and `virtio-blk`; a 128 MiB ESP contains
  the kernel and initrd. `/shell.cnf` runs
  `httpsrv --self 8080 SECONDS CONNS`.
- Alpine: the netbench control VM (1 vCPU, user-mode networking,
  `virtio-net-pci`).
  The guest logs in on the serial console, fetches
  `httpsrv-linux-aarch64` from `10.0.2.2`, and runs the same
  `httpsrv --self 8080 SECONDS CONNS`.
- Both run one process and one thread, with static buffers only. The
  measurement is socket syscalls, loopback TCP, `poll()` and the fixed
  HTTP response.

## Output

```
guest     round 1  round 2  round 3  median
--------  -------  -------  -------  ------
xeneva    ...      ...      ...      ...
alpine    ...      ...      ...      ...

Xeneva / Alpine: 1.23x (+23.4% requests/sec)
```

Artifacts go to `Tests/httpbench/results/httpbench.<random>/`:

```text
xeneva-r<N>.log / alpine-r<N>.log   serial logs
host-http.log                       probe transfer server
httpbench-<stamp>.json              config, round values, medians, QEMU version
httpbench-<stamp>-samples.csv       one row per guest/round
```

The harness terminates a guest as soon as its `HTTPSRV self-bench` line is
seen; the init/shell that launched it may still be running.

## Interpretation

- QEMU TCG on a shared x86-64 host is not native ARM performance. Compare
  the two guests from the same run, not against published server numbers.
- The reported value is the median of per-boot values. Each boot is a cold
  process on an already-booted kernel, so page-cache and scheduler warm-up
  differences are visible.
- The server is deliberately minimal: one event loop, keep-alive, 32-deep
  pipelining, a constant 13-byte body. It is a stack benchmark, not a proxy
  for TLS, file serving or thread-per-connection designs.
- Alpine's musl/linux-lts stack is not Ubuntu's glibc stack. The control is
  the same kernel/boot path used by `Tests/netbench`, so the throughput and
  req/s numbers come from the same Linux environment.
