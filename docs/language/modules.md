# Modules, Imports, and Link Names

## One file, one module

Every `.pll` file is one compilation unit and one LLVM module. Within a package,
the file stem is the module name: `src/util.pll` is module `util`. Across
packages, the module path is `<package>.<module>`; a package's library root uses
the package name alone.

The compiler receives `--module-path foo.util` for the module it compiles.
Interfaces record the full module path. The compiler also sets the module
identifier and source filename from the module path and source file. Module
path segments contain letters, digits, `_`, and `-`; empty segments are
rejected. The final segment is the file stem, except for the package-root files
`lib.pll`, `root.pll`, and `main.pll`. One source file maps to one module path:
two sources resolving to the same module path, or one source resolving to two
module paths, are errors.

## Imports

An import loads a module interface, not runtime bodies or object code. It brings
in top-level meta items and external runtime signatures; the compiler emits
declarations for imported symbols, and clang links the defining objects.

```llvm
import util
import foo
import foo.util
import foo.util::{Pair, add as plus}
import foo.util as u
import foo.util::*
```

- `import util` resolves a module in the current package.
- `import foo` loads the dependency package's root module.
- `import foo.util` loads a specific module from a dependency package.
- `::{...}` imports selected names unqualified; `as` aliases a module or name.
- `::*` imports all visible names; collisions are errors.
- There are no re-exports. Write a wrapper instead.
- Import cycles are rejected.

`importC` is separate from the module graph and imports C headers. See
[C interoperability](ffi.md).

## Visibility and linkage

There is no `export` keyword. Visibility follows LLVM linkage:

- A runtime definition with external linkage is visible to importers.
- `internal` and `private` definitions are module-local and absent from the
  interface.
- `declare` statements are local references and are not re-exported.
- Imported names are not re-exported.
- All top-level meta items are visible to importers. There is no separate
  visibility keyword for meta items.

## Qualified names and link names

Imported modules qualify items in source:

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
their exact link names: `@foo.util.add` resolves to the symbol `add`, not to a
mangled name. Two imported modules that define `@add` therefore conflict at
compile time or link time, as in C.

The one automatic mangling is template instantiation. A template defined in
module `foo.util` produces `linkonce_odr` symbols built from its defining module
path, name, and canonical arguments:

```
_pllvm_v1_8foo.util_2id__T_i32
```

The `_pllvm_` prefix is reserved for compiler-generated symbols. Mangled names
are part of the ABI; interfaces record the mangling version.

Template argument encoding uses `T_` for types, `C_` for integer constants,
`F_` for floating-point bit patterns, and `S_` for strings. Length prefixes make
identifiers self-delimiting. Free functions in a module keep their exact names;
only template instantiations are mangled.

## Interfaces

A module interface contains its format and version header, package and module
path, target triple, data layout, configuration flags, target attributes for
visible non-external functions, visible names and their link names, external
declarations, meta items, and evaluated constants.

The baseline implementation parses the imported source's top level and extracts
the interface without emitting code. A `.plli` cache may be written to avoid
reparsing. It is target- and configuration-specific; a mismatch falls back to
source. `pllvm iface dump <module>` prints an interface for debugging.

## Search paths

The compiler accepts `-I <dir>` for module search and
`--package <name>=<dir>` to map a dependency package to its interface or source
root. A build tool supplies these mappings; the compiler itself requires no
manifest and downloads nothing.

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

`add` and `main` keep their exact link names. The instantiation of `id<i32>` is
emitted as `_pllvm_v1_3foo_2id__T_i32` with `linkonce_odr`.
