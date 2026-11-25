// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/LibcPackage.h"

namespace pllvm::libc {

namespace {

constexpr const char StringSource[] =
    R"pllvm(; SPDX-License-Identifier: Apache-2.0
; Declarations-only subset of <string.h>. No wrappers and exact C names.
#[cfg(target_pointer_width = "64")]
declare ptr @memmove(ptr, ptr, i64)
#[cfg(target_pointer_width = "32")]
declare ptr @memmove(ptr, ptr, i32)
#[cfg(target_pointer_width = "64")]
declare ptr @memset(ptr, i32, i64)
#[cfg(target_pointer_width = "32")]
declare ptr @memset(ptr, i32, i32)
#[cfg(target_pointer_width = "64")]
declare i32 @memcmp(ptr, ptr, i64)
#[cfg(target_pointer_width = "32")]
declare i32 @memcmp(ptr, ptr, i32)
#[cfg(target_pointer_width = "64")]
declare ptr @memchr(ptr, i32, i64)
#[cfg(target_pointer_width = "32")]
declare ptr @memchr(ptr, i32, i32)
)pllvm";

constexpr const char StdlibSource[] =
    R"pllvm(; SPDX-License-Identifier: Apache-2.0
; Declarations-only subset of <stdlib.h>. No wrappers and exact C names.
#[cfg(target_pointer_width = "64")]
declare ptr @malloc(i64)
#[cfg(target_pointer_width = "32")]
declare ptr @malloc(i32)
#[cfg(target_pointer_width = "64")]
declare ptr @calloc(i64, i64)
#[cfg(target_pointer_width = "32")]
declare ptr @calloc(i32, i32)
#[cfg(target_pointer_width = "64")]
declare ptr @realloc(ptr, i64)
#[cfg(target_pointer_width = "32")]
declare ptr @realloc(ptr, i32)
declare void @free(ptr)
declare void @exit(i32)
declare void @abort()
declare i32 @abs(i32)
; C long is 32-bit on Windows even when pointers are 64-bit.
#[cfg(target_os = "windows")]
declare i32 @labs(i32)
#[cfg(!(target_os = "windows") && target_pointer_width = "64")]
declare i64 @labs(i64)
#[cfg(!(target_os = "windows") && target_pointer_width = "32")]
declare i32 @labs(i32)
declare i64 @llabs(i64)
)pllvm";

constexpr const char StdioSource[] =
    R"pllvm(; SPDX-License-Identifier: Apache-2.0
; Declarations-only subset of <stdio.h>. No variadic format functions.
#[cfg(target_pointer_width = "64")]
declare i64 @fread(ptr, i64, i64, ptr)
#[cfg(target_pointer_width = "32")]
declare i32 @fread(ptr, i32, i32, ptr)
#[cfg(target_pointer_width = "64")]
declare i64 @fwrite(ptr, i64, i64, ptr)
#[cfg(target_pointer_width = "32")]
declare i32 @fwrite(ptr, i32, i32, ptr)
declare i32 @fflush(ptr)
declare i32 @fclose(ptr)
declare i32 @feof(ptr)
declare i32 @ferror(ptr)
declare i32 @fputc(i32, ptr)
declare i32 @putchar(i32)
@stdin = external global ptr
@stdout = external global ptr
@stderr = external global ptr
)pllvm";

constexpr const char MathSource[] =
    R"pllvm(; SPDX-License-Identifier: Apache-2.0
; Declarations-only subset of <math.h>. No wrappers and exact C names.
declare double @sqrt(double)
declare double @sin(double)
declare double @cos(double)
declare double @tan(double)
declare double @asin(double)
declare double @acos(double)
declare double @atan(double)
declare double @atan2(double, double)
declare double @pow(double, double)
declare double @exp(double)
declare double @log(double)
declare double @log2(double)
declare double @log10(double)
declare double @floor(double)
declare double @ceil(double)
declare double @trunc(double)
declare double @round(double)
declare double @fabs(double)
declare double @fmod(double, double)
declare double @copysign(double, double)
)pllvm";

constexpr const char TimeSource[] =
    R"pllvm(; SPDX-License-Identifier: Apache-2.0
