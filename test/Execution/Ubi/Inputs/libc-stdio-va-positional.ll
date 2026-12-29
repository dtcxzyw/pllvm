; SPDX-License-Identifier: Apache-2.0
; vprintf cannot recover argument positions from a guest va_list.
target triple = "x86_64-unknown-linux-gnu"

%va_list = type { i32, i32, ptr, ptr }

@fmt = private constant [5 x i8] c"%1$d\00"
@ap = global %va_list { i32 0, i32 48, ptr null, ptr null }

declare i32 @vprintf(ptr, ptr)

define i32 @main() {
entry:
  %r = call i32 @vprintf(ptr @fmt, ptr @ap)
  ret i32 0
}
