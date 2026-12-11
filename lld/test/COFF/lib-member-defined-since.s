# REQUIRES: x86
# RUN: rm -rf %t.dir && split-file %s %t.dir && cd %t.dir
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc main.s -o main.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc main-c.s -o main-c.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc m1.s -o m1.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc m2.s -o m2.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc main-zqa.s -o main-zqa.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc xz.s -o xz.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc xq.s -o xq.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc xa.s -o xa.obj
# RUN: lld-link /lib /out:lib.lib m1.obj m2.obj
# RUN: llvm-ar rcsT thin.lib m1.obj m2.obj
# RUN: lld-link /lib /out:order.lib xz.obj xq.obj xa.obj

## m1.obj and m2.obj both define b in a COMDAT, and the archive's symbol table
## lists it for m2.obj only, as lib.exe does too. main.obj references a and b:
## the library queues m1.obj for a and m2.obj for b, but m1.obj defines b
## before m2.obj is loaded. As link.exe does, m2.obj isn't loaded then.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main.obj lib.lib \
# RUN:   /verbose 2>&1 | FileCheck --implicit-check-not=Loaded %s
# CHECK: Loaded lib.lib(m1.obj) for a

## Same for a thin archive, whose unclaimed member buffer is released once
## skipped.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main.obj thin.lib \
# RUN:   /verbose 2>&1 | FileCheck --check-prefix=THIN --implicit-check-not=Loaded %s
# THIN: Loaded m1.obj for a

## m2.obj is still loaded for c, which only it defines.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main-c.obj lib.lib \
# RUN:   /verbose 2>&1 | FileCheck --check-prefix=BOTH --implicit-check-not=Loaded %s
# BOTH:   Loaded lib.lib(m1.obj) for a
# BOTH:   Loaded lib.lib(m2.obj) for c

## The library is searched for the symbols that are undefined when it is read
## in the order of their references, z, q and a, not in the order of its
## symbol table: xz.obj defines q before xq.obj, listed for q, comes up.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main-zqa.obj \
# RUN:   order.lib /verbose 2>&1 | \
# RUN:   FileCheck --check-prefix=ORDER --implicit-check-not=Loaded %s
# ORDER: Loaded order.lib(xz.obj) for z
# ORDER: Loaded order.lib(xa.obj) for a

## The legacy search order loads m2.obj and xq.obj as well.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main.obj lib.lib \
# RUN:   /lldsearchorder:legacy /verbose 2>&1 | \
# RUN:   FileCheck --check-prefix=LEGACY --implicit-check-not=Loaded %s
# LEGACY:      Loaded lib.lib(m1.obj) for a
# LEGACY:      Loaded lib.lib(m2.obj) for b
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main-zqa.obj \
# RUN:   order.lib /lldsearchorder:legacy /verbose 2>&1 | \
# RUN:   FileCheck --check-prefix=LEGACY-ORDER --implicit-check-not=Loaded %s
# LEGACY-ORDER: Loaded order.lib(xa.obj) for a
# LEGACY-ORDER: Loaded order.lib(xq.obj) for q
# LEGACY-ORDER: Loaded order.lib(xz.obj) for z

#--- main.s
  .text
  .globl main
main:
  call a
  call b
  ret

#--- main-c.s
  .text
  .globl main
main:
  call a
  call b
  call c
  ret

#--- m1.s
  .text
  .globl a
a:
  ret
  .section .text$b,"xr",discard,b
  .globl b
b:
  ret

#--- m2.s
  .section .text$b,"xr",discard,b
  .globl b
b:
  ret
  .text
  .globl c
c:
  ret

#--- main-zqa.s
  .text
  .globl main
main:
  call z
  call q
  call a
  ret

#--- xz.s
  .text
  .globl z
z:
  ret
  .section .text$q,"xr",discard,q
  .globl q
q:
  ret

#--- xq.s
  .section .text$q,"xr",discard,q
  .globl q
q:
  ret

#--- xa.s
  .text
  .globl a
a:
  ret
