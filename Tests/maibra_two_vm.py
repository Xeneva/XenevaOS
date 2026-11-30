#!/usr/bin/env python3
"""Maibra between two machines: two QEMU virt VMs, each with its own maibrad,
DeodhaiXR and apps, talking TCP through the host.

usage: maibra_two_vm.py --log-a LOG_A --qmp-a SOCK_A --work DIR [--timeout SEC] [--keep 1] [--rounds N]

VM "alpha" is started by build_and_run_qemu.sh (it builds the image); this
script then starts VM "beta" from alpha's own command line, with a copy of
alpha's disk whose /maibra.cnf and /mbrdemo.cnf are rewritten, its own QMP
and monitor sockets and its own host port forward:

  alpha  host :47810 -> alpha:47800, peer "beta"  at 10.0.2.2:47820
  beta   host :47820 -> beta:47800,  peer "alpha" at 10.0.2.2:47810

(10.0.2.2 is the host as seen from QEMU user networking.) Start alpha with:

  MAIBRA=1 MAIBRADEMO=1 MAIBRA_NAME=alpha MAIBRA_PEER=10.0.2.2 MAIBRA_PEER_PORT=47820 \\
  MAIBRA_PEER_NAME=beta XENEVA_QEMU_HOSTFWD=47810 \\
  XENEVA_QEMU_EXTRA_ARGS='-qmp unix:/tmp/claude-1000/mbra.sock,server=on,wait=off' \\
  QEMU_TIMEOUT=1200 Scripts/Linux/build_and_run_qemu.sh --llvm --headless --resolution=1024x768 \\
  --apps=Init,Calculator,XENotes,DeodhaiXR,maibrad > LOG_A &

Then: the "=" is dragged out of alpha's Calculator onto the "beta" portal,
arrives on beta following the pointer, is clicked into beta's XENotes; then
dragged out of beta's XENotes onto the "alpha" portal (a move), clicked into
alpha's XENotes, must leave beta, and must still evaluate 6*7.

Exit codes: 0 passed, 2 a VM never came up, 3 QMP failed, 4 alpha -> beta
failed, 5 beta -> alpha failed, 6 the travelled "=" does not work.
"""

import os
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from maibra_drag_demo import Guest, Qmp, parse_args, read_log, wait_for  # noqa: E402

PORTAL_W, PORTAL_MARGIN = 176, 12


def find_qemu(qmp_path, timeout):
    end = time.time() + timeout
    while time.time() < end:
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                with open("/proc/%s/cmdline" % pid, "rb") as fh:
                    argv = [a.decode(errors="replace") for a in fh.read().split(b"\0") if a]
            except OSError:
                continue
            if argv and "qemu-system" in argv[0] and any(qmp_path in a for a in argv):
                return int(pid), argv
        time.sleep(2)
    return None, None


def mtools_put(img, name, text, work):
    tmp = os.path.join(work, name)
    with open(tmp, "w") as fh:
        fh.write(text)
    subprocess.run(["mcopy", "-o", "-i", img, tmp, "::/" + name], check=True)


def start_beta(argv, cwd, work, qmp_a, qmp_b, log_b):
    # alpha's disk, with beta's own identity
    src = None
    for a in argv:
        m = re.search(r"file=([^,]+)", a)
        if m and m.group(1).endswith("fat.img"):
            src = m.group(1)
    if not src:
        raise SystemExit("maibra_two_vm: alpha has no fat.img drive")
    src = src if os.path.isabs(src) else os.path.join(cwd, src)
    img = os.path.join(work, "fat_beta.img")
    shutil.copyfile(src, img)
    # the system files are in the initramfs on that disk
    rd = os.path.join(work, "initrd2.img")
    subprocess.run(["mcopy", "-o", "-i", img, "::/initrd2.img", rd], check=True)
    mtools_put(rd, "maibra.cnf", "name beta\nport 47800\npeer 1 10.0.2.2 47810 alpha\n", work)
    mtools_put(rd, "mbrdemo.cnf", "apps xenotes # beta\n", work)
    subprocess.run(["mcopy", "-o", "-i", img, rd, "::/initrd2.img"], check=True)

    out = []
    for a in argv:
        a = a.replace(qmp_a, qmp_b)
        a = re.sub(r"file=[^,]*fat\.img", "file=" + img, a)
        a = a.replace("hostfwd=tcp::47810-:47800", "hostfwd=tcp::47820-:47800")
        a = a.replace("/tmp/xeneva-mon.sock", os.path.join("/tmp/claude-1000", "xmon-beta.sock"))
        a = a.replace("/tmp/xeneva-net.pcap", os.path.join(work, "beta-net.pcap"))
        # host-side TCP servers (virtio-serial, gdb, ...): ten ports up
        if a.startswith("socket,") or ",server" in a:
            a = re.sub(r"\bport=(\d{2,5})", lambda m: "port=" + str(int(m.group(1)) + 10), a)
            a = re.sub(r"(tcp:[^,]*:)(\d{4,5})(,server)", lambda m: m.group(1) + str(int(m.group(2)) + 10) + m.group(3), a)
        # other disks are shared with alpha read-mostly: no image locks
        if a.startswith("file=") and "fat_beta.img" not in a and "locking" not in a:
            a += ",file.locking=off"
        out.append(a)
    print("maibra_two_vm: starting beta: %s" % " ".join(out[:1] + ["..."]))
    fh = open(log_b, "w")
    return subprocess.Popen(out, cwd=cwd, stdout=fh, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)


