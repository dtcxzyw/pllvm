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
declarations for imported symbols, and clang links the defining objects. In a
linking build, the driver compiles each resolved dependency into its own object
and links those objects; dependency bodies are never merged into the importing
module.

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
- `import foo.util` loads a specific module and makes its visible names
  available qualified or unqualified.
- `::{...}` imports selected names unqualified; `as` aliases a module or name.
- `::*` is the explicit glob spelling for all visible names; collisions are
  errors.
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
- A `linkonce_odr` definition marked `alwaysinline` is carried in the module
  interface. Importers emit a local copy and inline its calls, so the defining
  module's object is not needed at link time. The body may reference external
  declarations, but it cannot reference an `internal` or `private` function,
  global, or alias: those symbols are not carried in the interface. The
  compiler rejects such a definition at the reference instead of leaving every
  importer with an undeclared symbol.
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
_pllvm_v3_8foo.util_2id_T_i32_
```

The `_pllvm_` prefix is reserved for compiler-generated symbols. Mangled names
are part of the ABI; interfaces record the mangling version.

The encoding is:

```
_pllvm_v3_ <module-len> <module> _ <name-len> <name> _ <argument>*
```

Type arguments use `T_` followed by a self-delimiting type encoding and `_`:
`v` void, `iN` integer, `yN` byte, `z` x86_amx,
`h`/`b`/`f`/`d`/`x`/`q`/`r` floating-point kinds,
`p<as>` opaque pointers (address space only), `aN_T` arrays,
`wN_T`/`WN_T` fixed/scalable vectors,
`s<len(module)>_<module>_<len(Name)>_Name` opaque named structs,
appending `_S<count>_<field>...` for sized named structs (use `P` for packed),
`tS<count>_...`/`tP<count>_...` unpacked/packed anonymous structs,
`F<result>_<count>_<parameter>..._<vararg>` function types, `l` label,
`k` token, `m` metadata, and
`e<len(name)>_name_<count>_<parameter>..._<ints>` target extension types. Value
arguments use `C<bits>_<n?>decimal_` for integers (`n` marks a negative
magnitude), `F<bits>_<padded-lowercase-hex-bits>_` for floating-point values,
and `S<byte-length>_<lowercase-hex-bytes>_` for strings. Length prefixes delimit
identifiers and string values, except that the module path and template name
fields have no separator between the length and the name; a name that begins
with a digit therefore makes those two fields ambiguous to read back. Free
functions in a module keep their exact names; only template instantiations
are mangled.

## Interfaces

A module interface records the format and version, module path, target triple,
data layout, configuration flags, and mangling version. It contains named type
definitions, meta items (including template, meta-function, hygienic-macro, and
procedural-macro source text), evaluated constants, visible and declared functions and globals,
and attribute records. Attribute records cover function, return,
parameter, and global attributes, including target and extension attributes.
Declarations remain available for type information but are not re-exported by
importers.

The baseline implementation parses the imported source's top level and extracts
the interface; in a linking build, the driver also compiles each dependency into
its own object and links it. Every `.pll` file remains a separate compilation
unit. A `.plli` cache may be written to avoid reparsing. A cache entry is
target- and configuration-specific and records a cache hash that includes the
source hash and every imported interface hash; it is reused only for an exact
match, and an automatically discovered cache with a mismatch falls back to
source. An explicitly supplied prebuilt interface is compatible when the
interface format version, LLVM major version, module path, mangling version,
target triple, and data layout match; per-package `#[cfg]` flags, `[codegen]`
CPU, feature, and tune settings, optimization level, and debug settings are
already reflected in the interface contents and need not match. That lets a
package import dependencies built with their own features and profile, while an
incompatible explicitly selected `.plli` is an error. `pllvm iface dump
<module>` prints an interface for debugging.

## Search paths

The compiler accepts `-I <dir>` for module search and
`--package <name>=<dir>` to map a dependency package to its interface or source
root. A build tool supplies these mappings; the compiler itself requires no
manifest and downloads nothing.

The package tool adds every source directory that contains a package module to
the search path. An import by stem therefore resolves a module in another
source directory: `src/kernel/store.pll` can `import hash` when the package
also contains `src/runtime/hash.pll`. Stems remain unique across the package,
so a bare stem is never ambiguous.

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
emitted as `_pllvm_v3_3foo_2id_T_i32_` with `linkonce_odr`.

## Built-in module globals

A module that references `@__FILE__` gets a private constant global of that
name whose value is the module's source file path. It is the IR equivalent of
C's `__FILE__` and can be passed wherever a `ptr` to a NUL-terminated string is
expected:

```llvm
declare i32 @puts(ptr)

define i32 @main() {
entry:
  %r = call i32 @puts(ptr @__FILE__)
  ret i32 %r
}
```

If the module defines `@__FILE__` itself, that definition is used instead. The
global is emitted only when the module mentions `@__FILE__`; it is intended for
generated ports and diagnostics, not a general preprocessor macro layer.
`__LINE__` and `__func__` remain frontend concerns.
