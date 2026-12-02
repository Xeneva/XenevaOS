#!/usr/bin/env python3
"""Run the same sequential XFS workload on Ubuntu ARM64 and Xeneva ARM64."""

import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import re
import selectors
import shutil
import subprocess
import sys
import tempfile
from statistics import median
from time import monotonic

from benchmark_ubuntu import ubuntu_boot_args

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
MIB = 1024 * 1024
SIZE = 64 * MIB
SAMPLES = 5
MODES = ('none', 'writeback')
UBUNTU = 'noble-server-cloudimg-arm64.img'
CLOUD = 'https://cloud-images.ubuntu.com/noble/current/'


def require_tools(args):
    names = ['qemu-system-aarch64', 'xorriso', 'mkfs.vfat', 'mmd', 'mcopy',
             'mkfs.xfs', 'xfs_db', 'xfs_repair', 'cp']
    if not args.skip_build:
        names += ['make', 'clang', 'clang++', 'ld.lld', 'llvm-ar']
    if not args.ubuntu_image:
        names += ['curl']
    if args.cpus:
        names += ['taskset']
    missing = [name for name in names if not shutil.which(name)]
    if missing:
        raise RuntimeError('missing tools: ' + ', '.join(missing))
    qemu = shutil.which('qemu-system-aarch64')
    sibling = Path(qemu).with_name('qemu-img')
    qemu_img = str(sibling) if sibling.is_file() and os.access(sibling, os.X_OK) else shutil.which('qemu-img')
    if not qemu_img:
        raise RuntimeError('missing qemu-img')
    return qemu, qemu_img


def firmware_path(arg):
    candidates = (arg,) if arg else (
        Path('/usr/share/AAVMF/AAVMF_CODE.fd'),
        Path('/usr/share/qemu-efi-aarch64/QEMU_EFI.fd'),
        Path('/usr/share/edk2/aarch64/QEMU_EFI.fd'),
    )
    for candidate in candidates:
        if candidate.is_file():
            return candidate.resolve()
    raise RuntimeError('ARM64 UEFI firmware not found; pass --firmware PATH')


def fetch_ubuntu(work):
    index = subprocess.check_output(['curl', '-fsSL', CLOUD + 'SHA256SUMS'], text=True)
    digest = re.search(rf'^([0-9a-f]{{64}})\s+\*?{re.escape(UBUNTU)}$', index, re.M)
    if not digest:
        raise RuntimeError('Ubuntu SHA256SUMS does not list the ARM64 image')
    image = work / UBUNTU
    subprocess.run(['curl', '-fL', '-o', image, CLOUD + UBUNTU], check=True)
    with image.open('rb') as stream:
        sha = hashlib.sha256()
        for chunk in iter(lambda: stream.read(4 * MIB), b''):
            sha.update(chunk)
    if sha.hexdigest() != digest[1]:
        raise RuntimeError('Ubuntu image failed SHA256 verification')
    return image


