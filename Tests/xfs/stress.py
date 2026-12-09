#!/usr/bin/env python3
"""Build the XFS read-only stress fixture: 10,000-entry directory + 64 MiB file."""

import hashlib
import os
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xfs_fixture as fx


def main():
    outdir = os.path.abspath(os.environ.get("XFS_FIXTURES_DIR", "/tmp/xeneva-xfs"))
    os.makedirs(outdir, exist_ok=True)
    src = os.path.join(outdir, "src_stress")
    img = os.path.join(outdir, "xfs_stress.img")
    shutil.rmtree(src, ignore_errors=True)
    os.makedirs(os.path.join(src, "stress"))
    fx.write_file(os.path.join(src, "FIXTURE_ID"), b"stress\n")
    for i in range(10000):
        fx.write_file(os.path.join(src, "stress", "f%05d.txt" % i),
                      ("stress %d\n" % i).encode())
    fx.write_file(os.path.join(src, "big.bin"),
                  bytes(((i * 13 + 5) & 0xFF) for i in range(64 * 1024 * 1024)))
    # Sample the directory: opening 10k files would test the VFS fd path more
    # than the XFS reader, and the full readdir still counts all 10k names.
    lines = ["dir\tstress\t10000"]
    for i in range(0, 10000, 100):
        rel = "stress/f%05d.txt" % i
        data = ("stress %d\n" % i).encode()
        lines.append("%s\t%d\t%08x\tfile" % (rel, len(data), fx.fnv1a(data)))
    lines.append("big.bin\t%d\t%08x\tfile" %
                 (64 * 1024 * 1024, fx.fnv1a(bytes(((i * 13 + 5) & 0xFF)
                                                   for i in range(64 * 1024 * 1024)))))
    fx.write_file(os.path.join(src, "manifest.txt"),
                  ("\n".join(lines) + "\n").encode())
    fx.mkfs(img, 1024 * 1024 * 1024, fx.DEFAULT_MKFS, src, "XFSSTRESS")
    fx.verify_repair(img)
    h = hashlib.sha256()
    with open(img, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    with open(os.path.join(outdir, "stress.sha256"), "w") as f:
        f.write("%s  %s\n" % (h.hexdigest(), img))
    print(img)


if __name__ == "__main__":
    main()
