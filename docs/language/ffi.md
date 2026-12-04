# C Interoperability

pllvm has no runtime and no standard library. Runtime services come from libc or
the platform through the C ABI. The clang driver supplies libc, startup files,
platform libraries, and the target ABI.

There is no separate FFI layer and no name mangling for user symbols. A
hand-written declaration, an `importC` declaration, and an exported definition
all bind directly to the C ABI.

## Hand-written declarations

The simplest interface is an ordinary LLVM declaration:

```llvm
declare ptr @malloc(i64)
declare void @free(ptr)
declare i32 @puts(ptr)

@msg = private unnamed_addr constant [6 x i8] c"hello\0A"

define i32 @main() {
entry:
  %p = call ptr @malloc(i64 16)
  %r = call i32 @puts(ptr @msg)
  call void @free(ptr %p)
  ret i32 0
}
```

User-written symbols keep their exact names, so `@puts` is the C symbol `puts`
and `@main` is the entry point. The default calling convention is the C calling
convention; other conventions are explicit. Scalars, pointers, and variadics map
directly to C. C++ ABI, exceptions, and C++ name mangling are out of scope.

Hand-written declarations are an escape hatch, not the normal C boundary. They
are not validated against a C header, so the user owns ABI correctness. Use
`importC` for C headers and `#[c_*]` for exported C APIs. If a C function needs
different behavior, keep its generated declaration at the boundary and write a
pllvm wrapper behind it instead of changing ABI attributes by hand.

Non-external definitions get the `signext` or `zeroext` attributes that
clang's target ABI selects for their integer parameters and returns—including
32-bit integers on targets such as riscv64 and ppc64 that extend values to
their wider registers. The same ABI hook drives `importC` and `#[c_export]` at
C boundaries, and the attributes are recorded in pllvm interfaces so importers
see the same convention. A hand-written `declare` gets no implicit extension
attribute; if it needs one, write it at the declaration and call sites.

Extension attributes are target-specific. A cross-target hand-written
declaration may need `#[cfg(...)]` or, preferably, `importC`.

Target attributes are codegen settings, not C ABI facts. `importC` and
`#[c_export]` use the build target; target-specific ABI attributes come from ABI
lowering. Use a wrapper if a C-facing function needs different target settings.

## Importing C headers

`importC` parses C headers with clang's C frontend and lowers declarations with
clang's target ABI information. A header that produces any error is rejected,
because clang's recovery AST contains error types that cannot be lowered.
A header whose parse exhausts the stack is reported as an error instead of
crashing the compiler. If a
declaration uses an ABI shape that cannot be represented but its logical
signature consists of first-class values, the importer emits a `C ABI fallback`
warning and keeps the logical signature; that call may not match the C
compiler's calling convention. Declarations with an unrepresentable signature,
such as a function that takes an incomplete record by value, or that use a C
type with no pllvm representation, are skipped with a warning.

```llvm
importC "stdio.h" as stdio
importC ["string.h", "stdlib.h"] as libc

@fmt = private unnamed_addr constant [4 x i8] c"%d\0A\00"

define i32 @main() {
entry:
  %p = call ptr @libc.malloc(i64 16)
  %r = call i32 @stdio.printf(ptr @fmt, i32 42)
  call void @libc.free(ptr %p)
  ret i32 0
}
```

`importC "header" as name` imports one header;
`importC [headers] as name` imports several into one namespace. `as` is
required, and the binding is a compile-time namespace with no runtime symbol.
Access uses the same qualification as modules: `@name.func`, `%name.Type`,
`$name.CONST`.

The namespace exposes function and global declarations with exact C names,
typedefs, structs, unions, enums, target-width integer types, and simple
object-like integer, character, and string macros. Struct layout, padding,
alignment, unions, and bitfields come from clang's record layout. Ordinary and
packed structs keep named fields; unions, bitfields, and irregular packed
records use a storage layout whose first field is a byte array and whose
alignment is restored by a zero-length array of an integer or vector type.
Field names are also
available to GEP and `extractvalue`/`insertvalue`, so imported struct accesses
can use `i32 .field` instead of a positional index. Declarations
are lowered with clang's target ABI information, so `sret`, `byval`, `signext`,
`zeroext`, alignment, and varargs match the C header. Calls to imported
functions apply the imported extension attributes. Function-like macros and
macros that cannot be evaluated are skipped with a diagnostic.

