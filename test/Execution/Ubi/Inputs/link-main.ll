@fmt = private constant [10 x i8] c"value=%d\0A\00"

declare i32 @printf(ptr, ...)
declare i32 @helper()

define i32 @main() {
entry:
  %v = call i32 @helper()
  %r = call i32 (ptr, ...) @printf(ptr @fmt, i32 %v)
  ret i32 0
}