def screen(log):
    c = None
    for m in re.finditer(r"canvas width : (\d+), canvas height : (\d+)", read_log(log)):
        c = m
    return (int(c.group(1)), int(c.group(2))) if c else None


def main():
    a = parse_args(sys.argv[1:])
    log_a, qmp_a, work = a["log_a"], a["qmp_a"], a["work"]
    timeout = int(a.get("timeout", "900"))
    os.makedirs(work, exist_ok=True)
    qmp_b = "/tmp/claude-1000/mbrb.sock"
    log_b = os.path.join(work, "beta.log")
    out = os.path.join(work, "shots")
    os.makedirs(out, exist_ok=True)

    pid, argv = find_qemu(qmp_a, timeout)
    if not pid:
        print("maibra_two_vm: FAIL alpha's QEMU never started")
        return 2
    cwd = os.readlink("/proc/%d/cwd" % pid)
    if os.path.exists(qmp_b):
        os.unlink(qmp_b)
    beta = start_beta(argv, cwd, work, qmp_a, qmp_b, log_b)
    time.sleep(3)
    if beta.poll() is not None:
        print("maibra_two_vm: FAIL beta's QEMU exited: %s" % read_log(log_b)[-400:].strip())
        return 2
    try:
        return run(a, log_a, qmp_a, log_b, qmp_b, out, timeout)
    finally:
        if a.get("keep") != "1":
            for sock in (qmp_b, qmp_a):
                q = Qmp(sock, 5)
                if q.sock:
                    q.command("quit")
            try:
                beta.wait(10)
            except subprocess.TimeoutExpired:
                beta.kill()
            # beta's disk copies are half a gigabyte: do not keep them
            for f in ("fat_beta.img", "initrd2.img"):
                try:
                    os.unlink(os.path.join(work, f))
                except OSError:
                    pass


