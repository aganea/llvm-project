# REQUIRES: x86
# RUN: rm -rf %t.dir && split-file %s %t.dir && cd %t.dir
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc main.s -o main.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc a.s -o a.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc b1.s -o b1.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc b2.s -o b2.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc c.s -o c.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc d1.s -o d1.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc d3.s -o d3.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc e.s -o e.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc f1.s -o f1.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc f2.s -o f2.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc g.s -o g.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc h1.s -o h1.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc hd.s -o hd.obj
# RUN: lld-link /lib /out:lib1.lib b1.obj d1.obj f1.obj h1.obj
# RUN: lld-link /lib /out:lib2.lib a.obj b2.obj c.obj f2.obj g.obj
# RUN: lld-link /lib /out:lib3.lib d3.obj e.obj
# RUN: lld-link /lib /out:libd.lib hd.obj

## Several libraries define b, d, f and h. As link.exe does, a symbol that a
## member leaves undefined is searched for in the member's library first (b),
## then in the following libraries (d), including the /defaultlib libraries
## that are added later (h, from g.obj's directives), and then from the first
## library (f, referenced from lib3). Members are loaded library by library
## (link.exe 14.52 loads the same members in the same order).
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main.obj \
# RUN:   lib1.lib lib2.lib lib3.lib /verbose 2>&1 | \
# RUN:   FileCheck --implicit-check-not=Loaded %s
# CHECK:      Loaded lib2.lib(a.obj) for a
# CHECK:      Loaded lib2.lib(c.obj) for c
# CHECK:      Loaded lib2.lib(g.obj) for g
# CHECK:      Loaded lib2.lib(b2.obj) for b
# CHECK:      Loaded lib3.lib(e.obj) for e
# CHECK:      Loaded lib3.lib(d3.obj) for d
# CHECK:      Loaded libd.lib(hd.obj) for h
# CHECK:      Loaded lib1.lib(f1.obj) for f

## The search order of lld 23 and earlier: the first library that defines a
## symbol provides it, and members are loaded in the order they are needed.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console main.obj \
# RUN:   lib1.lib lib2.lib lib3.lib /verbose /lldsearchorder:legacy 2>&1 | \
# RUN:   FileCheck --check-prefix=LEGACY --implicit-check-not=Loaded %s
# LEGACY:      Loaded lib2.lib(a.obj) for a
# LEGACY:      Loaded lib2.lib(c.obj) for c
# LEGACY:      Loaded lib2.lib(g.obj) for g
# LEGACY:      Loaded lib3.lib(e.obj) for e
# LEGACY:      Loaded lib1.lib(b1.obj) for b
# LEGACY:      Loaded lib1.lib(d1.obj) for d
# LEGACY:      Loaded lib1.lib(h1.obj) for h
# LEGACY:      Loaded lib1.lib(f1.obj) for f

## The objects' undefined symbols are searched for in command-line order, even
## for an object after the libraries.
# RUN: lld-link /out:out.exe /entry:main /subsystem:console lib3.lib lib1.lib \
# RUN:   main.obj lib2.lib /verbose 2>&1 | FileCheck --check-prefix=OBJ %s
# OBJ: Loaded lib3.lib(e.obj) for e
# OBJ: Loaded lib2.lib(a.obj) for a

# RUN: not lld-link /out:out.exe /entry:main main.obj /lldsearchorder:foo \
# RUN:   2>&1 | FileCheck --check-prefix=ERR %s
# ERR: /lldsearchorder: expected 'legacy' or 'linkexe', got 'foo'

#--- main.s
  .globl main
main:
  call a
  call c
  call e
  call g
  ret

#--- a.s
  .globl a
a:
  call b
  ret

#--- b1.s
  .globl b
b:
  ret

#--- b2.s
  .globl b
b:
  ret

#--- c.s
  .globl c
c:
  call d
  ret

#--- d1.s
  .globl d
d:
  ret

#--- d3.s
  .globl d
d:
  ret

#--- e.s
  .globl e
e:
  call f
  ret

#--- f1.s
  .globl f
f:
  ret

#--- f2.s
  .globl f
f:
  ret

#--- g.s
  .section .drectve,"yni"
  .ascii " /DEFAULTLIB:libd.lib"
  .text
  .globl g
g:
  call h
  ret

#--- h1.s
  .globl h
h:
  ret

#--- hd.s
  .globl h
h:
  ret
