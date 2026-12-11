# REQUIRES: x86
# RUN: rm -rf %t.dir && split-file %s %t.dir && cd %t.dir
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc main.s -o main.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc main2.s -o main2.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc cmd.s -o cmd.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc dir.s -o dir.obj
# RUN: lld-link /lib /out:cmd.lib cmd.obj
# RUN: lld-link /lib /out:dir.lib dir.obj

## cmd.lib, a /defaultlib of the command line, and dir.lib, which main.obj's
## directives name, both define sym. link.exe searches the command line's
## /defaultlib libraries right after its other libraries, ahead of those of
## the directives: cmd.lib provides sym.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main.obj \
# RUN:   /defaultlib:cmd.lib /verbose 2>&1 | FileCheck --check-prefix=CMD %s

## Even when a directive names cmd.lib too, after dir.lib (main2.obj), or when
## the command line omits the .lib extension.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main2.obj \
# RUN:   /defaultlib:cmd.lib /verbose 2>&1 | FileCheck --check-prefix=CMD %s
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main2.obj \
# RUN:   /defaultlib:cmd /verbose 2>&1 | FileCheck --check-prefix=CMD %s
# CMD:      Reading cmd.lib
# CMD:      Reading dir.lib
# CMD:      Loaded cmd.lib(cmd.obj) for sym
# CMD-NOT:  Loaded

## The legacy order reads them after the libraries that the inputs name, which
## a directive's name takes first.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main.obj \
# RUN:   /defaultlib:cmd.lib /verbose /lldsearchorder:legacy 2>&1 | \
# RUN:   FileCheck --check-prefix=LEGACY %s
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main2.obj \
# RUN:   /defaultlib:cmd.lib /verbose /lldsearchorder:legacy 2>&1 | \
# RUN:   FileCheck --check-prefix=LEGACY %s
# LEGACY:      Reading dir.lib
# LEGACY:      Loaded dir.lib(dir.obj) for sym
# LEGACY-NOT:  Loaded

#--- main.s
  .globl main
main:
  call sym
  ret
  .section .drectve,"yn"
  .ascii " /defaultlib:dir.lib"

#--- main2.s
  .globl main
main:
  call sym
  ret
  .section .drectve,"yn"
  .ascii " /defaultlib:dir.lib /defaultlib:cmd.lib"

#--- cmd.s
  .globl sym
sym:
  ret

#--- dir.s
  .globl sym
sym:
  ret
