# REQUIRES: x86
# RUN: rm -rf %t.dir && split-file %s %t.dir && cd %t.dir
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows main.s -o main.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows opt.s -o opt.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows two.s -o two.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows cycle.s -o cycle.obj

## /includeoptional loads a -start-lib object that defines the symbol, as it
## loads an archive member.
# RUN: lld-link /out:a.exe /entry:main /includeoptional:opt_sym \
# RUN:   /includeoptional:actuallymissing main.obj \
# RUN:   /start-lib opt.obj two.obj cycle.obj /end-lib /lldmap:a.map
# RUN: FileCheck --check-prefix=OPT %s < a.map
# OPT: opt_sym

## Without it, the object isn't loaded.
# RUN: lld-link /out:b.exe /entry:main main.obj \
# RUN:   /start-lib opt.obj two.obj cycle.obj /end-lib /lldmap:b.map
# RUN: FileCheck --check-prefix=NOOPT %s < b.map
# NOOPT-NOT: opt_sym

## main.obj references two symbols of two.obj, /include a third one, and
## two.obj and cycle.obj reference each other: each object is loaded once
## (twice would report duplicate symbols).
# RUN: lld-link /out:c.exe /entry:main /include:two_c main.obj \
# RUN:   /start-lib opt.obj two.obj cycle.obj /end-lib /lldmap:c.map
# RUN: FileCheck --check-prefix=TWO %s < c.map
# RUN: lld-link /out:d.exe /entry:main /include:two_c \
# RUN:   /start-lib opt.obj two.obj cycle.obj /end-lib main.obj /lldmap:d.map
# RUN: FileCheck --check-prefix=TWO %s < d.map
# TWO-DAG: two_a
# TWO-DAG: two_b
# TWO-DAG: two_c
# TWO-DAG: cycle_a

#--- main.s
  .globl main
main:
  call two_a
  call two_b
  ret

#--- opt.s
  .section .text,"xr",one_only,opt_sym
  .globl opt_sym
opt_sym:
  ret

#--- two.s
  .globl two_a, two_b, two_c, two_d
two_a:
  call cycle_a
  ret
two_b:
  ret
two_c:
  ret
two_d:
  ret

#--- cycle.s
  .globl cycle_a
cycle_a:
  call two_d
  ret
