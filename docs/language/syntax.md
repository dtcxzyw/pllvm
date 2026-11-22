# Source Syntax

pllvm source files use the `.pll` extension. A file is one compilation unit and
one LLVM module. It contains ordinary LLVM IR items plus the meta notation
described here. The LLVM Language Reference defines the IR syntax; this page
covers the additions and the placement rules.

## Surface notation

| Construct | Notation |
|---|---|
| Runtime SSA value | `%x` |
| Global, function, or symbol | `@name` |
| Compile-time value | `$x` |
| Template definition | `template define ...` |
| Template instantiation | `@name<i32>` |
| Hygienic macro definition | `macro @name(...) -> code { ... }` |
| Macro or procedural macro invocation | `@name!(...)` |
| Procedural macro definition | `proc_macro define ...` |
| Quoted code | `quote { ... }` |
| Splice inside a quote | `$x` |
| Module import | `import foo.util` |
| C header import | `importC "header.h" as name` |
| Conditional item or instruction | `#[cfg(...)]` |

Ordinary instructions, types, basic blocks, terminators, linkage, attributes,
and metadata keep their LLVM spelling.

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
macro @twice(%body: code) -> code {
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
  $f = call function @pllvm.function($m, $name, $ty)
  $bb = call block @pllvm.block($f, "entry")
  $a = call value @pllvm.param($bb, $ty)
  $b = call value @pllvm.param($bb, $ty)
  $sum = call value @pllvm.add($bb, $a, $b)
  call void @pllvm.ret($bb, $sum)
  ret void
}
```

`meta define` declares a compile-time function used by constants, assertions,
configuration, and other meta code.

## Compile-time values

`$name` refers to a compile-time value. The sigil never appears in generated IR.
Compile-time scalars use LLVM integer and floating-point types. `str` and
`list<T>` are compile-time-only convenience types; `"..."` and `[...]` are their
literals. Runtime string constants keep LLVM's `c"..."` spelling.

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

`#[cfg]` accepts a single predicate or its negation: a `--cfg` flag, an LLVM
version comparison, a target property, or a target feature. Multiple attributes
on one unit are combined with AND. For alternatives, use `meta if` / `else`;
complex conditions use a pure config function.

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

## Disambiguation

- After a global symbol in callee or reference position, `<` starts a template
  argument list. In type position, `<N x T>` is a vector type.
- `!` after a global symbol marks a macro or procedural macro invocation.
- `[` in meta expression context starts a list literal; `[N x T]` in type
  context is an array type.
- `quote` is a keyword only in meta expression contexts.
- `$` always introduces a compile-time value and never appears in runtime IR.
