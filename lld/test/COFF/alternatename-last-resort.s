# REQUIRES: x86
# RUN: rm -rf %t.dir && split-file %s %t.dir && cd %t.dir
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc main.s -o main.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc start.s -o start.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc cfg.s -o cfg.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc fp.s -o fp.obj
# RUN: lld-link /lib /out:crt.lib start.obj cfg.obj
# RUN: lld-link /lib /out:fp.lib fp.obj

## cfg.obj references fp, with /alternatename:fp=zero. fp is defined in fp.lib,
## which only the /defaultlib of start.obj brings in, and start.obj is only
## loaded for the inferred entry point. As link.exe does, the alternate name is
## only used if fp is still undefined once the libraries are searched.
# RUN: lld-link /out:out.exe /subsystem:console main.obj crt.lib /verbose 2>&1 | \
# RUN:   FileCheck --implicit-check-not=Loaded %s
# CHECK: Loaded crt.lib(cfg.obj) for cfg
# CHECK: Loaded crt.lib(start.obj) for mainCRTStartup
# CHECK: Loaded fp.lib(fp.obj) for fp

## The legacy search order used the alternate name before fp.lib was read.
# RUN: lld-link /out:out.exe /subsystem:console main.obj crt.lib \
# RUN:   /lldsearchorder:legacy /verbose 2>&1 | \
# RUN:   FileCheck --check-prefix=LEGACY --implicit-check-not=Loaded %s
# LEGACY: Loaded crt.lib(cfg.obj) for cfg
# LEGACY: Loaded crt.lib(start.obj) for mainCRTStartup

#--- main.s
  .text
  .globl main
main:
  ret
  .data
  .quad cfg

#--- start.s
  .text
  .globl mainCRTStartup
mainCRTStartup:
  call main
  ret
  .section .drectve,"yn"
  .ascii " /defaultlib:fp.lib"

#--- cfg.s
  .data
  .globl cfg
cfg:
  .quad fp
  .globl zero
zero:
  .quad 0
  .section .drectve,"yn"
  .ascii " /alternatename:fp=zero"

#--- fp.s
  .data
  .globl fp
fp:
  .quad 1
