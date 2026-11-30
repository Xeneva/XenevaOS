#!/usr/bin/env python3
"""Drive the Maibra GUI demo in QEMU: drag Calculator's "=" into XENotes.

usage: maibra_drag_demo.py --log SERIAL_LOG --qmp SOCK --out DIR [--timeout SEC] [--keep 1]
                           [--scenario calc|phulbari|portal]

--scenario portal (image built with MAIBRA=1 MAIBRADEMO=1
MAIBRA_PEER=127.0.0.1 MAIBRA_PEER_NAME=loopback: maibrad has itself as a
peer) tries the cross-device path inside one VM. The "=" is dragged onto the
"loopback" device portal at the right edge of the screen, goes out through
maibrad over TCP and comes back in as a transfer from another device; it
follows the pointer with no button held, and a click places it in XENotes.
Then the reverse: the "=" is dragged out of XENotes onto the portal again
(a move), placed again, and the old copy must leave XENotes. Last, one more
round trip is turned away with a right click, and the copy stays.

--scenario phulbari (image built with MAIBRADEMO=phulbari: init opens
Phulbari, then XENotes over it) drags the running film into XENotes twice,
some seconds apart, and checks that each dropped element keeps playing the
frame it was taken from on the MaibraFrame clock (two separate copies of
the block), then clicks one to pause it.

Boot an image built with MAIBRADEMO=1 (init opens XENotes, then Calculator)
with QMP on SOCK and the serial log written to SERIAL_LOG, e.g.:

  MAIBRADEMO=1 XENEVA_QEMU_EXTRA_ARGS='-qmp unix:/tmp/q.sock,server=on,wait=off' \\
    QEMU_TIMEOUT=600 Scripts/Linux/build_and_run_qemu.sh --llvm --headless \\
    --apps=Init,Calculator,XENotes,DeodhaiXR > /tmp/serial.log 2>&1 &
  Tests/maibra_drag_demo.py --log /tmp/serial.log --qmp /tmp/q.sock --out /tmp/shots

Then, with the virtio tablet and keyboard:
  1. press on Calculator's "=", drag it onto XENotes and release
  2. click into the note and type 100-58
  3. click the "=" that now lives in XENotes
and check, from the serial log, that the element block was loaded in XENotes,
read "100-58" and inserted " = 42". Screenshots (PNG) go to DIR.

Exit codes: 0 passed, 2 the apps never came up, 3 QMP failed, 4 the drop
did not arrive, 5 the transferred button did not work. QEMU is shut down
over QMP at the end unless --keep 1 is given.
"""

import json
import os
import re
import socket
import sys
import time


def parse_args(argv):
    opts = {}
    i = 0
    while i < len(argv):
        if argv[i].startswith("--") and i + 1 < len(argv):
            opts[argv[i][2:].replace("-", "_")] = argv[i + 1]
            i += 2
        else:
            raise SystemExit("unexpected argument %r" % (argv[i],))
    return opts


def read_log(path):
    try:
        with open(path, "r", errors="replace") as fh:
            return fh.read()
    except OSError:
        return ""


def wait_for(path, pattern, timeout, start=0):
    """First match of pattern after offset start, or None."""
    rx = re.compile(pattern)
    end = time.time() + timeout
    while time.time() < end:
        m = rx.search(read_log(path), start)
        if m:
            return m
        time.sleep(0.5)
    return None


class Qmp:
    def __init__(self, path, timeout):
        self.sock = None
        end = time.time() + timeout
        while time.time() < end:
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(5)
                s.connect(path)
                self.sock = s
                break
            except OSError:
                time.sleep(1)
        self.buf = b""
        if self.sock:
            self._line()
            self.command("qmp_capabilities")

    def _line(self):
        while b"\n" not in self.buf:
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                return None
            if not chunk:
                return None
            self.buf += chunk
        line, _, self.buf = self.buf.partition(b"\n")
        return line

    def command(self, name, args=None):
        req = {"execute": name}
        if args is not None:
            req["arguments"] = args
        self.sock.sendall((json.dumps(req) + "\n").encode())
        while True:
            line = self._line()
            if line is None:
                return None
            try:
                reply = json.loads(line)
            except ValueError:
                continue
            if not reply.get("event"):
                return reply


