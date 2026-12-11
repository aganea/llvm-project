# REQUIRES: x86
## The old image and PDB are removed once the inputs are read, so a link that
## fails after that leaves neither, as link.exe leaves no image.

# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc %s -o %t.obj
# RUN: rm -rf %t.dir && mkdir %t.dir
# RUN: echo old > %t.dir/out.exe
# RUN: echo old > %t.dir/out.pdb
# RUN: not lld-link /entry:main /subsystem:console /debug %t.obj \
# RUN:   /out:%t.dir/out.exe /pdb:%t.dir/out.pdb 2>&1 | FileCheck %s
# RUN: not ls %t.dir/out.exe
# RUN: not ls %t.dir/out.pdb

## Also with /threads:1.
# RUN: echo old > %t.dir/out.exe
# RUN: echo old > %t.dir/out.pdb
# RUN: not lld-link /entry:main /subsystem:console /debug /threads:1 %t.obj \
# RUN:   /out:%t.dir/out.exe /pdb:%t.dir/out.pdb 2>&1 | FileCheck %s
# RUN: not ls %t.dir/out.exe
# RUN: not ls %t.dir/out.pdb

# CHECK: undefined symbol: missing

## A successful link replaces them.
# RUN: echo old > %t.dir/out.exe
# RUN: echo old > %t.dir/out.pdb
# RUN: lld-link /entry:main /subsystem:console /debug /force:unresolved %t.obj \
# RUN:   /out:%t.dir/out.exe /pdb:%t.dir/out.pdb
# RUN: llvm-readobj --file-headers %t.dir/out.exe | FileCheck --check-prefix=IMAGE %s
# RUN: llvm-pdbutil dump --summary %t.dir/out.pdb | FileCheck --check-prefix=PDB %s

# IMAGE: Format: COFF-x86-64
# PDB: Summary

  .text
  .globl main
main:
  call missing
  ret