Include paths and defines come from the package `[c]` section or the compiler's
`--c-include` and `--c-define` flags. Importing a header does not link a
library; link flags belong in the package manifest or profile. Results are
cached by header set, include paths, defines, target, C standard, and compiler
version. `importC` does not participate in the module import graph.

A plain `importC` binding is local to its module. Use
`pub importC "header.h" as c` to put the imported functions, globals, and types
in the module interface, so another module can `import ffi` and use `@ffi.name`
or `%ffi.Type` without repeating the header import. Aggregate returns and
parameters carry a linkable ABI wrapper. Imported declarations are not
re-exported transitively.

## Exporting a C API

A C API is declared in pllvm with `#[c_*]` attributes. The compiler validates
the annotations and generates the header; the header is not maintained by hand.

```llvm
#[c_header("mylib.h")]
#[c_include("<stddef.h>")]

#[c_struct("Pair", { a: u32, b: u32 })]
%Pair = type { i32, i32 }

#[c_typedef("handle_t", ptr)]
%handle = type ptr

#[c_export]
define i32 @add(i32 %a, i32 %b) {
entry:
  %r = add i32 %a, %b
  ret i32 %r
}

#[c_export]
define %Pair @make_pair(i32 %a, i32 %b) {
entry:
  %p = insertvalue %Pair undef, i32 %a, 0
  %q = insertvalue %Pair %p, i32 %b, 1
  ret %Pair %q
}

#[c_global]
@counter = global i32 0
```

Generated `mylib.h`:

```c
/* Generated by pllvm. Do not edit. */
#ifndef MYLIB_H
#define MYLIB_H

#include <stdint.h>
#include <stddef.h>

typedef struct Pair { uint32_t a; uint32_t b;} Pair;
typedef void *handle_t;

#ifdef __cplusplus
extern "C" {
#endif

int32_t add(int32_t a, int32_t b);
Pair make_pair(int32_t a, int32_t b);
extern int32_t counter;

#ifdef __cplusplus
}
#endif

#endif
```

Annotations:

| Annotation | Meaning |
|---|---|
| `#[c_header("name.h")]` | Output header name; at most one per module. Default is `<module>.h`. |
| `#[c_include("...")]` | Extra include line in the generated header. |
| `#[c_struct("Name", { field: ctype, ... })]` | C struct for a named LLVM type. |
| `#[c_union("Name", { ... })]` | C union; size and alignment are validated. |
| `#[c_enum("Name", { A = 0, ... })]` | C enum; values and underlying type are validated. |
| `#[c_typedef("Name", ctype)]` | C typedef for a named LLVM type. |
| `#[c_export]` / `#[c_export("name")]` | Function belongs to the C API. |
| `#[c_global]` / `#[c_global("name")]` | Global belongs to the C API. |

C type syntax inside annotations includes `i8`..`i64`, `u8`..`u64`, `char`,
`uchar`, `f32`, `f64`, `bool`, `usize`, `isize`, `void`, `ptr`, `ptr<T>`,
`[N x T]`, `%Name`, and bitfields as `field: ctype @ bits`.

`#[c_export]` uses the natural LLVM signature and derives the C prototype.
When the natural signature differs from the C ABI, the compiler generates a
C-ABI wrapper; simple scalar and pointer functions are exported directly.
Struct and union layouts are computed with clang's target ABI and checked
against the LLVM data layout; bitfield widths and record sizes are validated the
same way. C names, field names, enum values, and duplicate C identifiers are
checked while the module is built. Templates and internal functions cannot be
exported directly; wrap them in a concrete function.

C export accepts scalar integers of 1, 8, 16, 32, 64, and 128 bits,
`float`, `double`, `x86_fp80` on targets whose `long double` uses the x87
format, pointers, non-empty structs or unions of representable fields, and
fixed arrays in fields. It rejects arrays or vectors as parameters or returns,
vector types, opaque structs, empty structs, target extension types, and
variadic functions without a named parameter, because C has no matching
parameter or return convention. The generated wrapper reports the rejected
type during compilation; it never falls back to `void *`.

The generated header has a deterministic include guard derived from its file
name and always includes `<stdint.h>`. `#[c_include]` lines follow it in source
order, and duplicate includes are emitted once. Function and global
declarations are wrapped in `extern "C"` for C++ consumers. The package build
installs headers under `build/<profile>/include` and records their paths in
`build.json`. `--emit-header <file>` and `--emit-header-dir` always write a
header, so a module with no C API gets one containing only the guard and the
standard include; the automatic header next to an object is written only when
the module declares a C API.