class Guest:
    def __init__(self, qmp, width, height):
        self.q = qmp
        self.w = width
        self.h = height

    def send(self, events):
        r = self.q.command("input-send-event", {"events": events})
        if not r or "error" in r:
            raise SystemExit("maibra_drag_demo: input-send-event failed: %r" % (r,))

    def move(self, x, y):
        self.send([{"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (self.w - 1))}},
                   {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (self.h - 1))}}])

    def button(self, down, which="left"):
        self.send([{"type": "btn", "data": {"down": down, "button": which}}])

    def right_click(self, x, y):
        self.move(x, y)
        time.sleep(0.3)
        self.button(True, "right")
        time.sleep(0.15)
        self.button(False, "right")
        time.sleep(0.4)

    def glide(self, x0, y0, x1, y1, steps=10):
        for i in range(1, steps + 1):
            self.move(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps)
            time.sleep(0.1)

    def click(self, x, y):
        self.move(x, y)
        time.sleep(0.3)
        self.button(True)
        time.sleep(0.15)
        self.button(False)
        time.sleep(0.4)

    def drag(self, x0, y0, x1, y1, steps=16):
        self.move(x0, y0)
        time.sleep(0.4)
        self.button(True)
        time.sleep(0.4)                       # past the 200 ms hold
        for i in range(1, steps + 1):
            self.move(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps)
            time.sleep(0.12)
        time.sleep(0.6)
        self.button(False)

    def type(self, text):
        names = {"-": "minus", "+": "kp_add", "*": "kp_multiply", "/": "slash", " ": "spc"}
        for ch in text:
            key = names.get(ch, ch)
            for down in (True, False):
                self.send([{"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": key}}}])
                time.sleep(0.08)
            time.sleep(0.15)

    def shot(self, out, name):
        # the compositor presents on virtio-gpu or, when that head is not
        # scanned out, on ramfb: keep both
        for dev in ("gpu0", "ramfb"):
            path = os.path.join(out, name.replace(".png", "-%s.png" % dev))
            r = self.q.command("screendump", {"filename": path, "device": dev, "format": "png"})
            print("maibra_drag_demo: screenshot %s %s" % (path, "ok" if r and "return" in r else r))