def xeneva_boot_args(work, args):
    if not args.skip_build:
        steps = [('Libs/XEClib', 'llvm'), ('BootAA64', 'llvm'), ('KernelAA64', 'llvm'),
                 ('Process/Init', 'llvm'), ('Process/xfstest', 'llvm'), ('Drivers/virtioblk', 'all')]
        log_path = work / 'xeneva-build.log'
        with log_path.open('w') as log:
            for directory, target in steps:
                cmd = ['make', '-C', directory, '-j', str(args.jobs), 'ARCH=arm64',
                       'BOARD=qemu_virt', 'BLEED=0', 'STATIC_COMPONENTS=0', target]
                if subprocess.call(cmd, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT):
                    raise RuntimeError(f'Xeneva {directory} build failed; see {log_path}')

    efi = ROOT / 'BootAA64/Build/EFI/BOOT/BOOTAA64.efi'
    kernel = ROOT / 'KernelAA64/KernelAA64.exe'
    resources = {
        'init.exe': ROOT / 'Process/Init/init.exe',
        'xfstest.exe': ROOT / 'Process/xfstest/xfstest.exe',
        'virtblk.dll': ROOT / 'Drivers/virtioblk/virtblk.dll',
        'audrv.cnf': ROOT / 'Resources/resources/audrv.cnf',
    }
    for required in (efi, kernel, *resources.values()):
        if not required.is_file():
            raise RuntimeError(f'missing Xeneva boot input {required}; build without --skip-build')

    initrd = work / 'initrd.img'
    esp = work / 'xeneva-esp.img'
    for image, size in ((initrd, 64 * MIB), (esp, 128 * MIB)):
        with image.open('wb') as stream:
            stream.truncate(size)
        subprocess.run(['mkfs.vfat', '-F', '32', image], check=True, stdout=subprocess.DEVNULL)
    for name, source in resources.items():
        subprocess.run(['mcopy', '-i', initrd, source, f'::/{name}'], check=True)
    subprocess.run(['mmd', '-i', esp, '::/EFI', '::/EFI/BOOT', '::/EFI/XENEVA'], check=True)
    nomenu = work / 'NOMENU'
    nomenu.touch()
    for dest, source in (('EFI/BOOT/BOOTAA64.EFI', efi), ('EFI/XENEVA/xnkrnl.exe', kernel),
                         ('initrd2.img', initrd), ('NOMENU', nomenu)):
        subprocess.run(['mcopy', '-i', esp, source, f'::/{dest}'], check=True)
    return ['-drive', f'file={qemu_path(esp)},if=none,format=raw,id=boot',
            '-device', 'virtio-blk-pci,drive=boot,disable-legacy=on',
            '-device', 'ramfb', '-serial', 'null']


def qemu_path(path):
    # -drive accepts commas escaped by doubling them.
    return str(path).replace(',', ',,')


def bench_disks(work, guest, fixture):
    images = {mode: work / f'{guest}-{mode}.img' for mode in MODES}
    args = []
    for mode, image in images.items():
        subprocess.run(['cp', '--reflink=never', '--sparse=always', fixture, image], check=True)
        args += ['-drive', f'file={qemu_path(image)},if=none,format=raw,id=disk-{mode},cache={mode}',
                 '-device', f'virtio-blk-pci,drive=disk-{mode},disable-legacy=on,serial=xfsbench-{mode}']
    return args, images


def run_guest(cmd, log_path, deadline_seconds, done, progress):
    print(f'Booting {log_path.stem}; serial log: {log_path}', flush=True)
    with ExitStack() as stack:
        log = stack.enter_context(log_path.open('wb'))
        vm = stack.enter_context(subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT))
        ready = stack.enter_context(selectors.DefaultSelector())
        ready.register(vm.stdout, selectors.EVENT_READ)
        deadline = monotonic() + deadline_seconds
        pending = b''
        try:
            while True:
                remaining = deadline - monotonic()
                if remaining <= 0 or not ready.select(remaining):
                    raise RuntimeError(f'{log_path.stem} timed out; see {log_path}')
                chunk = os.read(vm.stdout.fileno(), 65536)
                if not chunk:
                    raise RuntimeError(f'{log_path.stem} exited before benchmark completion; see {log_path}')
                log.write(chunk)
                log.flush()
                lines = (pending + chunk).split(b'\n')
                pending = lines.pop()
                for line in lines:
                    line = line.decode(errors='replace').rstrip('\r')
                    if progress(line):
                        print(line, flush=True)
                    if done(line):
                        return
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()


def samples(items, label):
    if [int(row[0]) for row in items] != list(range(SAMPLES)):
        raise RuntimeError(f'{label}: expected {SAMPLES} ordered, complete samples')
    values = [int(row[1]) for row in items]
    if any(value <= 0 for value in values):
        raise RuntimeError(f'{label}: non-positive elapsed time')
    return values


