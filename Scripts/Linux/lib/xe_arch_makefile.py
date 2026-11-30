#!/usr/bin/env python3
"""
Teach a XenevaOS user space / library / driver Makefile the ARCH switch of
Libs/arch.mk (arm64 default, x86_64). Idempotent; keeps line endings.

    python3 Scripts/Linux/lib/xe_arch_makefile.py <Makefile>...

What changes in a Makefile:
  * `include <rel>/Libs/arch.mk` at the top (XEClib/XECrt keep their own
    assembly lists: XE_ARCH_KEEP_ASM = 1 is set before the include)
  * -target aarch64-unknown-windows  -> $(XE_LLVM_TARGET)
  * -DARCH_ARM64                     -> $(XE_ARCH_DEFINES)
  * OBJDIR = obj                     -> OBJDIR = obj$(XE_OBJSUFFIX)
  * <Libs|Ports>/<dir>/lib*.a         -> <Libs|Ports>/<dir>/$(XE_LIBDIR)lib*.a
  * a library's own TARGET = lib*.a  -> $(XE_LIBDIR)lib*.a (+ mkdir)
  * KernelAA64/KernelAA64.lib        -> KernelAA64/$(XE_KERNEL_LIB_NAME)
  * the Makefile's own .exe / .dll    -> $(XE_BINDIR)name (second pass,
    also run on Makefiles the first pass already converted)
"""
import os, re, sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
KEEP_ASM = {'Libs/XEClib/Makefile', 'Libs/XECrt/Makefile'}

def transform(path):
    raw = open(path, 'rb').read().decode('utf-8', 'surrogateescape')
    nl = '\r\n' if raw.count('\r\n') > raw.count('\n') / 2 else '\n'
    s = raw.replace('\r\n', '\n')
    if 'Libs/arch.mk' in s:
        return False
    rel = os.path.relpath(path, ROOT).replace(os.sep, '/')
    up = os.path.relpath(ROOT, os.path.dirname(os.path.abspath(path))).replace(os.sep, '/')
    inc = ''
    if rel in KEEP_ASM:
        inc += 'XE_ARCH_KEEP_ASM = 1\n'
    inc += '# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk\n'
    inc += 'include %s/Libs/arch.mk\n' % up
    # after the leading comment block
    lines = s.split('\n')
    i = 0
    while i < len(lines) and (lines[i].startswith('#') or not lines[i].strip()):
        i += 1
    lines.insert(i, inc.rstrip('\n') + '\n')
    s = '\n'.join(lines)
    s = s.replace('-target aarch64-unknown-windows', '$(XE_LLVM_TARGET)')
    s = re.sub(r'-DARCH_ARM64\b', '$(XE_ARCH_DEFINES)', s)
    s = re.sub(r'^(\s*OBJDIR\s*[:?]?=\s*)obj\s*$', r'\1obj$(XE_OBJSUFFIX)', s, flags=re.M)
    s = re.sub(r'((?:Libs|Ports)/[A-Za-z0-9_.+-]+/)(lib[A-Za-z0-9_.+-]+\.a|xecrt\.a)', r'\1$(XE_LIBDIR)\2', s)
    s = re.sub(r'(KernelAA64/)KernelAA64\.lib', r'\1$(XE_KERNEL_LIB_NAME)', s)
    # the library's own output
    m = re.search(r'^(TARGET\s*[:?]?=\s*)((?:lib[A-Za-z0-9_.+-]+|xecrt)\.a)\s*$', s, flags=re.M)
    if m:
        s = s[:m.start()] + m.group(1) + '$(XE_LIBDIR)' + m.group(2) + s[m.end():]
        s = re.sub(r'^(\t)(\$\(AR\) rcs \$@)', r'\1@mkdir -p $(dir $@)\n\1\2', s, flags=re.M)
    open(path, 'wb').write(s.replace('\n', nl).encode('utf-8', 'surrogateescape'))
    return True

OUT_RE = r'[A-Za-z0-9_+-][A-Za-z0-9_.+-]*\.(?:exe|dll)'

def bindir(path):
    """Put the Makefile's own programs/DLLs under $(XE_BINDIR): empty on
    AArch64 (same paths as before), x86_64/ on x86_64, so the two builds
    never overwrite (or, by timestamp, stand in for) each other."""
    raw = open(path, 'rb').read().decode('utf-8', 'surrogateescape')
    nl = '\r\n' if raw.count('\r\n') > raw.count('\n') / 2 else '\n'
    s = raw.replace('\r\n', '\n')
    if 'XE_BINDIR' in s:
        return False
    lines = s.split('\n')
    outs = set()
    for l in lines:
        if l.lstrip().startswith('#'):
            continue
        m = re.match(r'^\s*[A-Za-z_][A-Za-z0-9_]*\s*[:?+]?=(.*)$', l)
        if m:
            outs.update(re.findall(OUT_RE, m.group(1)))
            continue
        m = re.match(r'^\s*([^\t=#:][^=#:]*?):(?!=)', l)
        if m:
            outs.update(t for t in m.group(1).split() if re.fullmatch(OUT_RE, t))
    if not outs:
        return False
    pat = re.compile(r'(?<![A-Za-z0-9_./$)-])(' + '|'.join(re.escape(o) for o in sorted(outs, key=len, reverse=True)) + r')(?![A-Za-z0-9_.+-])')
    for i, l in enumerate(lines):
        st = l.lstrip()
        if st.startswith('#') or st.startswith('@echo') or st.startswith('echo'):
            continue
        lines[i] = pat.sub(r'$(XE_BINDIR)\1', l)
    s = '\n'.join(lines)
    open(path, 'wb').write(s.replace('\n', nl).encode('utf-8', 'surrogateescape'))
    return True

for p in sys.argv[1:]:
    a = transform(p)
    b = bindir(p)
    print(('updated ' if (a or b) else 'unchanged ') + p)
