#!/usr/bin/env python3
"""Pathik's journey (Process/Pathik) between two QEMU VMs, like two devices.

usage: maibra_pathik.py --log-a LOG_A --qmp-a SOCK_A --work DIR [--timeout SEC] [--keep 1]

Alpha is started by build_and_run_qemu.sh with MAIBRADEMO=pathik (see
maibra_two_vm.py for the networking); beta is started from alpha's command
line by this script. Pathik keeps walking, so he is found on screen by the
colour of his japi (hat) in a screendump.

  1. alpha: Pathik dragged out of his meadow onto the desktop -> he walks on
     alpha's desktop, the app's meadow is empty ("out wandering")
  2. alpha: picked up from the desktop, dropped on the "beta" portal -> he
     walks on beta's desktop, gone from alpha's
  3. beta: picked up, dropped on the "alpha" portal -> back on alpha's desktop
  4. alpha: picked up, dropped on the Pathik window -> home again, with the
     trips he made counted (MaibraSave state travels with him)

Exit codes: 0 passed, 2 a VM never came up, 3 QMP failed, 4..7 the step
that failed.
"""

import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from maibra_drag_demo import Guest, Qmp, parse_args, read_log, wait_for  # noqa: E402
from maibra_two_vm import find_qemu, screen, start_beta  # noqa: E402

JAPI = (0xC9, 0x96, 0x3B)
PORTAL_W, PORTAL_MARGIN = 176, 12


def grab(q, path):
    r = q.command("screendump", {"filename": path, "device": "ramfb", "format": "ppm"})
    if not r or "return" not in r:
        return None
    with open(path, "rb") as fh:
        data = fh.read()
    # P6\nW H\n255\n
    parts = data.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3]


