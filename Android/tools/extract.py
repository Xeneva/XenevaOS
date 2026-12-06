#!/usr/bin/env python3
"""
Copy Android binaries and every library they need out of an Android system
image (the ext4 partitions lpunpack.py made) into a staging root that
Android/tests/build.sh copies onto the XenevaOS image (Resources/resources).

  extract.py PARTS_DIR ROOT_DIR /system/bin/servicemanager /system/bin/service ...
  extract.py PARTS_DIR ROOT_DIR vendor.img:/build.prop:/vendor/build.prop

A plain path is read from system.img; IMAGE:SOURCE:DEST copies one file of
another partition image (vendor.img, product.img, system_ext.img) to DEST;
apex:NAME unpacks /system/apex/NAME.capex or NAME.apex (its ext4 payload)
into ROOT/apex/NAME, as Android mounts it.

PARTS_DIR holds system.img (system-as-root: /system/... inside it). Needed
libraries are found through DT_NEEDED in the image's library directories,
recursively. Plain files (configs, jars) can be named too. debugfs (e2fsprogs)
reads the images; llvm-readelf comes from the NDK (ANDROID_NDK).
"""
import os, subprocess, sys, tempfile, shutil, zipfile

parts, root = sys.argv[1], sys.argv[2]
wanted = sys.argv[3:]
ndk = os.environ.get("ANDROID_NDK", os.path.join(os.path.dirname(__file__), "../../../toolchains/android-ndk-r27c"))
readelf = os.path.join(ndk, "toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf")
system_img = os.path.join(parts, "system.img")
LIBDIRS = ["/system/lib64", "/system/lib64/bootstrap"]
work = tempfile.mkdtemp()

def dump(path, img=None):
    """the file at path in an image (system.img by default), or None"""
    out = os.path.join(work, "f")
    if os.path.exists(out):
        os.unlink(out)
    subprocess.run(["debugfs", "-R", "dump %s %s" % (path, out), img or system_img],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if not os.path.exists(out) or os.path.getsize(out) == 0:
        return None
    return out

def needed(f):
    r = subprocess.run([readelf, "-d", f], capture_output=True, text=True)
    libs = []
    for line in r.stdout.splitlines():
        if "(NEEDED)" in line:
            libs.append(line.split("[")[1].split("]")[0])
    return libs

def unpack_apex(name):
    """the whole payload of an APEX, into ROOT/apex/NAME"""
    for ext in (".capex", ".apex"):
        f = dump("/system/apex/" + name + ext)
        if f:
            break
    if not f:
        return False
    z = zipfile.ZipFile(f)
    if "original_apex" in z.namelist():  # compressed: the APEX inside
        z.extract("original_apex", work)
        z = zipfile.ZipFile(os.path.join(work, "original_apex"))
    z.extract("apex_payload.img", work)
    dest = os.path.join(root, "apex", name)
    os.makedirs(dest, exist_ok=True)
    subprocess.run(["debugfs", "-R", "rdump / %s" % dest, os.path.join(work, "apex_payload.img")],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    lost = os.path.join(dest, "lost+found")
    if os.path.isdir(lost):
        shutil.rmtree(lost)
    # FAT has no links: a relative one becomes a copy of its file, one to
    # another partition (/system/lib64/...) goes (the linker finds those)
    for dirpath, _, files in os.walk(dest):
        for fn in files:
            path = os.path.join(dirpath, fn)
            if os.path.islink(path):
                target = os.readlink(path)
                os.unlink(path)
                if not target.startswith("/"):
                    src = os.path.join(dirpath, target)
                    if os.path.exists(src):
                        shutil.copyfile(src, path)
                    else:
                        continue
                else:
                    continue
            os.chmod(path, 0o755)
    return True

done, missing = set(), set()
queue = []
for w in wanted:
    if w.startswith("apex:"):
        if unpack_apex(w[5:]):
            print("unpacked " + w)
        else:
            missing.add(w)
    else:
        queue.append(w)
while queue:
    p = queue.pop()
    if p in done:
        continue
    done.add(p)
    src = None
    if ":" in p:
        img, path, dest = p.split(":")
        src = dump(path, os.path.join(parts, img))
    elif p.startswith("/"):
        src, dest = dump(p), p
    else:
        for d in LIBDIRS:
            src = dump(d + "/" + p)
            if src:
                dest = d + "/" + p
                break
    if not src:
        missing.add(p)
        continue
    target = os.path.join(root, dest.lstrip("/"))
    os.makedirs(os.path.dirname(target), exist_ok=True)
    shutil.copyfile(src, target)
    os.chmod(target, 0o755)
    with open(target, "rb") as fh:
        is_elf = fh.read(4) == b"\x7fELF"
    if is_elf:
        for lib in needed(target):
            if lib not in done:
                queue.append(lib)
print("copied %d files" % (len(done) - len(missing)))
if missing:
    print("not in the image (provided elsewhere or optional): " + " ".join(sorted(missing)))
shutil.rmtree(work)
