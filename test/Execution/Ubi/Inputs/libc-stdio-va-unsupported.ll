; SPDX-License-Identifier: Apache-2.0
; Windows x86_64 uses a different va_list representation and must be rejected
; instead of reading the System V struct.
target datalayout = "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-pc-windows-msvc"

@fmt = private constant [3 x i8] c"%d\00"

declare i32 @vprintf(ptr, ptr)

define i32 @main() {
entry:
  %r = call i32 @vprintf(ptr @fmt, ptr null)
  ret i32 0
}
