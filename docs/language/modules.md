# Modules and Imports

A module is the unit pllvm compiles, imports, and links. Each `.pll` file
becomes one module, and its name comes from the file's path inside the package.

## From files to module names

A package's source root determines the first part of every module path:

```text
src/util.pll          util
src/kernel/store.pll  kernel.store
src/lib.pll           <package>
```

Across packages, the prefix is the package name, so `foo`'s `util` module is
`foo.util`. The library root of a package uses the package name on its own.
Module path segments contain letters, digits, `_`, and `-`; empty segments are
rejected.

You can import a module by its full path, or by its final stem when that stem is
unique inside the package. If two directories both contain a `store.pll`,
`import store` is ambiguous and you need `import kernel.store` or
`import runtime.store`.

The module path also supplies the LLVM module identifier and source filename.
A package may call its root module `lib.pll` or `root.pll`.

The `pllvm` package name is reserved for the library shipped with the
toolchain. Its source root is the installed `library/` directory, so
`library/libc/string.pll` is `pllvm.libc.string`. A new `library/alloc.pll`
becomes `pllvm.alloc` without a driver change. `pllvm.meta` is the compiler
intrinsic namespace and is not a source package.

## Imports

When you import a module, you get its interface, not its runtime code. The
interface exposes top-level meta items and declarations. The compiler turns
imported function references into declarations, and clang links them against
the object that defines them. A linking build compiles each dependency into its
own object; imported bodies are never merged into the importing module.

```llvm
import util
import foo
import foo.util
import foo.util::{Pair, add as plus}
import foo.util as u
import foo.util::*
```

- `import util` finds a module in the current package.
- `import foo` loads the root module of dependency package `foo`.
- `import foo.util` loads a specific module.
- `::{...}` imports selected names without qualification; `as` aliases a module
  or a name.
- `::*` is the explicit glob form. A collision is an error.
- Import cycles are rejected.

Imports do not re-export runtime definitions. If module A imports a function
from module B, module C cannot reach that function through A unless A
re-exports a declaration of its own. `importC` is separate from the module graph;
see [C interoperability](ffi.md).

## Visibility and linkage

pllvm has no `export` keyword. What importers can see follows LLVM linkage:

- A definition with external linkage is visible to importers.
- `internal` and `private` definitions stay inside their module and do not
  appear in the interface.
- A `declare` is a local reference unless it is written `pub declare`.
- `pub importC` re-exports the declarations created by that C import; a plain
  `importC` leaves them local.
- All top-level meta items are visible to importers. Meta items have no separate
  visibility keyword.

A `linkonce_odr` definition marked `alwaysinline` is carried in the interface.
Importers emit a local copy and inline its calls, so the defining object is not
needed at link time. The body may reference external declarations, but it cannot
reference an `internal` or `private` function, global, or alias. The compiler
rejects such a definition instead of leaving every importer with an undeclared
symbol.

A `linkonce` or `linkonce_odr` function or global gets a COMDAT automatically on
ELF and COFF targets: pllvm names the group after the symbol and uses the `any`
selection kind. Do not spell out a `comdat` for those symbols. Mach-O has no
COMDAT sections, so the symbol is emitted as written.

## Re-exported declarations

A declaration is local by default. Add `pub` to put it in the interface:

```llvm
; ffi.pll
pub declare i32 @puts(ptr)
```

```llvm
; main.pll
import ffi::{puts}
```

External globals use the same prefix: `pub @errno = external global i32`.

`pub importC "header.h" as c` re-exports the functions, globals, and types
created by the C import, including aggregate ABI wrappers. Re-exported C names
stay qualified: after `import ffi`, call `@ffi.puts` and use `%ffi.Point`.

A declaration referenced by a `linkonce_odr` `alwaysinline` body is exported as
well, because that body is copied into importers. Declarations that were
themselves imported are never re-exported.

## Qualified names and link names

Imported items use a qualified form in source:

| Item | Qualified form |
|---|---|
| Function or global | `@foo.util.add` |
| Template | `@foo.util.id` |
| Template instantiation | `@foo.util.id<i32>` |
| Macro | `@foo.util.twice!(...)` |
| Type | `%foo.util.Pair` |
| Constant | `$foo.util.MASK` |
| Meta function | `@foo.util.meta_fn` |

The qualifier is only a compile-time namespace. User-written runtime symbols
keep their exact link names, so `@foo.util.add` becomes the symbol `add`. Two
imported modules that both define `@add` therefore collide at compile or link
time, just as they would in C.

Template instantiations are the exception. A template from module `foo.util`
produces a `linkonce_odr` symbol built from the defining module path, the
template name, and the canonical arguments:

```text
_pllvm_v3_8foo.util_2id_T_i32_
```

The `_pllvm_` prefix is reserved for compiler-generated symbols. Mangled names
are part of the ABI, and interfaces record the mangling version. You can read
one with `pllvm demangle <symbol>`.

## Interfaces

A module interface records the format and version, module path, target triple,
data layout, configuration flags, and mangling version. It carries named types,
meta items such as templates and macros, evaluated constants, visible functions
and globals, and attribute records. In a linking build, the driver also compiles
each dependency into an object.

The compiler extracts an interface by parsing the imported source's top level.
It may cache the result in a `.plli` file to avoid reparsing. Cache entries are
specific to a target and configuration and include the source hash plus every
imported interface hash. A stale entry falls back to the source.

An explicitly supplied interface must match the format version, LLVM major
version, module path, mangling version, target triple, and data layout.
`pllvm iface dump <module>` prints an interface for debugging.

## Search paths

The compiler accepts `-I <dir>` for module search and
`--package <name>=<dir>` to map a dependency package to its interface or source
root. The package tool supplies these mappings; the compiler itself needs no
manifest.

If `src/kernel/hash.pll` and `src/runtime/hash.pll` both exist, `import hash`
reports an ambiguity. Use `import kernel.hash` or `import runtime.hash` to pick
one.

## Example

Package `foo`, root module:

```llvm
%Pair = type { i32, i64 }
const $MASK = i64 (1 << 20) - 1

template define T @id<T>(T %x) {
entry:
  ret T %x
}

define i32 @add(i32 %a, i32 %b) {
entry:
  %r = add i32 %a, %b
  ret i32 %r
}
```

Package `bar`, root module:

```llvm
import foo::{add, id}
import foo as f

define i32 @main() {
entry:
  %x = call i32 @add(i32 1, i32 2)
  %y = call i32 @f.id<i32>(i32 %x)
  ret i32 %y
}
```

`add` and `main` keep their link names. The instantiation of `id<i32>` is
emitted as `_pllvm_v3_3foo_2id_T_i32_` with `linkonce_odr`.

## Built-in module globals

A module that mentions `@__FILE__` gets a private constant global containing the
module's source path. It works like C's `__FILE__` and can be passed where a
NUL-terminated `ptr` is expected:

```llvm
declare i32 @puts(ptr)

define i32 @main() {
entry:
  %r = call i32 @puts(ptr @__FILE__)
  ret i32 %r
}
```

If the module defines `@__FILE__` itself, that definition takes precedence. The
global is emitted only when mentioned. `__LINE__` and `__func__` are frontend
concerns.
