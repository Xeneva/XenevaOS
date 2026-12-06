#!/usr/bin/env python3
"""
A log daemon for Android programs run on the host under qemu-aarch64 with
QEMU_LD_PREFIX=ROOT (dex2oat building boot images, ...): binds
ROOT/dev/socket/logdw, the socket liblog sends to, and prints each record
as "P/tag: message" on stdout until killed.

  hostlogd.py ROOT &
"""
import os, socket, sys

root = sys.argv[1]
path = os.path.join(root, "dev/socket/logdw")
os.makedirs(os.path.dirname(path), exist_ok=True)
if os.path.exists(path):
    os.unlink(path)
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.bind(path)
letters = "??VDIWEFS"
while True:
    rec = s.recv(8192)
    if len(rec) < 13 or rec[0] in (2, 4, 6):  # binary event logs
        continue
    body = rec[11:]
    prio = body[0]
    rest = body[1:].split(b"\0")
    tag = rest[0].decode(errors="replace")
    msg = rest[1].decode(errors="replace").rstrip() if len(rest) > 1 else ""
    print("%s/%s: %s" % (letters[prio] if prio < 9 else "?", tag, msg), flush=True)
