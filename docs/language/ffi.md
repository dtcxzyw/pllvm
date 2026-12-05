# C Interoperability

pllvm has no runtime and no standard library. Runtime services come from libc or
the platform through the C ABI. The clang driver supplies libc, startup files,
platform libraries, and the target ABI.

pllvm has no separate FFI layer and does not mangle user symbols. A hand-written
declaration, an `importC` declaration, and an exported definition all bind
directly to the C ABI.

## Hand-written declarations

The simplest C boundary is an ordinary LLVM declaration:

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

User-written symbols keep their exact names, so `@puts` is the C symbol `puts`.
The default calling convention is the C convention; others are explicit.
Scalars, pointers, and variadics map directly to C. C++ ABIs, exceptions, and
C++ name mangling are out of scope.

Hand-written declarations are an escape hatch, not the normal C boundary. They
are not checked against a header, so you own ABI correctness. Use `importC` for
headers and `#[c_*]` for exported APIs.

Non-external definitions receive the `signext` or `zeroext` attributes that
clang's target ABI chooses for their integer parameters and returns. The same
ABI hook drives `importC` and `#[c_export]`. A hand-written `declare` gets no
implicit extension attribute; write one at the declaration and call sites when
the ABI requires it.

## Importing C headers

`importC` parses C headers with clang's C frontend and lowers declarations with
clang's target ABI information. A header with errors is rejected, because
clang's recovery AST contains error types that cannot be lowered.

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

`importC "header" as name` imports one header; a list imports several into one
namespace. `as` is required. The binding is a compile-time namespace with no
runtime symbol. Access uses the same qualification as modules: `@name.func`,
`%name.Type`, `$name.CONST`.

The namespace exposes functions and globals with exact C names, typedefs,
structs, unions, enums, target-width integer types, and simple object-like
macros. Struct layout, padding, alignment, unions, and bitfields come from
clang. Ordinary and packed structs keep named fields; unions, bitfields, and
irregular packed records use a storage layout with a byte array. Imported fields
are available to GEP and `extractvalue`/`insertvalue`.

Declarations are lowered with the target ABI, so `sret`, `byval`, `signext`,
`zeroext`, alignment, and varargs match the header. Unsupported declarations are
skipped with a warning. Function-like macros and macros that cannot be evaluated
are skipped too; that is an extra warning and is only reported with `-Wextra`.

Include paths and defines come from the package `[c]` section or the compiler's
`--c-include` and `--c-define` flags. The importer asks the clang driver for the
target configuration, so the driver's target defaults (including the Microsoft
extensions and the Visual Studio and Windows SDK include directories) apply
without restating them. Importing a header does not link a library; link flags
belong in the manifest or profile. Results are cached by header set, include
paths, defines, target, C standard, and compiler version. `importC` does not
participate in the module import graph.

A plain `importC` binding is local to its module. Use `pub importC` to put the
imported functions, globals, and types in the module interface:

```llvm
pub importC "stdio.h" as stdio
```

Another module can then `import ffi` and use `@ffi.printf` or `%ffi.Type`
without repeating the header import. Imported declarations are not re-exported
transitively.

## Exporting a C API

A C API is declared in pllvm with `#[c_*]` attributes. The compiler validates the
annotations and generates the header; the header is not maintained by hand.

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

The generated header contains the C declarations:

```c
typedef struct Pair { uint32_t a; uint32_t b; } Pair;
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
```

The annotations are:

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

`#[c_export]` uses the natural LLVM signature and derives the C prototype. When
the natural signature differs from the C ABI, the compiler generates a wrapper.
Simple scalar and pointer functions are exported directly. Struct and union
layouts are checked against the LLVM data layout; C names, field names, enum
values, and duplicate identifiers are checked while the module is built.
Templates and internal functions cannot be exported directly; wrap them in a
concrete function.

The compiler accepts scalar integers of 1, 8, 16, 32, 64, and 128 bits,
`float`, `double`, `x86_fp80` on targets whose `long double` uses x87, pointers,
non-empty structs or unions of representable fields, and fixed arrays in fields.
It rejects arrays or vectors as parameters or returns, vector types, opaque or
empty structs, target extension types, and variadic functions without a named
parameter. A rejected type is reported at compile time; there is no fallback to
`void *`.

The generated header has a deterministic include guard, includes `<stdint.h>`,
and emits `#[c_include]` lines in source order. Declarations are wrapped in
`extern "C"` for C++ consumers. The package build installs headers under
`build/<profile>/include` and records their paths in `build.json`.
`--emit-header` and `--emit-header-dir` always write a header.

### Windows DLLs

A definition marked `dllexport` is exported from a Windows DLL. Combine it with
`#[c_export]` so the generated header matches the exported symbol:

```llvm
#[c_header("mylib.h")]
#[c_export("mylib_add")]
define dllexport i32 @add(i32 %a, i32 %b) {
entry:
  %r = add i32 %a, %b
  ret i32 %r
}
```

Link the DLL with `pllvm --shared -o mylib.dll <source>`. The linker also writes
`mylib.dll.lib`, which consumers pass when linking. A declaration marked
`dllimport` imports the symbol. Package libraries can request the artifact with
`crate-type = ["dylib"]`; see [Packages](../guide/packages.md).

## The bundled libc package

The toolchain ships `pllvm.libc`, an opt-in set of declarations and constants
organized by C header. It keeps exact C symbol names and adds no wrappers.

| Module | Provides |
|---|---|
| `pllvm.libc.ctype` | `<ctype.h>` classification and case conversion. |
| `pllvm.libc.limits` | `<limits.h>` and `<stdint.h>` integer limits. |
| `pllvm.libc.string` | `<string.h>` and common POSIX/GNU string extensions. |
| `pllvm.libc.stdlib` | `<stdlib.h>` conversions, allocation, process, and environment calls. |
| `pllvm.libc.stdio` | `<stdio.h>` formatted I/O, file positioning, and POSIX extensions. |
| `pllvm.libc.math` | C99 scalar math in single and double precision. |
| `pllvm.libc.time` | `<time.h>` and POSIX clock calls. |
| `pllvm.libc.errno` | Platform-independent `errno_ptr`, `errno_get`, and `errno_set`. |
| `pllvm.libc.posix` | Process, descriptor, file, memory, and signal calls. |

Each module also exports compile-time constants such as `$EOF`, `$SEEK_SET`,
`$EXIT_SUCCESS`, `$M_PI`, `$EINVAL`, and `$SIGINT`. Platform differences are
selected with `#[cfg]`.

The declarations carry attributes such as `nounwind`, `noundef`, `willreturn`,
and `memory(...)` where the C contract permits, so LLVM can optimize calls it
does not recognize as known library functions. Math functions still need `-lm`
where libm is separate. The declarations add no bounds checks or wrappers;
callers own the usual C contracts.

The package is versioned with the compiler. Installed toolchains load library
sources from `share/pllvm/library` next to the executable; the
`PLLVM_LIBRARY_DIR` environment variable overrides that root. A missing module
is a compile error. Freestanding targets do not provide the package.