def run(a, log_a, qmp_a, log_b, qmp_b, out, timeout):
    calc = wait_for(log_a, r"\[calc\] window at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", timeout)
    notes_a = wait_for(log_a, r"\[xenotes\] window at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", 60)
    eq = wait_for(log_a, r"\[calc\] '=' at \((\d+),(\d+)\) (\d+)x(\d+)", 30)
    notes_b = wait_for(log_b, r"\[xenotes\] window at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", 300)
    sa, sb = screen(log_a), screen(log_b)
    if not (calc and notes_a and eq and notes_b and sa and sb):
        print("maibra_two_vm: FAIL apps did not come up (alpha calc=%s notes=%s eq=%s, beta notes=%s)"
              % (bool(calc), bool(notes_a), bool(eq), bool(notes_b)))
        return 2
    cx, cy, _, _ = map(int, calc.groups())
    ex, ey, ew, eh = map(int, eq.groups())
    nax, nay, naw, nah = map(int, notes_a.groups())
    nbx, nby, nbw, nbh = map(int, notes_b.groups())
    time.sleep(5)
    qa, qb = Qmp(qmp_a, 30), Qmp(qmp_b, 30)
    if not (qa.sock and qb.sock):
        print("maibra_two_vm: FAIL QMP alpha=%s beta=%s" % (bool(qa.sock), bool(qb.sock)))
        return 3
    ga, gb = Guest(qa, *sa), Guest(qb, *sb)
    ga.shot(out, "a1-before.png")
    gb.shot(out, "b1-before.png")
    pax, pay = sa[0] - PORTAL_W - PORTAL_MARGIN + PORTAL_W // 2, sa[1] // 2
    pbx, pby = sb[0] - PORTAL_W - PORTAL_MARGIN + PORTAL_W // 2, sb[1] // 2

    def carry(g, x0, y0, px, py, name):
        g.move(x0, y0)
        time.sleep(0.4)
        g.button(True)
        time.sleep(0.4)
        g.glide(x0, y0, x0 + 30, y0 + 20, 4)
        g.glide(x0 + 30, y0 + 20, px, py, 14)
        time.sleep(0.8)
        g.shot(out, name + "-over-portal.png")
        g.button(False)

    def place(g, log, fx, fy, x, y, name):
        mark = len(read_log(log))
        g.move(fx, fy)
        g.glide(fx, fy, x, y, 10)
        time.sleep(0.8)
        g.shot(out, name + "-carried.png")
        g.click(x, y)
        lives = wait_for(log, r"now lives in '([^']*)'", 20, mark)
        where = wait_for(log, r"\[maibra-cap\]\s+at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", 5, mark)
        time.sleep(1.2)
        g.shot(out, name + "-placed.png")
        return tuple(map(int, where.groups())) if lives and where else None

    rounds = int(a.get("rounds", "3"))
    at_a = None
    for rnd in range(1, rounds + 1):
        print("maibra_two_vm: ---- round %d of %d ----" % (rnd, rounds))
        tag = "r%d-" % rnd
        # 1. alpha -> beta
        ma, mb = len(read_log(log_a)), len(read_log(log_b))
        print("maibra_two_vm: alpha: '=' onto the 'beta' portal")
        carry(ga, cx + ex + ew // 2, cy + ey + eh // 2, pax, pay, tag + "a2")
        sent = wait_for(log_a, r"maibra (\w+) sent to '([^']*)' \(peer (\d+)\): (\S+)", 10, ma)
        if not sent:
            print("maibra_two_vm: FAIL alpha did not send to a portal")
            return 4
        print("maibra_two_vm: alpha sent %s to '%s' (peer %s): %s" % sent.groups())
        arr = wait_for(log_b, r"maibra (\w+) arrived from '([^']*)'", 60, mb)
        if not arr:
            print("maibra_two_vm: FAIL nothing arrived on beta")
            print("".join(l + "\n" for l in re.findall(r"\[maibrad\][^\r\n]*", read_log(log_a)[ma:])[-8:]))
            print("".join(l + "\n" for l in re.findall(r"\[maibrad\][^\r\n]*", read_log(log_b)[mb:])[-8:]))
            return 4
        print("maibra_two_vm: beta: %s arrived from '%s'" % arr.groups())
        at_b = place(gb, log_b, pbx, pby, nbx + 80, min(nby + nbh - 60, sb[1] - 40), tag + "b2")
        if not at_b:
            print("maibra_two_vm: FAIL the click on beta did not place it")
            return 4
        done = wait_for(log_a, r"\[maibrad\] xfer \w+ delivered to peer \d+: (\S+)", 20, ma)
        print("maibra_two_vm: PASS alpha -> beta, placed in beta's XENotes at (%d,%d); alpha says delivered: %s"
              % (at_b[0], at_b[1], done.group(1) if done else "?"))

        # 2. beta -> alpha, a move
        ma, mb = len(read_log(log_a)), len(read_log(log_b))
        bx, by, bw, bh = at_b
        print("maibra_two_vm: beta: the received '=' onto the 'alpha' portal")
        carry(gb, nbx + bx + bw // 2, nby + by + bh // 2, pbx, pby, tag + "b3")
        arr = wait_for(log_a, r"maibra (\w+) arrived from '([^']*)'", 60, ma)
        if not arr:
            print("maibra_two_vm: FAIL nothing came back to alpha")
            print("".join(l + "\n" for l in re.findall(r"\[maibrad\][^\r\n]*", read_log(log_b)[mb:])[-8:]))
            return 5
        print("maibra_two_vm: alpha: %s arrived from '%s'" % arr.groups())
        at_a = place(ga, log_a, pax, pay, nax + 80 + 110 * (rnd - 1), min(nay + nah - 60, sa[1] - 40), tag + "a3")
        left = wait_for(log_b, r"has left '([^']*)'", 20, mb)
        if not (at_a and left):
            print("maibra_two_vm: FAIL beta -> alpha: placed=%s, left beta=%s" % (bool(at_a), bool(left)))
            return 5
        print("maibra_two_vm: PASS beta -> alpha, and the '=' left beta's '%s'" % left.group(1))
        time.sleep(1)
        gb.shot(out, tag + "b4-after-move.png")

    # 3. the "=" that crossed the network 2 x rounds times still works
    bx, by, bw, bh = at_a
    ga.click(nax + 300, nay + 120)
    ga.type("6*7")
    time.sleep(0.6)
    ma = len(read_log(log_a))
    ga.click(nax + bx + bw // 2, nay + by + bh // 2)
    ins = wait_for(log_a, r"element inserts '([^']*)'", 15, ma)
    time.sleep(1)
    ga.shot(out, "a5-evaluated.png")
    if not ins or ins.group(1).strip() != "= 42":
        print("maibra_two_vm: FAIL the travelled '=' gave %r" % (ins.group(1) if ins else None))
        return 6
    print("maibra_two_vm: PASS the '=' went alpha -> beta -> alpha and evaluates 6*7 = 42")
    return 0


if __name__ == "__main__":
    sys.exit(main())
