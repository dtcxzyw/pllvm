# Modules and Imports

## One file, one module

Every `.pll` file is one compilation unit and one LLVM module. Inside a package,
the module path comes from the source path below the package source root:

```text
src/util.pll          util
src/kernel/store.pll  kernel.store
src/lib.pll           <package>
```

Across packages, the path is `<package>.<module>`. A package's library root uses
the package name alone. Module path segments contain letters, digits, `_`, and
`-`; empty segments are rejected.

An import may use the full path (`import kernel.store`) or, when the final stem
is unique, just the stem (`import store`). A bare stem that names two modules is
an ambiguity error; use the full path. One source file maps to exactly one module
path, and two sources may share a stem in different directories.

The compiler also sets the module identifier and source filename from the module
path. A package may use `lib.pll` or `root.pll` for its root module.

## Imports

An import loads a module interface, not runtime bodies. It brings top-level meta
items and external runtime signatures into scope; the compiler emits
declarations for imported symbols and clang links the defining objects. A
linking build compiles each dependency into its own object; bodies are never
merged into the importer.

```llvm
import util
import foo
import foo.util
import foo.util::{Pair, add as plus}
import foo.util as u
import foo.util::*
```

- `import util` resolves a module in the current package.
- `import foo` loads the root module of dependency package `foo`.
- `import foo.util` loads a specific module.
- `::{...}` imports selected names unqualified; `as` aliases a module or name.
- `::*` is the explicit glob form. Name collisions are errors.
- Import cycles are rejected.

Runtime definitions are not re-exported transitively. If a module imports a
function, a third module cannot use that name through the importer unless the
first module re-exports an explicit declaration. `importC` is separate from the
module graph; see [C interoperability](ffi.md).

## Visibility and linkage

There is no `export` keyword. Visibility follows LLVM linkage:

- A definition with external linkage is visible to importers.
- `internal` and `private` definitions are module-local and absent from the
  interface.
- A `declare` is a local reference unless it is marked `pub declare`.
- `pub importC` re-exports the declarations it imports; a plain `importC` does
  not.
- All top-level meta items are visible to importers. There is no separate
  visibility keyword for meta items.

A `linkonce_odr` definition marked `alwaysinline` is carried in the interface.
Importers emit a local copy and inline its calls, so the defining object is not
needed at link time. The body may reference external declarations but cannot
reference an `internal` or `private` function, global, or alias. The compiler
rejects such a definition instead of leaving importers with an undeclared
symbol.

## Re-exported declarations

A `declare` is local by default. Prefix it with `pub` to put it in the interface:

```llvm
; ffi.pll
pub declare i32 @puts(ptr)
```

```llvm
; main.pll
import ffi::{puts}
```

An external global uses the same prefix: `pub @errno = external global i32`.

`pub importC "header.h" as c` re-exports the functions, globals, and types that
the C import created, including aggregate ABI wrappers. Re-exported C names stay
qualified: after `import ffi`, call `@ffi.puts` and use `%ffi.Point`.

A declaration referenced by a `linkonce_odr` `alwaysinline` body is also
exported, because that body is copied into importers. Declarations imported from
another module are never re-exported by the importer.

## Qualified names and link names

Imported items are qualified in source:

| Item | Qualified form |
|---|---|
| Function or global | `@foo.util.add` |
| Template | `@foo.util.id` |
| Template instantiation | `@foo.util.id<i32>` |
| Macro | `@foo.util.twice!(...)` |
| Type | `%foo.util.Pair` |
| Constant | `$foo.util.MASK` |
| Meta function | `@foo.util.meta_fn` |

The qualifier is a compile-time namespace. User-written runtime symbols keep
their exact link names: `@foo.util.add` resolves to the symbol `add`. Two
imported modules that define `@add` therefore conflict at compile or link time,
as in C.

Template instantiations are the exception. A template from module `foo.util`
produces `linkonce_odr` symbols built from the defining module path, name, and
canonical arguments:

```text
_pllvm_v3_8foo.util_2id_T_i32_
```

The `_pllvm_` prefix is reserved for compiler-generated symbols. Mangled names
are part of the ABI, and interfaces record the mangling version. Use
`pllvm demangle <symbol>` to read a mangled name.

## Interfaces

A module interface records the format and version, module path, target triple,
data layout, configuration flags, and mangling version. It carries named types,
meta items (templates, meta functions, macros), evaluated constants, visible
functions and globals, and attribute records. With a linking build, the driver
also compiles each dependency into its own object.

The compiler parses an imported source's top level to extract its interface.
A `.plli` cache may be written to avoid reparsing. Cache entries are
target-and-configuration specific and record the source hash plus every imported
interface hash; a stale entry falls back to source. An explicitly supplied
interface must match the format version, LLVM major version, module path,
mangling version, target triple, and data layout. `pllvm iface dump <module>`
prints an interface for debugging.

## Search paths

The compiler accepts `-I <dir>` for module search and
`--package <name>=<dir>` to map a dependency package to its interface or source
root. The package tool supplies these mappings; the compiler itself needs no
manifest.

If `src/kernel/hash.pll` and `src/runtime/hash.pll` both exist, `import hash`
reports an ambiguity and `import kernel.hash` or `import runtime.hash` selects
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

A module that references `@__FILE__` gets a private constant global with the
module's source path. It is the IR equivalent of C's `__FILE__` and can be passed
where a NUL-terminated `ptr` is expected:

```llvm
declare i32 @puts(ptr)

define i32 @main() {
entry:
  %r = call i32 @puts(ptr @__FILE__)
  ret i32 %r
}
```

If the module defines `@__FILE__` itself, that definition wins. The global is
emitted only when mentioned. `__LINE__` and `__func__` are frontend concerns.
