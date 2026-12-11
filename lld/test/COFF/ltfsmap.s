# REQUIRES: x86
## .ltfsmap is the load-time function selection map of the [[msvc::dispatch]]
## functions (cl /experimental:loadTimeSelection). link.exe turns it into
## function overrides with /funcoverride and drops it otherwise. lld-link
## doesn't emit function overrides, so it drops it rather than copying it into
## the image.

# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc %s -o %t.obj
# RUN: lld-link /entry:main /subsystem:console /out:%t.exe %t.obj
# RUN: llvm-readobj --sections %t.exe | FileCheck --implicit-check-not=.ltfsmap %s

# CHECK: Name: .text

  .text
  .globl main
main:
  call f
  ret

  .globl f
f:
  ret

  .globl f_avx2
f_avx2:
  ret

  .section .ltfsmap,"dr"
  .ascii "MSVCDISPATCH"
  .rva f
  .rva f_avx2
