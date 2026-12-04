# Source Syntax

pllvm source files use the `.pll` extension. A file is one compilation unit and
one LLVM module. It contains ordinary LLVM IR items plus the meta notation
described here. The [LLVM Language
Reference](https://llvm.org/docs/LangRef.html) defines the IR syntax; this page
covers the additions and the placement rules.

## Surface notation

| Construct | Notation |
|---|---|
| Meta value | `$x` |
| Template definition | `template define ...` |
| Template instantiation | `@name<i32>` |
| Hygienic macro definition | `macro @name(...) -> code { ... }` |
| Macro or procedural macro invocation | `@name!(...)` |
| Procedural macro definition | `proc_macro define ...` |
| Quoted code | `quote { ... }` |
| Splice inside a quote | `$x` |
| Struct field name | `i32 fd` inside `%T = type { ... }` |
| Field designator | `i32 .fd` in an aggregate index position |
| Named aggregate element | `.fd = i32 0` |
| Layout operator | `sizeof(%T)`, `alignof(%T)`, `offsetof(%T, .fd)` |
| Module import | `import foo.util` |
| C header import | `importC "header.h" as name` |
| Re-exported declaration | `pub declare i32 @puts(ptr)` |
| Re-exported external global | `pub @errno = external global i32` |
| Re-exported C header import | `pub importC "header.h" as name` |
| Conditional item or instruction | `#[cfg(...)]` |
| Function target override | `#[target(cpu = "...", features = [...], tune = "...")]` |

Ordinary IR syntax is unchanged. This page covers the meta notation and the
placement rules.

## External module facts

The compiler sets the module target triple, data layout, module identifier, and
source filename from the build target and module path. Source files must not
contain `target triple`, `target datalayout`, or `source_filename`; the parser
diagnoses them. `uselistorder` and `uselistorder_bb` directives are not
accepted.

## Meta declarations

Templates define typed, parameterized IR definitions:

```llvm
template define T @add<T: integer>(T %a, T %b) {
entry:
  %r = add T %a, %b
  ret T %r
}
```

Hygienic macros are compile-time functions that return code:

```llvm
macro @twice($body: code) -> code {
  quote {
    $body
    $body
  }
}
```

Procedural macros call builder intrinsics and construct IR objects directly:

```llvm
proc_macro define void @gen_add(type $ty, symbol $name) {
entry:
  $m = call module @pllvm.current_module()
  $ft = call type @pllvm.function_type($ty, [$ty, $ty], i1 0)
  $f = call function @pllvm.function($m, $name, $ft)
  $bb = call block @pllvm.block($f, "entry")
  $a = call value @pllvm.param($bb, $ty)
  $b = call value @pllvm.param($bb, $ty)
  call void @pllvm.set_insertion_point(@pllvm.insertion_point_at_end($bb))
  $sum = call value @pllvm.add($a, $b)
  call void @pllvm.ret($sum)
  ret void
}
```

`meta define` declares a compile-time function used by constants, assertions,
configuration, and other meta code.

## Meta values and SSA

`%name` is an ordinary SSA value in the function currently being defined or
executed. The function may be a runtime function, a JIT-compiled `meta`
function, or a `proc_macro` function. Inside `quote`, `%name` is an SSA value
in the generated fragment.

`$name` is a meta value: an opaque compiler handle, a compile-time constant, a
template value parameter, a macro or proc-macro parameter, or a quote splice. A
meta-typed parameter is declared with `$`; an ordinary parameter uses `%`.
`$name` never appears in generated IR.

A procedural macro body therefore uses `%` for its own scalar and control-flow
SSA, and `$` for handles to the IR it builds. `$sum` is a `value` handle to a
generated instruction; it is not that instruction's runtime SSA name. If the
macro needs a loop counter, that counter is `%i`, not `$i`.

Compile-time scalars that enter the meta layer use LLVM integer and
floating-point types. `str` and `list<T>` are compile-time-only convenience
types; `"..."` and `[...]` are their literals. Runtime string constants keep
LLVM's `c"..."` spelling.

Compile-time handles name compiler objects: `type`, `symbol`, `code`, `module`,
`function`, `global`, `block`, `value`, `attribute`, and `metadata`. They are
opaque and have no runtime representation.

## Imports

Imports appear before other items:

```llvm
import util
import foo
import foo.util
import foo.util::{Pair, add as plus}
import foo.util as u
import foo.util::*
importC "stdio.h" as stdio
```

There are no re-exports. See [Modules](modules.md) for resolution, visibility,
and link names.

## Conditional compilation

`#[cfg(...)]` selects the next item, instruction, or braced block:

```llvm
#[cfg(fast_path)]
define void @kernel() {
entry:
  call void @fast_kernel()
  ret void
}

define void @dispatch() {
entry:
  #[cfg(fast_path)] {
    call void @fast_a()
    call void @fast_b()
  }
  ret void
}
```

`#[cfg]` accepts predicates for `--cfg` flags, LLVM version comparisons,
target properties, target features, and package features. Conditions support
`!`, `&&`, `||`, and parentheses; `&&` binds more tightly than `||`. Multiple
attributes on one unit are combined with AND. For alternatives, use
`meta if` / `else`, or call a pure config function.

Package features are set by the package tool from `[features]` and tested with
`#[cfg(feature = "name")]` (or `#[cfg(!feature = "name")]`). The same test is
available to config functions as `@pllvm.feature("name")`.

```llvm
meta if @use_fast_path() {
  define void @kernel() { ... }
} else {
  define void @kernel() { ... }
}
```

Only the selected branch is name-resolved, type-checked, and emitted. The other
branch is parsed for extent and ignored. Conditions are evaluated before macro
expansion, so they cannot depend on templates, runtime values, or module
contents.

## Placement rules

- `template`, `macro`, `proc_macro`, and `meta` definitions are module-level.
- Macro and procedural macro invocations are allowed at module level and where
  a function body or instruction sequence is expected.
- `quote` is allowed only inside a `meta`, `macro`, or `proc_macro` body.
- Quotes do not nest; call another meta function to build multi-stage code.
- Template instantiations are allowed wherever a symbol reference is allowed.
- `#[cfg]` applies to the next item, instruction, or `{ ... }` group. The
  braces group items; they do not create a lexical scope.
- `pub` is accepted only before `declare`, an external global item, and
  `importC`. It re-exports that declaration or C import; runtime definitions
  are already visible through external linkage.

## Disambiguation

- After a global symbol in callee or reference position, `<` starts a template
  argument list. In type position, `<N x T>` is a vector type. A vector template
  argument needs spaces on both sides so the delimiters are not lexed as shift
  operators: `@f< <4 x i32> >`.
- `!` after a global symbol marks a macro or procedural macro invocation.
- `[` in meta expression context starts a list literal; `[N x T]` in type
  context is an array type.
- `quote` is a keyword only in meta expression contexts.
- `$` always introduces a meta value and never appears in generated IR.
- A `.name` after an aggregate index is a field designator, not a floating-point
  literal or a label.
