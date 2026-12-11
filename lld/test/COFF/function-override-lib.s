# REQUIRES: x86
# RUN: rm -rf %t.dir && split-file %s %t.dir && cd %t.dir
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc main.s -o main.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc fo.s -o fo.obj
# RUN: lld-link /lib /out:fo.lib fo.obj

## foo_$fo$ is the function override descriptor of foo. main.obj references it
## with /alternatename:foo_$fo$=foo_$fo_default$, as the CRT's memcpy does, and
## fo.lib defines it. link.exe searches the libraries for such a name only with
## /funcoverride: the alternate name is used, whether the library comes before
## or after the reference.
# RUN: lld-link /out:lib.exe /entry:main /subsystem:console main.obj fo.lib \
# RUN:   /verbose 2>&1 | FileCheck --check-prefix=NOLOAD --allow-empty %s
# RUN: llvm-objdump -d lib.exe | FileCheck --check-prefix=DEFAULT %s
# RUN: lld-link /out:lib.exe /entry:main /subsystem:console fo.lib main.obj \
# RUN:   /verbose 2>&1 | FileCheck --check-prefix=NOLOAD --allow-empty %s
# RUN: llvm-objdump -d lib.exe | FileCheck --check-prefix=DEFAULT %s
# NOLOAD-NOT: Loaded
# DEFAULT:    callq 0x[[#%x,ADDR:]]
# DEFAULT:    [[#%x,ADDR]]: b8 01 00 00 00 movl $0x1, %eax

## The definition of an object is used.
# RUN: lld-link /out:obj.exe /entry:main /subsystem:console main.obj fo.obj
# RUN: llvm-objdump -d obj.exe | FileCheck --check-prefix=OVERRIDE %s
# OVERRIDE:   callq 0x[[#%x,ADDR:]]
# OVERRIDE:   [[#%x,ADDR]]: b8 02 00 00 00 movl $0x2, %eax

## /lldsearchorder:legacy loads the member, as lld-link did.
# RUN: lld-link /out:legacy.exe /entry:main /subsystem:console main.obj fo.lib \
# RUN:   /verbose /lldsearchorder:legacy 2>&1 | FileCheck --check-prefix=LEGACY %s
# LEGACY:     Loaded fo.lib(fo.obj) for foo_$fo$

#--- main.s
  .globl main
main:
  call "foo_$fo$"
  ret
  .globl "foo_$fo_default$"
"foo_$fo_default$":
  movl $1, %eax
  ret
  .section .drectve,"yn"
  .ascii " /alternatename:foo_$fo$=foo_$fo_default$"

#--- fo.s
  .globl "foo_$fo$"
"foo_$fo$":
  movl $2, %eax
  ret