def find_pathik(q, path, box):
    """centre of Pathik's body inside box (x0, y0, x1, y1), or None"""
    shot = grab(q, path)
    if not shot:
        return None
    w, h, px = shot
    x0, y0, x1, y1 = box
    xs, ys = [], []
    for y in range(max(0, y0), min(h, y1), 2):
        row = y * w * 3
        for x in range(max(0, x0), min(w, x1), 2):
            i = row + x * 3
            r, g, b = px[i], px[i + 1], px[i + 2]
            if abs(r - JAPI[0]) < 14 and abs(g - JAPI[1]) < 14 and abs(b - JAPI[2]) < 14:
                xs.append(x)
                ys.append(y)
    if len(xs) < 12:
        return None
    xs.sort()
    ys.sort()
    cx, top = xs[len(xs) // 2], ys[0]
    return cx - 2, top + 48           # the hat's middle, down to his chest


def carry(g, x0, y0, x1, y1):
    g.move(x0, y0)
    time.sleep(0.15)
    g.button(True)
    time.sleep(0.45)
    g.glide(x0, y0, x0 + 14, y0 - 10, 3)
    g.glide(x0 + 14, y0 - 10, x1, y1, 14)
    time.sleep(0.6)
    g.button(False)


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
        print("maibra_pathik: FAIL alpha's QEMU never started")
        return 2
    cwd = os.readlink("/proc/%d/cwd" % pid)
    if os.path.exists(qmp_b):
        os.unlink(qmp_b)
    beta = start_beta(argv, cwd, work, qmp_a, qmp_b, log_b)
    time.sleep(3)
    if beta.poll() is not None:
        print("maibra_pathik: FAIL beta's QEMU exited")
        return 2
    try:
        return run(log_a, qmp_a, log_b, qmp_b, out, timeout)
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
            for f in ("fat_beta.img", "initrd2.img"):
                try:
                    os.unlink(os.path.join(work, f))
                except OSError:
                    pass


def run(log_a, qmp_a, log_b, qmp_b, out, timeout):
    win = wait_for(log_a, r"\[pathik\] window at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", timeout)
    placed = wait_for(log_a, r"'pathik' placed in 'Pathik'", 30)
    notes_b = wait_for(log_b, r"\[xenotes\] window at", 300)
    sa, sb = screen(log_a), screen(log_b)
    if not (win and placed and notes_b and sa and sb):
        print("maibra_pathik: FAIL apps did not come up (pathik=%s placed=%s beta=%s)"
              % (bool(win), bool(placed), bool(notes_b)))
        return 2
    wx, wy, ww, wh = map(int, win.groups())
    time.sleep(5)
    qa, qb = Qmp(qmp_a, 30), Qmp(qmp_b, 30)
    if not (qa.sock and qb.sock):
        return 3
    ga, gb = Guest(qa, *sa), Guest(qb, *sb)
    ga.shot(out, "1-home.png")
    tmp = os.path.join(out, "find.ppm")
    portal_a = (sa[0] - PORTAL_W - PORTAL_MARGIN + PORTAL_W // 2, sa[1] // 2)
    portal_b = (sb[0] - PORTAL_W - PORTAL_MARGIN + PORTAL_W // 2, sb[1] // 2)
    ground_a = (0, sa[1] - 260, sa[0], sa[1] - 60)
    ground_b = (0, sb[1] - 260, sb[0], sb[1] - 60)

    # 1. out of the meadow onto alpha's desktop
    p = find_pathik(qa, tmp, (wx, wy + 30, wx + ww, wy + wh))
    if not p:
        print("maibra_pathik: FAIL cannot see Pathik in his meadow")
        return 4
    mark = len(read_log(log_a))
    print("maibra_pathik: 1. Pathik at %s in the app, onto the desktop" % (p,))
    carry(ga, p[0], p[1], sa[0] // 2 + 180, sa[1] - 200)
    walks = wait_for(log_a, r"'pathik' now walks on the desktop at x (\d+) \(dropped here\)", 15, mark)
    away = wait_for(log_a, r"\[pathik\] out wandering", 10, mark)
    time.sleep(1.5)
    ga.shot(out, "2-alpha-desktop.png")
    if not (walks and away):
        print("maibra_pathik: FAIL step 1 (desktop=%s app empty=%s)" % (bool(walks), bool(away)))
        return 4
    print("maibra_pathik: PASS 1. he left the app and walks on alpha's desktop")

    # 2. alpha's desktop -> beta
    time.sleep(1.0)
    p = find_pathik(qa, tmp, ground_a)
    if not p:
        print("maibra_pathik: FAIL cannot see Pathik on alpha's desktop")
        return 5
    ma, mb = len(read_log(log_a)), len(read_log(log_b))
    print("maibra_pathik: 2. Pathik at %s on alpha's desktop, onto the beta portal" % (p,))
    carry(ga, p[0], p[1], *portal_a)
    arrived = wait_for(log_b, r"'pathik' now walks on the desktop at x (\d+) \(from another device\)", 60, mb)
    left = wait_for(log_a, r"'pathik' left the desktop", 20, ma)
    time.sleep(2.5)
    gb.shot(out, "3-beta-desktop.png")
    ga.shot(out, "3-alpha-empty.png")
    if not (arrived and left):
        print("maibra_pathik: FAIL step 2 (on beta=%s left alpha=%s)" % (bool(arrived), bool(left)))
        return 5
    print("maibra_pathik: PASS 2. he walked into beta's desktop and left alpha's")

    # 3. beta -> alpha
    p = find_pathik(qb, tmp, ground_b)
    if not p:
        print("maibra_pathik: FAIL cannot see Pathik on beta's desktop")
        return 6
    ma, mb = len(read_log(log_a)), len(read_log(log_b))
    print("maibra_pathik: 3. Pathik at %s on beta's desktop, onto the alpha portal" % (p,))
    carry(gb, p[0], p[1], *portal_b)
    back = wait_for(log_a, r"'pathik' now walks on the desktop at x (\d+) \(from another device\)", 60, ma)
    gone = wait_for(log_b, r"'pathik' left the desktop", 20, mb)
    time.sleep(2.5)
    ga.shot(out, "4-alpha-back.png")
    if not (back and gone):
        print("maibra_pathik: FAIL step 3 (back on alpha=%s left beta=%s)" % (bool(back), bool(gone)))
        return 6
    print("maibra_pathik: PASS 3. he came back to alpha's desktop")

    # 4. home
    p = find_pathik(qa, tmp, ground_a)
    if not p:
        print("maibra_pathik: FAIL cannot see Pathik on alpha's desktop again")
        return 7
    ma = len(read_log(log_a))
    print("maibra_pathik: 4. Pathik at %s, into his meadow" % (p,))
    carry(ga, p[0], p[1], wx + ww // 2, wy + wh // 2)
    home = wait_for(log_a, r"\[pathik\] home again", 20, ma)
    trips = wait_for(log_a, r"pathik: home in the meadow \((\d+) trips\)", 5, ma)
    time.sleep(2)
    ga.shot(out, "5-home-again.png")
    if not home:
        print("maibra_pathik: FAIL step 4: he did not get home")
        return 7
    print("maibra_pathik: PASS 4. home again after %s trips" % (trips.group(1) if trips else "?"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