def linux_samples(text):
    if not re.search(r'^LINUX_XFSBENCH_DONE rc=0$', text, re.M):
        raise RuntimeError('Ubuntu guest benchmark failed; see ubuntu.log')
    out = {}
    for mode in MODES:
        prefix = rf'^linux-bench mode={mode} op='
        suffix = rf' run=(\d+) bytes={SIZE} ns=(\d+)'
        reads = samples(re.findall(prefix + 'read' + suffix + '$', text, re.M), f'Ubuntu {mode} read')
        writes = re.findall(prefix + 'write' + suffix + r' sync_ns=(\d+)$', text, re.M)
        elapsed = samples(writes, f'Ubuntu {mode} write')
        out[mode] = (reads, elapsed, [int(row[2]) for row in writes])
    return out


def xeneva_samples(text):
    if '[xfstest] FAIL' in text or not re.search(r'\[xfstest\] SUMMARY 2 fixtures, \d+ ok, 0 failed', text):
        raise RuntimeError('Xeneva guest benchmark failed; see xeneva.log')
    fixtures = re.split(r'\[xfstest\] found fixture benchwrite at /([a-z])', text)
    if len(fixtures) != 5 or fixtures[1] >= fixtures[3]:
        raise RuntimeError('expected two XFS fixtures in disk attachment order')
    out = {}
    for mode, body in zip(MODES, fixtures[2::2]):
        suffix = rf' run (\d+) bytes {SIZE} us (\d+)'
        reads = samples(re.findall(r'\[xfsbench\]' + suffix, body), f'Xeneva {mode} read')
        writes = samples(re.findall(r'\[xfsbench-write\]' + suffix, body), f'Xeneva {mode} write')
        sync = samples(re.findall(r'\[xfsbench-sync\] run (\d+) us (\d+) rc 0', body), f'Xeneva {mode} sync')
        out[mode] = tuple([us * 1000 for us in values] for values in (reads, writes, sync))
    return out


def verify_images(work, guest, images):
    expect = b'\xa7' * MIB
    for mode, image in images.items():
        mapping = subprocess.check_output(
            ['xfs_db', '-r', '-c', 'sb 0', '-c', 'p agblocks', '-c', 'path /bench.bin', '-c', 'bmap', image],
            text=True)
        agblocks = re.search(r'^agblocks = (\d+)$', mapping, re.M)
        extents = re.findall(r'^data offset (\d+) startblock \d+ \((\d+)/(\d+)\) count (\d+) flag 0$', mapping, re.M)
        if not agblocks or not extents:
            raise RuntimeError(f'{image.name}: unexpected benchmark extent: {mapping.strip()}')
        block_size = 4096  # Xeneva requires 4 KiB XFS blocks.
        checked = 0
        with image.open('rb') as stream:
            for offset, ag, block, count in (map(int, extent) for extent in extents):
                if offset != checked:
                    raise RuntimeError(f'{image.name}: benchmark file has a hole')
                stream.seek((ag * int(agblocks[1]) + block) * block_size)
                remaining = count * block_size
                while remaining:
                    chunk = min(MIB, remaining)
                    if stream.read(chunk) != expect[:chunk]:
                        raise RuntimeError(f'{image.name}: offline readback mismatch')
                    remaining -= chunk
                checked += count
        if checked * block_size != SIZE:
            raise RuntimeError(f'{image.name}: unexpected benchmark file size')
        repair = work / f'{guest}-{mode}.repair.log'
        with repair.open('w') as log:
            if subprocess.call(['xfs_repair', '-n', image], stdout=log, stderr=subprocess.STDOUT):
                raise RuntimeError(f'{image.name}: xfs_repair -n failed; see {repair}')
        print(f'{guest} cache={mode}: full readback and xfs_repair -n passed', flush=True)


