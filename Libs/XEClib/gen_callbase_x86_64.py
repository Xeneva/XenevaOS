#!/usr/bin/env python3
# Regenerate the x86_64 syscall stubs from the AArch64 list:
#   python3 gen_callbase_x86_64.py _callbase_arm64.S _callbase_x86_64.S
import re,sys
src=open(sys.argv[1]).read()
lic=src[:src.index('**/')+3]
blocks=re.split(r'\n(?=\.global\s)', src)
out=[lic.replace('BSD 2-Clause License','BSD 2-Clause License',1),'',
'/*',
' * XenevaOS system call stubs, x86_64. Generated from _callbase_arm64.S:',
' * the same symbols and syscall numbers (BaseHdr/Serv/syscall.h).',
' *',
' * Xeneva x86_64 syscall ABI (BaseHdr/Hal/x86_64/x86_64_cpu.h): rax =',
' * number, r10 = arg0, rdx = arg1, r8 = arg2, r9 = arg3, r12 = arg4,',
' * r13 = arg5, result in rax. A stub is entered with the Microsoft x64',
' * convention (rcx, rdx, r8, r9, then the stack), so it moves rcx to r10',
' * (SYSCALL clobbers rcx and r11) and loads the 5th/6th arguments from the',
' * caller\'s stack into r12/r13, which it saves (they are callee saved).',
' */','','#include <Serv/syscall.h>','','.intel_syntax noprefix','.text','',
'.macro XE_SYSCALL nr','\tpush r12','\tpush r13','\tmov r12, qword ptr [rsp + 56]','\tmov r13, qword ptr [rsp + 64]','\tmov r10, rcx','\tmov eax, \\nr','\tsyscall','\tpop r13','\tpop r12','\tret','.endm','']
n=0
for b in blocks[1:]:
    name=re.match(r'\.global\s+(\S+)',b).group(1)
    m=re.search(r'mov\s+x16\s*,\s*(\S+)',b)
    if name=='__chkstk':
        out += ['.global __chkstk','__chkstk:','\tret','']
    elif name=='_PthreadSetParam':
        out += ['.global _PthreadSetParam','_PthreadSetParam:','\tmov r8, rcx','\tret','']
    elif m:
        nr=m.group(1)
        out += ['.global %s'%name, '%s:'%name, '\tXE_SYSCALL %s'%nr, '']
        n+=1
    else:
        print('UNHANDLED', name, file=sys.stderr)
open(sys.argv[2],'w').write('\n'.join(out))
print(n,'stubs')
