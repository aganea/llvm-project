# REQUIRES: x86
# RUN: rm -rf %t.dir && split-file %s %t.dir && cd %t.dir
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc main.s -o main.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc a.s -o a.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc b.s -o b.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc x.s -o x.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc f.s -o f.obj
# RUN: lld-link /lib /out:lib1.lib a.obj b.obj x.obj
# RUN: lld-link /lib /out:lib2.lib f.obj

## a.obj's /defaultlib adds lib2.lib, which provides f, while the members
## for b and then x are still to be loaded. With /lldsearchorder:legacy, the
## members are loaded in the order they are requested, along with the other
## inputs, as lld 23 and earlier do: lib2.lib is read after b.obj, so f.obj
## comes last. link.exe 14.52 and the default order load the same members in
## the same order: lib1.lib's, then lib2.lib's.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main.obj \
# RUN:   lib1.lib /verbose /lldsearchorder:legacy 2>&1 | \
# RUN:   FileCheck --implicit-check-not=Loaded %s
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main.obj \
# RUN:   lib1.lib /verbose 2>&1 | FileCheck --implicit-check-not=Loaded %s
# CHECK:      Loaded lib1.lib(a.obj) for a
# CHECK:      Loaded lib1.lib(b.obj) for b
# CHECK:      Loaded lib1.lib(x.obj) for x
# CHECK:      Loaded lib2.lib(f.obj) for f

#--- main.s
  .globl main
main:
  call a
  call b
  call f
  ret

#--- a.s
  .globl a
a:
  ret
  .section .drectve,"yn"
  .ascii " /defaultlib:lib2.lib"

#--- b.s
  .globl b
b:
  call x
  ret

#--- x.s
  .globl x
x:
  ret

#--- f.s
  .globl f
f:
  ret
