; SPDX-License-Identifier: Apache-2.0
target datalayout = "e-m:e-p:32:32-p270:32:32-p271:32:32-p272:64:64-i128:128-f64:32:64-f80:32-n8:16:32-S128"
target triple = "i386-unknown-linux-gnu"


@fmt = private constant [8 x i8] c"sum=%d\0A\00"

declare i32 @printf(ptr, ...)
declare void @llvm.va_start.p0(ptr)
declare void @llvm.va_end.p0(ptr)
declare void @llvm.va_copy.p0(ptr, ptr)

define internal i32 @sum(i32 %n, ...) {
entry:
  %ap = alloca ptr, align 4
  call void @llvm.va_start.p0(ptr %ap)
  br label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %i1, %loop ]
  %s = phi i32 [ 0, %entry ], [ %s1, %loop ]
  %v = va_arg ptr %ap, i32
  %s1 = add i32 %s, %v
  %i1 = add i32 %i, 1
  %done = icmp eq i32 %i1, %n
  br i1 %done, label %exit, label %loop

exit:
  call void @llvm.va_end.p0(ptr %ap)
  ret i32 %s1
}

define internal i32 @copy(i32 %n, ...) {
entry:
  %ap = alloca ptr, align 4
  %ap2 = alloca ptr, align 4
  call void @llvm.va_start.p0(ptr %ap)
  %a = va_arg ptr %ap, i32
  call void @llvm.va_copy.p0(ptr %ap2, ptr %ap)
  %b = va_arg ptr %ap2, i32
  call void @llvm.va_end.p0(ptr %ap)
  call void @llvm.va_end.p0(ptr %ap2)
  %r = add i32 %a, %b
  ret i32 %r
}

define i32 @main() {
entry:
  %a = call i32 (i32, ...) @sum(i32 4, i32 1, i32 2, i32 3, i32 4)
  %p1 = call i32 (ptr, ...) @printf(ptr @fmt, i32 %a)
  %b = call i32 (i32, ...) @copy(i32 2, i32 10, i32 20)
  %p2 = call i32 (ptr, ...) @printf(ptr @fmt, i32 %b)
  ret i32 0
}
