#!/usr/bin/env python3
"""
The libraries the staged Android programs need (DT_NEEDED) that no staged
library directory has: what extract.py should fetch next.

  missing.py [ROOT]      (ROOT: ../toolchains/android-root)
"""
import os, subprocess, sys

here = os.path.dirname(os.path.abspath(__file__))
root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "../../../toolchains/android-root")
ndk = os.environ.get("ANDROID_NDK", os.path.join(here, "../../../toolchains/android-ndk-r27c"))
readelf = os.path.join(ndk, "toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf")
dirs = [os.path.join(root, "system/lib64")]
apex = os.path.join(root, "apex")
for a in sorted(os.listdir(apex)) if os.path.isdir(apex) else []:
    for sub in ("lib64", "lib64/bionic"):
        d = os.path.join(apex, a, sub)
        if os.path.isdir(d):
            dirs.append(d)
have = set()
for d in dirs:
    have |= set(os.listdir(d))
elfs = [os.path.join(d, f) for d in dirs for f in os.listdir(d) if f.endswith(".so")]
for bdir in [os.path.join(root, "system/bin")] + [os.path.join(apex, a, "bin") for a in os.listdir(apex)]:
    if os.path.isdir(bdir):
        elfs += [os.path.join(bdir, f) for f in os.listdir(bdir)]
miss = {}
for e in elfs:
    out = subprocess.run([readelf, "-d", e], capture_output=True, text=True).stdout
    for line in out.splitlines():
        if "(NEEDED)" in line:
            n = line.split("[")[1].split("]")[0]
            if n not in have:
                miss.setdefault(n, []).append(os.path.relpath(e, root))
for k in sorted(miss):
    print(k, "<-", ", ".join(miss[k][:3]))