def main():
    a = parse_args(sys.argv[1:])
    log, sock, out = a["log"], a["qmp"], a.get("out", ".")
    timeout = int(a.get("timeout", "420"))
    os.makedirs(out, exist_ok=True)

    calc = wait_for(log, r"\[calc\] window at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", timeout)
    notes = wait_for(log, r"\[xenotes\] window at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", 30)
    eq = wait_for(log, r"\[calc\] '=' at \((\d+),(\d+)\) (\d+)x(\d+)", 30)
    canvas = None
    for m in re.finditer(r"canvas width : (\d+), canvas height : (\d+)", read_log(log)):
        canvas = m
    if not (calc and notes and eq and canvas):
        print("maibra_drag_demo: FAIL apps did not come up (calc=%s notes=%s eq=%s canvas=%s)"
              % (bool(calc), bool(notes), bool(eq), bool(canvas)))
        return 2
    sw, sh = int(canvas.group(1)), int(canvas.group(2))
    cx, cy, cw, ch = map(int, calc.groups())
    nx, ny, nw, nh = map(int, notes.groups())
    ex, ey, ew, eh = map(int, eq.groups())
    print("maibra_drag_demo: screen %dx%d, calculator (%d,%d) %dx%d, notes (%d,%d) %dx%d, '=' (%d,%d)"
          % (sw, sh, cx, cy, cw, ch, nx, ny, nw, nh, ex, ey))
    time.sleep(4)                                   # windows finish opening

    q = Qmp(sock, 30)
    if not q.sock:
        print("maibra_drag_demo: FAIL cannot reach QMP at %s" % sock)
        return 3
    g = Guest(q, sw, sh)
    g.shot(out, "1-before.png")

    # 1. drag "=" from Calculator to a part of XENotes Calculator does not cover
    src_x, src_y = cx + ex + ew // 2, cy + ey + eh // 2
    dst_x = nx + 60
    dst_y = min(ny + nh - 40, sh - 30)
    mark = len(read_log(log))
    print("maibra_drag_demo: drag (%d,%d) -> (%d,%d)" % (src_x, src_y, dst_x, dst_y))
    g.drag(src_x, src_y, dst_x, dst_y)
    lives = wait_for(log, r"now lives in '([^']*)'", 20, mark)
    where = wait_for(log, r"\[maibra-cap\]\s+at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", 5, mark)
    if not lives or not where:
        g.shot(out, "2-no-drop.png")
        print("maibra_drag_demo: FAIL the drop never arrived")
        return 4
    bx, by, bw, bh = map(int, where.groups())
    print("maibra_drag_demo: PASS '=' now lives in '%s' at (%d,%d)" % (lives.group(1), bx, by))
    time.sleep(1.5)
    g.shot(out, "2-dropped.png")

    # 2. focus the note (this also raises XENotes) and type an expression
    g.click(nx + 250, ny + 140)
    time.sleep(0.5)
    g.type("100-58")
    time.sleep(1)

    # 3. press the "=" that now lives in XENotes
    mark = len(read_log(log))
    g.click(nx + bx + bw // 2, ny + by + bh // 2)
    ins = wait_for(log, r"element inserts '([^']*)'", 15, mark)
    line = wait_for(log, r"element read the line '([^']*)'", 1, mark)
    time.sleep(1.5)
    g.shot(out, "3-evaluated.png")
    if not ins:
        print("maibra_drag_demo: FAIL the transferred '=' did not run")
        return 5
    print("maibra_drag_demo: the element read %r and inserted %r"
          % (line.group(1) if line else None, ins.group(1)))
    if ins.group(1).strip() != "= 42":
        print("maibra_drag_demo: FAIL expected ' = 42'")
        return 5
    print("maibra_drag_demo: PASS Calculator's '=' works inside XENotes")
    return 0


def phulbari(a):
    log, sock, out = a["log"], a["qmp"], a.get("out", ".")
    timeout = int(a.get("timeout", "420"))
    os.makedirs(out, exist_ok=True)
    film = wait_for(log, r"\[phulbari\]: (\d+)x(\d+), demo heap", timeout)
    notes = wait_for(log, r"\[xenotes\] window at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", 60)
    canvas = None
    for m in re.finditer(r"canvas width : (\d+), canvas height : (\d+)", read_log(log)):
        canvas = m
    if not (film and notes and canvas):
        print("maibra_drag_demo: FAIL apps did not come up (phulbari=%s notes=%s canvas=%s)"
              % (bool(film), bool(notes), bool(canvas)))
        return 2
    sw, sh = int(canvas.group(1)), int(canvas.group(2))
    nx, ny, nw, nh = map(int, notes.groups())
    print("maibra_drag_demo: screen %dx%d, notes (%d,%d) %dx%d" % (sw, sh, nx, ny, nw, nh))
    time.sleep(5)
    q = Qmp(sock, 30)
    if not q.sock:
        print("maibra_drag_demo: FAIL cannot reach QMP at %s" % sock)
        return 3
    g = Guest(q, sw, sh)
    g.shot(out, "1-before.png")

    # the film shows to the right of XENotes; drop into the note
    src_x = min(nx + nw + 150, sw - 60)
    drops = [(nx + 400, ny + 150), (nx + 400, ny + 380)]
    placed = []
    for n, (dx, dy) in enumerate(drops):
        mark = len(read_log(log))
        print("maibra_drag_demo: drag %d (%d,%d) -> (%d,%d)" % (n + 1, src_x, 300 + 150 * n, dx, dy))
        g.drag(src_x, 300 + 150 * n, dx, dy)
        lives = wait_for(log, r"now lives in '([^']*)'", 25, mark)
        where = wait_for(log, r"\[maibra-cap\]\s+at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", 5, mark)
        att = wait_for(log, r"phulbari\.frame (\d+): attached at cut (\d+)", 5, mark)
        if not (lives and where and att):
            g.shot(out, "2-no-drop-%d.png" % (n + 1))
            print("maibra_drag_demo: FAIL drop %d never arrived" % (n + 1))
            return 4
        bx, by, bw, bh = map(int, where.groups())
        placed.append((int(att.group(1)), bx, by, bw, bh))
        print("maibra_drag_demo: PASS frame %s (cut %s) now plays in '%s' at (%d,%d) %dx%d"
              % (att.group(1), att.group(2), lives.group(1), bx, by, bw, bh))
        time.sleep(1.0)
        g.shot(out, "2-dropped-%d.png" % (n + 1))
        if n == 0:
            time.sleep(1.5)
            g.shot(out, "2-dropped-%d-later.png" % (n + 1))   # the frame moved on
            time.sleep(6)                                     # next drag: another frame

    # both keep playing on the frame clock
    mark = len(read_log(log))
    time.sleep(8)
    seen = set(int(m.group(1)) for m in
               re.finditer(r"phulbari\.frame (\d+): (?:playing|looped to) cut", read_log(log)[mark:]))
    g.shot(out, "3-playing.png")
    want = set(p[0] for p in placed)
    print("maibra_drag_demo: frames dropped %s, frames still playing %s" % (sorted(want), sorted(seen)))
    if not want <= seen:
        print("maibra_drag_demo: FAIL a dropped frame stopped playing")
        return 5

    # a click on the first element pauses it
    f, bx, by, bw, bh = placed[0]
    mark = len(read_log(log))
    g.click(nx + bx + bw // 2, ny + by + bh // 3)
    paused = wait_for(log, r"phulbari\.frame (\d+): paused at cut (\d+)", 10, mark)
    time.sleep(1)
    g.shot(out, "4-paused.png")
    if not paused:
        print("maibra_drag_demo: FAIL the click did not reach the element")
        return 5
    print("maibra_drag_demo: PASS frame %s paused at cut %s by a click" % paused.groups())
    print("maibra_drag_demo: PASS Phulbari frames play inside XENotes")
    return 0


def portal(a):
    log, sock, out = a["log"], a["qmp"], a.get("out", ".")
    timeout = int(a.get("timeout", "420"))
    os.makedirs(out, exist_ok=True)
    calc = wait_for(log, r"\[calc\] window at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", timeout)
    notes = wait_for(log, r"\[xenotes\] window at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", 30)
    eq = wait_for(log, r"\[calc\] '=' at \((\d+),(\d+)\) (\d+)x(\d+)", 30)
    peer = wait_for(log, r"maibra knows (\d+) other device", 30)
    canvas = None
    for m in re.finditer(r"canvas width : (\d+), canvas height : (\d+)", read_log(log)):
        canvas = m
    if not (calc and notes and eq and canvas):
        print("maibra_drag_demo: FAIL apps did not come up (calc=%s notes=%s eq=%s canvas=%s)"
              % (bool(calc), bool(notes), bool(eq), bool(canvas)))
        return 2
    print("maibra_drag_demo: compositor knows %s other device(s)" % (peer.group(1) if peer else "?"))
    sw, sh = int(canvas.group(1)), int(canvas.group(2))
    cx, cy, cw, ch = map(int, calc.groups())
    nx, ny, nw, nh = map(int, notes.groups())
    ex, ey, ew, eh = map(int, eq.groups())
    # one peer: its portal is centred on the right edge (maibradrag.cpp)
    px, py = sw - 176 - 12 + 88, sh // 2
    time.sleep(4)
    q = Qmp(sock, 30)
    if not q.sock:
        print("maibra_drag_demo: FAIL cannot reach QMP at %s" % sock)
        return 3
    g = Guest(q, sw, sh)
    g.shot(out, "1-before.png")

    def to_portal(x0, y0, name):
        """press at (x0, y0), carry it onto the portal, release"""
        mark = len(read_log(log))
        g.move(x0, y0)
        time.sleep(0.4)
        g.button(True)
        time.sleep(0.4)
        g.glide(x0, y0, x0 + 30, y0 + 20, 4)
        g.glide(x0 + 30, y0 + 20, px, py, 14)
        time.sleep(0.8)
        g.shot(out, name + "-over-portal.png")
        g.button(False)
        sent = wait_for(log, r"maibra (\w+) sent to '([^']*)' \(peer (\d+)\): (\S+)", 10, mark)
        portal_log = wait_for(log, r"maibra portal '([^']*)' \(peer (\d+)\) at (\d+),(\d+)", 1, mark)
        if portal_log:
            print("maibra_drag_demo: portal '%s' (peer %s) drawn at (%s,%s)" % portal_log.groups())
        if not sent:
            print("maibra_drag_demo: FAIL the drop on the portal sent nothing")
            return None
        print("maibra_drag_demo: transfer %s sent to '%s' (peer %s): %s" % sent.groups())
        arr = wait_for(log, r"maibra (\w+) arrived from '([^']*)'", 30, mark)
        if not arr:
            print("maibra_drag_demo: FAIL nothing came back from the network")
            return None
        print("maibra_drag_demo: transfer %s arrived from '%s'" % arr.groups())
        return mark

    def place(at_x, at_y, name):
        """the arrival follows the pointer; a click puts it down"""
        mark = len(read_log(log))
        g.glide(px, py, at_x, at_y, 12)
        time.sleep(0.8)
        g.shot(out, name + "-carried.png")
        g.click(at_x, at_y)
        lives = wait_for(log, r"now lives in '([^']*)'", 20, mark)
        where = wait_for(log, r"\[maibra-cap\]\s+at \((-?\d+),(-?\d+)\) (\d+)x(\d+)", 5, mark)
        time.sleep(1.2)
        g.shot(out, name + "-placed.png")
        if not (lives and where):
            print("maibra_drag_demo: FAIL the click did not place it")
            return None
        print("maibra_drag_demo: placed in '%s' at (%s,%s) %sx%s" % ((lives.group(1),) + where.groups()))
        return tuple(map(int, where.groups()))

    # 1. Calculator's "=" to the portal, back in, into XENotes
    if to_portal(cx + ex + ew // 2, cy + ey + eh // 2, "2") is None:
        return 4
    at = place(nx + 80, min(ny + nh - 60, sh - 40), "2")
    if not at:
        return 4
    print("maibra_drag_demo: PASS the '=' went out through the portal and came back as a remote arrival")

    # 2. reverse: out of XENotes again, as a move
    bx, by, bw, bh = at
    sx, sy = nx + bx + bw // 2, ny + by + bh // 2
    mark0 = len(read_log(log))
    if to_portal(sx, sy, "3") is None:
        return 5
    moving = wait_for(log, r"is being moved on from '([^']*)'", 1, mark0)
    if not moving:
        print("maibra_drag_demo: FAIL the drag out of XENotes was not a move of the received widget")
        return 5
    at2 = place(nx + 240, min(ny + nh - 60, sh - 40), "3")
    left = wait_for(log, r"has left '([^']*)'", 10, mark0)
    if not (at2 and left):
        print("maibra_drag_demo: FAIL the moved widget %s" % ("did not leave XENotes" if at2 else "was not placed"))
        return 5
    print("maibra_drag_demo: PASS the received '=' moved on and left '%s'" % left.group(1))

    # 3. turned away: the copy stays where it was
    bx, by, bw, bh = at2
    sx, sy = nx + bx + bw // 2, ny + by + bh // 2
    mark0 = len(read_log(log))
    if to_portal(sx, sy, "4") is None:
        return 5
    g.glide(px, py, nx + 400, ny + 200, 8)
    g.right_click(nx + 400, ny + 200)
    away = wait_for(log, r"maibra (\w+) from '([^']*)' turned away", 10, mark0)
    time.sleep(3)
    g.shot(out, "4-turned-away.png")
    gone = re.search(r"has left '", read_log(log)[mark0:])
    if not away or gone:
        print("maibra_drag_demo: FAIL right click: turned away=%s, source copy removed=%s" % (bool(away), bool(gone)))
        return 5
    print("maibra_drag_demo: PASS a right click turned it away and the copy stayed in XENotes")

    # 4. the placed "=" still works
    g.click(nx + 300, ny + 120)
    g.type("6*7")
    time.sleep(0.6)
    mark = len(read_log(log))
    g.click(sx, sy)
    ins = wait_for(log, r"element inserts '([^']*)'", 15, mark)
    time.sleep(1.2)
    g.shot(out, "5-evaluated.png")
    if not ins or ins.group(1).strip() != "= 42":
        print("maibra_drag_demo: FAIL the travelled '=' did not evaluate (%r)" % (ins.group(1) if ins else None))
        return 5
    print("maibra_drag_demo: PASS the '=' that went round the network evaluates 6*7 = 42")
    return 0


def run():
    a = parse_args(sys.argv[1:])
    sc = a.get("scenario")
    rc = phulbari(a) if sc == "phulbari" else portal(a) if sc == "portal" else main()
    if a.get("keep") != "1":
        q = Qmp(a["qmp"], 5)
        if q.sock:
            q.command("quit")
    return rc


if __name__ == "__main__":
    sys.exit(run())
