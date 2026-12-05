; PROTOTYPE. The digest of a function covers what can change its code, and
; nothing else.

; RUN: rm -rf %t && split-file %s %t

;; Unrelated content of the module does not change the digest.
; RUN: cat %t/base.ll %t/unrelated.ll > %t/more.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/more.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=SAME --input-file=%t/out.txt

;; Neither does the name of a private constant, or of a struct type.
; RUN: sed -e 's/@\.str/@.str.7/g' -e 's/struct\.S/struct.Other/g' %t/base.ll > %t/names.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/names.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=SAME --input-file=%t/out.txt

;; Neither does debug info.
; RUN: sed -e 's/^\(define i32 @f(.*)\) {/\1 !dbg !5 {/' -e 's/\(ret i32 .e\)$/\1, !dbg !8/' %t/base.ll > %t/dbg-body.ll
; RUN: cat %t/dbg-body.ll %t/dbg.ll > %t/dbg1.ll
; RUN: sed -e 's/line: 12/line: 34/' %t/dbg1.ll > %t/dbg2.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/dbg1.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=SAME --input-file=%t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/dbg1.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/dbg2.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=SAME --input-file=%t/out.txt

;; The body of a function that it calls does.
; RUN: sed -e 's/\(add i32 .x\), 1/\1, 2/' %t/base.ll > %t/callee.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/callee.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; So does having that body or not.
; RUN: sed -e '/^define linkonce_odr i32 @g/,/^}/d' %t/base.ll > %t/nobody.ll
; RUN: cat %t/nobody.ll %t/declaration.ll > %t/declared.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/declared.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; Another user of a local function that it calls does: the optimizer sees
;; every user of a local function.
; RUN: cat %t/base.ll %t/user.ll > %t/users.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/users.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; The content of a private constant does.
; RUN: sed -e 's/c"ab/c"xb/' %t/base.ll > %t/content.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/content.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; The layout of a struct type does.
; RUN: sed -e 's/{ i32, i32 }/{ i64, i32 }/' %t/base.ll > %t/layout.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/layout.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; A flag of an instruction does.
; RUN: sed -e 's/= add \(i32 .b\)/= add nsw \1/' %t/base.ll > %t/flag.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/flag.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; An attribute of the function does.
; RUN: sed -e 's/^\(define i32 @f(.*)\) {/\1 "target-cpu"="haswell" {/' %t/base.ll > %t/attribute.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/attribute.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; A module flag does.
; RUN: sed -e 's/"Debug Info Version", i32 3/"Debug Info Version", i32 4/' %t/base.ll > %t/moduleflag.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/moduleflag.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; The environment, which stands for the compiler and its options, does.
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -function-digest-env=other -disable-output %t/base.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; The value of a switch case does: case values are not operands of the
;; instruction.
; RUN: sed -e 's/i32 5,/i32 6,/' %t/switch.ll > %t/case.ll
; RUN: opt -passes='print<function-digest>' -disable-output %t/switch.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/case.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; The digest computed before code generation does not cover the body of a
;; function that it calls, nor the other users of that function.
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/callee.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=SAME --input-file=%t/out.txt
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/users.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=SAME --input-file=%t/out.txt

;; It covers the declaration of that function.
; RUN: sed -e 's/^\(define linkonce_odr i32 @g(.*)\) {/\1 noreturn {/' %t/base.ll > %t/callee-attribute.ll
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/callee-attribute.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; It covers the function itself, and the content of a private constant.
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/flag.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/base.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/content.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; It covers the initializer of a constant, which the code generator can read,
;; and not that of a variable.
; RUN: sed -e 's/i32 1, i32 2/i32 1, i32 3/' %t/data.ll > %t/data-constant.ll
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/data.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/data-constant.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt
; RUN: sed -e 's/global i32 7/global i32 8/' %t/data.ll > %t/data-variable.ll
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/data.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest-codegen>' -disable-output %t/data-variable.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=SAME --input-file=%t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/data.ll 2> %t/out.txt
; RUN: opt -passes='print<function-digest>' -disable-output %t/data-variable.ll 2>> %t/out.txt
; RUN: FileCheck %s --check-prefix=DIFF --input-file=%t/out.txt

;; A function is listed with its linkage, and with L when its digest covers a
;; local symbol. Declarations are not listed.
; RUN: opt -passes='print<function-digest>' -disable-output %t/base.ll 2>&1 | FileCheck %s --check-prefix=LIST
; LIST:      function-digest 1
; LIST:      F {{[0-9a-f]+}} {{[0-9a-f]+}} linkonce_odr 2 1 -- g
; LIST-NEXT: F {{[0-9a-f]+}} {{[0-9a-f]+}} internal 2 2 L- helper
; LIST-NEXT: F {{[0-9a-f]+}} {{[0-9a-f]+}} external 8 2 L- f
; LIST-NOT:  external_function

; SAME:     F [[DIGEST:[0-9a-f]+]] {{.*}} f{{$}}
; SAME:     F [[DIGEST]] {{.*}} f{{$}}

; DIFF:     F [[DIGEST:[0-9a-f]+]] {{.*}} f{{$}}
; DIFF-NOT: [[DIGEST]]
; DIFF:     {{ }}f{{$}}

;--- base.ll
target triple = "x86_64-pc-windows-msvc"

%struct.S = type { i32, i32 }

@.str = private unnamed_addr constant [3 x i8] c"ab\00"
@counter = internal global i32 0

declare void @external_function()

define linkonce_odr i32 @g(i32 %x) {
  %r = add i32 %x, 1
  ret i32 %r
}

define internal i32 @helper(i32 %x) {
  %r = mul i32 %x, 3
  ret i32 %r
}

define i32 @f(ptr %ptr, i32 %x) {
  %field = getelementptr %struct.S, ptr %ptr, i32 0, i32 1
  %v = load i32, ptr %field
  %a = call i32 @g(i32 %v)
  %b = call i32 @helper(i32 %a)
  %c = load i8, ptr @.str
  %d = zext i8 %c to i32
  %e = add i32 %b, %d
  ret i32 %e
}

!llvm.module.flags = !{!0}
!0 = !{i32 2, !"Debug Info Version", i32 3}

;--- switch.ll
target triple = "x86_64-pc-windows-msvc"

define i32 @f(i32 %x) {
entry:
  switch i32 %x, label %other [
    i32 3, label %low
    i32 5, label %high
  ]

low:
  ret i32 1

high:
  ret i32 2

other:
  ret i32 0
}

;--- data.ll
target triple = "x86_64-pc-windows-msvc"

@table = internal constant [2 x i32] [i32 1, i32 2]
@state = internal global i32 7

define i32 @f() {
  %a = load i32, ptr @table
  %b = load i32, ptr @state
  %c = add i32 %a, %b
  ret i32 %c
}

;--- unrelated.ll
@other = global i32 7

define i32 @unrelated() {
  %v = load i32, ptr @other
  ret i32 %v
}

;--- declaration.ll
declare i32 @g(i32)

;--- user.ll
define i32 @other_user() {
  %v = call i32 @helper(i32 5)
  ret i32 %v
}

;--- dbg.ll
!llvm.dbg.cu = !{!1}
!1 = distinct !DICompileUnit(language: DW_LANG_C_plus_plus, file: !2, emissionKind: FullDebug)
!2 = !DIFile(filename: "a.cpp", directory: "/")
!3 = !DISubroutineType(types: !4)
!4 = !{}
!5 = distinct !DISubprogram(name: "f", scope: !2, file: !2, line: 10, type: !3, unit: !1)
!8 = !DILocation(line: 12, column: 3, scope: !5)
