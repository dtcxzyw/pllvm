; SPDX-License-Identifier: Apache-2.0
target datalayout = "e-m:e-p:32:32-p270:32:32-p271:32:32-p272:64:64-i128:128-f64:32:64-f80:32-n8:16:32-S128"
target triple = "i386-unknown-linux-gnu"

@buf = global [16 x i8] zeroinitializer, align 4
@fmt = private constant [11 x i8] c"random=%d\0A\00"

declare i32 @syscall(i32, ...)
declare i32 @printf(ptr, ...)

define i32 @main() {
entry:
  %n = call i32 (i32, ...) @syscall(i32 355, ptr @buf, i32 16, i32 0)
  %p = call i32 (ptr, ...) @printf(ptr @fmt, i32 %n)
  ret i32 0
}
