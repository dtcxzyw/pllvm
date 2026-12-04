# Hygienic Macros

A hygienic macro is a compile-time function over syntax. It takes `code`,
`type`, `symbol`, and value parameters and returns `code`. Expansion happens
before parsing and type checking, so a macro sees syntax rather than a checked
module. [Procedural macros](proc-macros.md) are the other option: they build IR
objects through the builder after checking.

The design borrows from Rust's
[`macro_rules!`](https://doc.rust-lang.org/reference/macros-by-example.html):
hygienic expansion, quoted fragments, and explicit splices. The syntax and
fragment model are pllvm's own.

## A first macro

```llvm
declare void @g()

macro @twice($body: code) -> code {
  quote {
    $body
    $body
  }
}

define void @call_twice() {
entry:
  @twice!({
    call void @g()
  })
  ret void
}
```

The invocation is replaced by two copies of the body before the function is
checked.

## Parameters

Macro parameters may be `code`, `type`, `symbol`, `value`, a scalar integer
type (`iN`), a floating-point type, or `str`. Scalar arguments are literals, and
their kind is inferred from the parameter. `str` values can be combined and
compared with `@pllvm.str_concat`, `@pllvm.str_eq`, and
`@pllvm.int_to_str`.

## Quote and splice

`quote { ... }` is a compile-time expression of meta type `code`. Its body uses
ordinary IR syntax. It never produces text; it constructs a syntax fragment.

Inside a quote, `$x` inserts a meta value into a syntactic position:

- `type` in a type position;
- `symbol` in a global, function, block, or attribute-name position;
- `code` where an item, block, or instruction sequence is expected;
- `value` as an operand;
- integer or floating-point values as constants or literal parameters;
- `str` as a string literal.

The splice context determines the expected fragment kind; a mismatch is a
compile-time error. Quotes do not nest. Call another meta function to build
multiple stages.

## Hygiene

Names defined by a quote are fresh at every evaluation: SSA values, block
labels, named types, and numbered metadata IDs are renamed per expansion. A
binding inside a spliced `code` value is renamed per copy, so splicing the same
fragment twice produces two independent copies.

There is no implicit capture between the quote and the invocation site. Symbols
are referenced by name or supplied as `symbol` splices. Module-level symbols keep
their spelling; pass them through `symbol` when several copies would collide.

Multiple quote expressions executed by one macro accumulate in execution order
and are concatenated. A type defined in one quote gets a distinct fresh name
from the same-named type in another quote.

There is no pattern matching and no syntax-rule language.

## Meta functions

`meta define` declares a compile-time function. The same functions are used by
constants, static assertions, and configuration:

```llvm
meta define i64 @page_size() {
entry:
  %a = mul i64 4, 1024
  %b = add i64 %a, 16
  ret i64 %b
}

const $PAGE_SIZE = i64 @page_size()
```

A meta function used in a constant, assertion, or configuration predicate must
be pure. Pure code may use constants, LLVM scalar and aggregate operations, and
calls to other pure meta functions. It may not call builder intrinsics, inspect
the module, perform I/O, or mutate compiler state. The type constructors in
[Types and constants](types.md#computed-types) are the exception because they
only intern a type.

Configuration functions are pure `meta define i1` functions used by `meta if`.
Package features use the same vocabulary as `#[cfg(feature = "name")]`:
`@pllvm.feature("name")` reports whether the feature is active.

## Expansion order

```mermaid
flowchart TD
  Config["evaluate configuration"] --> Hygienic["expand hygienic macros"]
  Hygienic --> Parse["parse"]
  Parse --> Check["check types and instantiate templates"]
  Check --> Proc["execute procedural macros"]
  Proc --> Verify["verify"]
```

1. Lex both branches of conditional compilation.
2. Evaluate configuration predicates, validate both branches, and prune the
   untaken branch.
3. Expand hygienic macros.
4. Parse the expanded source.
5. Resolve names, check types, instantiate templates, and monomorphize.
6. Execute procedural macros.
7. Verify the module and hand it to clang.

Hygienic macros see syntax before type checking; procedural macros see a
checked module afterwards.

## Imports

Macro definitions are part of the module interface. An importer can invoke them
with the qualified or aliased name:

```llvm
import helpers as h

declare void @g()

@h.twice!({
  call void @g()
})
```

Arguments and symbols supplied by the caller keep their spelling; macro-local
names are still renamed. Interface caches record the macro source text, so the
macro remains available after a cache hit.

## When to use a hygienic macro

Use a hygienic macro for a reusable syntax fragment: a statement pattern, a
repeated body, or a small DSL. Use a [template](templates.md) when the
abstraction is a typed definition. Use a [procedural macro](proc-macros.md) when
you need to inspect or construct IR through the builder.
