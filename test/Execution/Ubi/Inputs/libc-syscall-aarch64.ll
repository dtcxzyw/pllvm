; SPDX-License-Identifier: Apache-2.0
target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@buf = global [16 x i8] zeroinitializer, align 8
@fmt = private constant [11 x i8] c"random=%d\0A\00"

declare i64 @syscall(i64, ...)
declare i32 @printf(ptr, ...)

define i32 @main() {
entry:
  %n = call i64 (i64, ...) @syscall(i64 278, ptr @buf, i64 16, i32 0)
  %n32 = trunc i64 %n to i32
  %p = call i32 (ptr, ...) @printf(ptr @fmt, i32 %n32)
  ret i32 0
}