def report(work, linux, xeneva):
    lines = ['| QEMU host cache | Operation | Ubuntu (MiB/s) | Xeneva (MiB/s) | Xeneva / Ubuntu |',
             '|---|---|---:|---:|---:|']
    for mode in MODES:
        def rates(data):
            read, write, sync = data[mode]
            return [64e9 / median(elapsed) for elapsed in
                    (read, write, [w + s for w, s in zip(write, sync)])]

        for op, before, after in zip(('read', 'overwrite', 'overwrite + flush'), rates(linux), rates(xeneva)):
            lines.append(f'| `{mode}` | {op} | {before:.1f} | {after:.1f} | {after / before:.2f}× |')
    table = '\n'.join(lines) + '\n'
    (work / 'comparison.md').write_text(table)
    (work / 'samples.json').write_text(json.dumps({'ubuntu_ns': linux, 'xeneva_ns': xeneva}, indent=2) + '\n')
    print('\n' + table + f'Logs and per-pass timings: {work}', flush=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--ubuntu-image', type=Path, help='use an Ubuntu ARM64 cloud image instead of downloading one')
    cli.add_argument('--firmware', type=Path, help='override automatic ARM64 UEFI firmware detection')
    cache = Path(os.environ.get('XDG_CACHE_HOME') or Path.home() / '.cache') / 'xeneva-xfs'
    cli.add_argument('--output-dir', type=Path, default=cache,
                     help='parent directory for logs and disk copies (default: %(default)s)')
    cli.add_argument('--skip-build', action='store_true', help='use existing ARM64 Xeneva build artifacts')
    cli.add_argument('--jobs', type=int, default=min(8, os.cpu_count() or 1), help='parallel Xeneva build jobs')
    cli.add_argument('--timeout', type=int, default=450, help='per-guest boot and benchmark deadline in seconds')
    cli.add_argument('--cpus', help='optional taskset list applied equally to both QEMU processes')
    args = cli.parse_args()
    if args.jobs < 1 or args.timeout < 1:
        cli.error('--jobs and --timeout must be positive')
    qemu, qemu_img = require_tools(args)
    firmware = firmware_path(args.firmware)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='xfs-benchmark.', dir=args.output_dir.resolve()))
    print(f'Benchmark artifacts: {work}', flush=True)
    version = subprocess.check_output([qemu, '--version'], text=True).splitlines()[0]
    print(f'{version}; TCG, Cortex-A72, 4 vCPUs, 1 GiB; host CPUs: {args.cpus or "unrestricted"}', flush=True)
    command = ['taskset', '--cpu-list', args.cpus] if args.cpus else []
    command += [qemu, '-M', 'virt,gic-version=2,highmem=off,acpi=off', '-accel', 'tcg',
                '-cpu', 'cortex-a72', '-smp', '4', '-m', '1024', '-bios', str(firmware),
                '-display', 'none', '-serial', 'stdio', '-monitor', 'none', '-nic', 'none', '-no-reboot']
    xeneva_boot = xeneva_boot_args(work, args)
    fixture = subprocess.check_output([sys.executable, HERE / 'xfs_fixture.py', '--bench-write',
                                       '--dir', work], text=True).strip()
    linux_boot = ubuntu_boot_args(work, args.ubuntu_image.resolve(strict=True) if args.ubuntu_image else fetch_ubuntu(work), qemu_img)
    # Fresh image copies for both guests; never run VMs concurrently.
    results = {}
    for guest, boot in (('ubuntu', linux_boot), ('xeneva', xeneva_boot)):
        disks, images = bench_disks(work, guest, fixture)
        log = work / f'{guest}.log'
        if guest == 'ubuntu':
            done = lambda line: line.startswith('LINUX_XFSBENCH_DONE rc=')
            progress = lambda line: line.startswith(('linux-bench ', 'LINUX_XFSBENCH_DONE '))
        else:
            done = lambda line: '[xfstest] SUMMARY' in line
            progress = lambda line: any(marker in line for marker in ('[xfsbench', '[xfstest] FAIL', '[xfstest] SUMMARY'))
        run_guest(command + boot + disks, log, args.timeout, done, progress)
        parser = linux_samples if guest == 'ubuntu' else xeneva_samples
        results[guest] = parser(log.read_text(errors='replace'))
        verify_images(work, guest, images)
    report(work, results['ubuntu'], results['xeneva'])


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit(f'benchmark: {error}')