## The bundled libc package

The toolchain ships `pllvm.libc`, an opt-in set of declarations and constants
organized by C header or area. It keeps exact C symbol names, adds no wrappers,
and covers the C library plus the common POSIX surface.

- `pllvm.libc.ctype` provides `<ctype.h>`: classification predicates,
  case conversion, and the ASCII helpers.
- `pllvm.libc.limits` provides the `<limits.h>` and `<stdint.h>` integer
  limits, including the pointer-width and C `long` variants.
- `pllvm.libc.string` provides `<string.h>`, including `memcpy` and the `str*`
  functions, the common POSIX and GNU extensions, and the wide-string calls.
- `pllvm.libc.stdlib` provides `<stdlib.h>`: numeric conversions, random
  numbers, allocation, process exit and environment access, searching and
  sorting, integer arithmetic, and the multibyte and wide-character
  conversions, plus `posix_memalign`, `setenv`, `realpath`, and the temporary
  file helpers.
- `pllvm.libc.stdio` provides `<stdio.h>`, including the variadic formatted
  I/O families, the file-positioning calls, and the wide-character I/O calls,
  plus POSIX extensions such as `getline`, `popen`, `dprintf`, and the
  unlocked character calls.
- `pllvm.libc.math` provides the C99 scalar math functions in single and
  double precision, covering the exponential, logarithmic, trigonometric,
  hyperbolic, error, gamma, rounding, remainder, and decomposition families.
  The long double variants are not provided.
- `pllvm.libc.time` provides `<time.h>`, including the calendar conversions,
  narrow and wide formatting, and the POSIX clock calls. Structs such as `tm`
  and `timespec` stay opaque pointers.
- `pllvm.libc.errno` provides platform-selected access through
  `__errno_location` on Linux, `__error` on Darwin, and `_errno` on Windows.
  The `errno_ptr`, `errno_get`, and `errno_set` helpers are `linkonce_odr`
  definitions marked `alwaysinline`. The module interface carries their
  source, so every importing module emits and inlines its own copy. The
  platform accessor (`__errno_location` on Linux, `__error` on Darwin,
  `_errno` on Windows) is declared `nounwind memory(none)`, matching its C
  header, so repeated calls to the accessor fold to one pointer. The value
  itself is read and written by `errno_get` and `errno_set`, which are
  `nounwind` but not `memory(none)`:

  ```llvm
  import pllvm.libc.errno

  call void @errno_set(i32 22)
  %value = call i32 @errno_get()
  ```
- `pllvm.libc.posix` provides the POSIX process, descriptor, file, memory,
  and signal surface from `<unistd.h>`, `<fcntl.h>`, `<sys/stat.h>`,
  `<sys/mman.h>`, `<sys/wait.h>`, and `<signal.h>`. Structs stay opaque
  pointers.

Each area also exports its compile-time constants, such as `$EOF`,
`$SEEK_SET`, `$EXIT_SUCCESS`, `$M_PI`, `$CLOCK_MONOTONIC`, `$EINVAL`,
`$O_CREAT`, `$SIGINT`, `$PROT_READ`, `$AF_INET`, and `$INT_MAX`, plus
pointer-valued constants such as `$SIG_DFL`, `$SIG_IGN`, `$SIG_ERR`, and
`$MAP_FAILED`, and the integer `$RTLD_*` flags. Values that differ between
platforms are selected with `#[cfg]`.

The declarations carry `nocallback`, `nofree`, `nounwind`, `noundef`,
`willreturn`, `memory(...)`, and parameter `captures(none)` attributes where
the C contract permits. This lets the optimizer reason about functions that LLVM's
`LibFunc_*` set does not recognize. Functions that invoke user callbacks,
block without a return guarantee, or run arbitrary initializers keep
conservative attributes.

The math module declares the single- and double-precision C functions; link
`-lm` on platforms where libm is a separate library. The declarations describe
the platform C ABI; they add no bounds checks or wrappers, so callers own the
usual C contracts for pointers, lengths, formats, and file descriptors.

The package is versioned with the compiler. Platform-specific declarations are
selected with `#[cfg]`, and pointer-sized types are computed from
`@pllvm.target_pointer_width()` when the module is resolved. Freestanding
targets do not provide it.
