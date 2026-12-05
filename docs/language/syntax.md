# Source Syntax

A `.pll` file is one compilation unit and one LLVM module. It contains ordinary
LLVM IR items plus a small amount of new notation. The
[LLVM Language Reference](https://llvm.org/docs/LangRef.html) defines the IR
syntax; the rest of this page describes the notation pllvm adds and where it may
appear.

## What a module may contain

The compiler sets the target triple, data layout, module identifier, and source
filename from the build target and module path. Source files must not contain
`target triple`, `target datalayout`, or `source_filename`, and they cannot
override the triple from the command line. `uselistorder` directives are not
accepted.

## Notation at a glance

| Construct | Syntax |
|---|---|
| Meta value | `$x` |
| Template definition | `template define ...` |
| Template instantiation | `@name<i32>` |
| Hygienic macro definition | `macro @name(...) -> code { ... }` |
| Macro or procedural macro invocation | `@name!(...)` |
| Procedural macro definition | `proc_macro define ...` |
| Quoted code | `quote { ... }` |
| Struct field name | `i32 fd` inside `%T = type { ... }` |
| Field designator | `i32 .fd` in an aggregate index |
| Named aggregate element | `.fd = i32 0` |
| Layout operator | `sizeof(%T)`, `alignof(%T)`, `offsetof(%T, .fd)` |
| Module import | `import foo.util` |
| C header import | `importC "header.h" as name` |
| Re-exported declaration | `pub declare i32 @puts(ptr)` |
| Conditional item or instruction | `#[cfg(...)]` |
| Function target override | `#[target(cpu = "...", features = [...])]` |

Ordinary IR syntax is unchanged.

## Meta values

`%name` is an ordinary SSA value in the function currently being defined or
executed. That function may be a runtime function, a JIT-compiled `meta`
function, or a `proc_macro` function. Inside `quote`, `%name` is an SSA value in
the generated fragment.

`$name` is a meta value: a compiler handle, a compile-time constant, a template
value parameter, a macro parameter, or a quote splice. Meta values never appear
in generated IR.

The handle types are `type`, `symbol`, `code`, `module`, `function`, `global`,
`block`, `value`, `attribute`, and `metadata`. They are opaque. Compile-time
scalars use LLVM integer and floating-point types; `str` and `list<T>` are
compile-time-only conveniences. Runtime string constants keep LLVM's `c"..."`
spelling.

## Compile-time declarations

A template defines a typed, parameterized IR definition:

```llvm
template define T @add<T: integer>(T %a, T %b) {
entry:
  %r = add T %a, %b
  ret T %r
}
```

A hygienic macro is a compile-time function over syntax that returns code:

```llvm
macro @twice($body: code) -> code {
  quote {
    $body
    $body
  }
}
```

A procedural macro builds IR objects through the builder:

```llvm
proc_macro define void @gen_add(type $ty, symbol $name) {
entry:
  $m = call module @pllvm.current_module()
  $ft = call type @pllvm.function_type($ty, [$ty, $ty], i1 0)
  $f = call function @pllvm.function($m, $name, $ft)
  $bb = call block @pllvm.block($f, "entry")
  $a = call value @pllvm.param($bb, $ty)
  $b = call value @pllvm.param($bb, $ty)
  $ip = call ip @pllvm.insertion_point_at_end($bb)
  call void @pllvm.set_insertion_point($ip)
  $sum = call value @pllvm.add($a, $b)
  call void @pllvm.ret($sum)
  ret void
}
```

`meta define` declares a compile-time function for constants, assertions,
configuration, and other meta code. See [Templates](templates.md),
[Hygienic macros](macros.md), [Procedural macros](proc-macros.md), and
[Types and constants](types.md).

## Fields and layout

A named struct may give its fields names. A field designator is written where
an aggregate index is expected:

```llvm
%Conn = type {
  i32 fd,
  ptr addr,
  i64 bytes_read
}

%p = getelementptr %Conn, ptr %c, i32 0, i32 .bytes_read
```

Field names are compile-time metadata. They do not change the LLVM type, ABI,
mangling, or link name. `sizeof`, `alignof`, and `offsetof` are available in
constant expressions. [Types and constants](types.md) covers the details.

## Imports

Imports appear before other items:

```llvm
import util
import foo.util
import foo.util::{Pair, add as plus}
import foo.util as u
import foo.util::*
importC "stdio.h" as stdio
```

Module imports are described in [Modules and imports](modules.md); `importC` is
covered in [C interoperability](ffi.md).

## Conditional compilation

`#[cfg(...)]` selects the next item, instruction, or braced group:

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

Conditions can test configuration flags, LLVM versions, target properties and
features, and package features. They support `!`, `&&`, `||`, and parentheses;
`&&` binds more tightly than `||`. Several attributes on one item are combined
with AND.

The compiler defines `hosted` for a target with a known OS and `freestanding`
when `--freestanding` is set. A target with no OS defines neither flag.

For a choice between definitions, use `meta if`:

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
- Macro and procedural macro invocations may appear at module level, in a
  function body, or where an instruction sequence is expected.
- `quote` is allowed only inside a `meta`, `macro`, or `proc_macro` body.
- Quotes do not nest. Call another meta function to build multiple stages.
- Template instantiations are allowed wherever a symbol reference is allowed.
- `#[cfg]` applies to the next item, instruction, or `{ ... }` group. The braces
  group items; they do not introduce a lexical scope.
- `pub` is accepted only before `declare`, an external global item, and
  `importC`. It re-exports that declaration or C import.

## Parsing details

- After a global symbol in callee or reference position, `<` starts a template
  argument list. In type position, `<N x T>` is a vector type. A vector template
  argument needs spaces on both sides: `@f< <4 x i32> >`.
- `!` after a global symbol marks a macro or procedural macro invocation.
- `[` in meta expression context starts a list literal; `[N x T]` in type
  context is an array type.
- `quote` is a keyword only in meta expression contexts.
- `$` always introduces a meta value.
- A `.name` after an aggregate index is a field designator, not a
  floating-point literal or a label.