; Declarations-only subset of <time.h>. No wrappers and exact C names.
; time_t is 64-bit on Windows for both pointer widths and follows the C long
; width elsewhere. clock_t is a C long, which stays 32-bit on 64-bit Windows.
#[cfg(target_os = "windows")]
%time_t = type i64
#[cfg(!(target_os = "windows") && target_pointer_width = "64")]
%time_t = type i64
#[cfg(!(target_os = "windows") && target_pointer_width = "32")]
%time_t = type i32
#[cfg(target_os = "windows")]
%clock_t = type i32
#[cfg(!(target_os = "windows") && target_pointer_width = "64")]
%clock_t = type i64
#[cfg(!(target_os = "windows") && target_pointer_width = "32")]
%clock_t = type i32
#[cfg(target_pointer_width = "64")]
declare %time_t @time(ptr)
#[cfg(target_pointer_width = "32")]
declare %time_t @time(ptr)
declare %clock_t @clock()
#[cfg(target_pointer_width = "64")]
declare double @difftime(%time_t, %time_t)
#[cfg(target_pointer_width = "32")]
declare double @difftime(%time_t, %time_t)
)pllvm";

constexpr const char ErrnoSource[] =
    R"pllvm(; SPDX-License-Identifier: Apache-2.0
; Declarations-only errno access. errno is a macro in C, so the underlying
; accessor is declared instead of assuming a public data symbol.
#[cfg(target_os = "linux")]
declare ptr @__errno_location()
#[cfg(target_os = "darwin")]
declare ptr @__error()
#[cfg(target_os = "windows")]
declare ptr @_errno()
)pllvm";

constexpr const char PosixSource[] =
    R"pllvm(; SPDX-License-Identifier: Apache-2.0
; Declarations-only subset of POSIX <unistd.h>. No wrappers.
#[cfg(target_pointer_width = "64")]
%ssize_t = type i64
#[cfg(target_pointer_width = "32")]
%ssize_t = type i32
#[cfg(target_pointer_width = "64")]
%iovec = type { ptr, i64 }
#[cfg(target_pointer_width = "32")]
%iovec = type { ptr, i32 }
#[cfg(target_pointer_width = "64")]
%timespec = type { i64, i64 }
#[cfg(target_pointer_width = "32")]
%timespec = type { i32, i32 }
declare %ssize_t @read(i32, ptr, %ssize_t)
declare %ssize_t @write(i32, ptr, %ssize_t)
declare i32 @close(i32)
declare %ssize_t @lseek(i32, %ssize_t, i32)
declare i32 @dup(i32)
declare i32 @dup2(i32, i32)
declare i32 @pipe(ptr)
declare i32 @getpid()
#[cfg(target_os == "linux" || target_os == "darwin")]
declare %ssize_t @pread(i32, ptr, %ssize_t, %ssize_t)
#[cfg(target_os == "linux" || target_os == "darwin")]
declare %ssize_t @pwrite(i32, ptr, %ssize_t, %ssize_t)
#[cfg(target_os == "linux" || target_os == "darwin")]
declare %ssize_t @readv(i32, ptr, i32)
#[cfg(target_os == "linux" || target_os == "darwin")]
declare %ssize_t @writev(i32, ptr, i32)
#[cfg(target_os == "linux" || target_os == "darwin")]
declare i32 @nanosleep(ptr, ptr)
)pllvm";

} // namespace

bool isLibcPackage(llvm::StringRef ModulePath) {
  return ModulePath.starts_with("pllvm.libc.");
}

llvm::StringRef getLibcPackageSource(llvm::StringRef ModulePath) {
  llvm::StringRef Area = ModulePath.rsplit('.').second;
  if (Area == "string")
    return StringSource;
  if (Area == "stdlib")
    return StdlibSource;
  if (Area == "stdio")
    return StdioSource;
  if (Area == "math")
    return MathSource;
  if (Area == "time")
    return TimeSource;
  if (Area == "errno")
    return ErrnoSource;
  if (Area == "posix")
    return PosixSource;
  return {};
}

} // namespace pllvm::libc
