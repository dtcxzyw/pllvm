# Macros and Compile-Time Code

pllvm has two macro mechanisms and a shared compile-time builder. Templates
cover typed parameterized definitions; macros cover code transformation and
direct IR construction. All three run at compile time and are erased from the
runtime program.

## Hygienic macros

A hygienic macro is a compile-time function over `code`, `type`, and `symbol`
values that returns `code`.

```llvm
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

Macro parameters may be `code`, `type`, `symbol`, `value`, a scalar integer
type (`iN`), a floating-point type, or `str`. Scalar arguments are written as
literals and their kind is inferred from the corresponding parameter.

Expansion rules:

- The macro body is JIT-compiled and executed during the macro-expansion phase.
- Quote evaluation builds a code fragment through the quote builder ABI. At
  macro and meta-function definition collection the syntax builder pre-parses
  quote templates with placeholders for every splice kind and assigns template
  IDs; quote pieces carry those IDs and their template slot. Expansion
  instantiates runtime splice tokens into a ParseTree-backed `SyntaxFragment`,
  recursively instantiates code-splice arguments that carry template IDs, and
  concatenates multiple template sections through `MacroInsertion`. A code
  splice inside a function definition is parsed and instantiated in
  function-body context, including when the quote itself is module-level. The
  main parser splices the trees instead of reparsing generated quote tokens.
- Multiple quote expressions executed by one macro or meta function accumulate
  in execution order and are concatenated before insertion.
- Its result replaces the invocation before type checking.
- Names introduced by the quote are fresh at every evaluation.
- Bindings inside a spliced `code` value keep their original identity; splicing
  the same fragment twice produces two independent copies.
- There is no implicit capture between the quote and the invocation site.
- There is no pattern matching and no syntax-rule language.

## Procedural macros

A procedural macro is a compile-time function that calls builder intrinsics and
constructs IR objects directly. It never returns tokens and nothing is
reparsed.

```llvm
proc_macro define void @gen_add(type $ty, symbol $name) {
entry:
  $m = call module @pllvm.current_module()
  $ft = call type @pllvm.function_type($ty, [$ty, $ty], i1 0)
  $f = call function @pllvm.function($m, $name, $ft)
  $bb = call block @pllvm.block($f, "entry")
  $a = call value @pllvm.param($bb, $ty, "a")
  $b = call value @pllvm.param($bb, $ty, "b")
  $ip = call ptr @pllvm.insertion_point_at_end($bb)
  $sum = call value @pllvm.add($ip, $a, $b)
  call void @pllvm.ret($ip, $sum)
  ret void
}

@gen_add!(type i32, symbol @add_i32)
```

### Instructions in the caller

A proc macro invoked inside a function body runs against the caller's block.
`@pllvm.current_block()` returns that block, `value` parameters carry the
caller's SSA values, and a `symbol` parameter can name a generated result:

```llvm
proc_macro define void @gen_sum3(value $a, value $b, value $c, symbol $out) {
entry:
  $ip = call ptr @pllvm.current_insertion_point()
  $ab = call value @pllvm.add($ip, $a, $b)
  $sum = call value @pllvm.add($ip, $ab, $c)
  call void @pllvm.set_name($sum, $out)
  ret void
}

define i32 @sum3(i32 %a, i32 %b, i32 %c) {
entry:
  @gen_sum3!(value %a, value %b, value %c, symbol %sum)
  %total = add i32 %sum, 0
  ret i32 %total
}
```

The generated adds are inserted at the invocation point, and `%sum` names the
second result so the following instruction can use it. `value` arguments
capture the caller's SSA handles at the call site; `symbol` arguments are
plain names. The generated result becomes available to later instructions in
the same block.

Instruction constructors take an insertion point rather than a block:

- `@pllvm.current_insertion_point()` is the invocation position;
- `@pllvm.insertion_point_at_end($bb)` appends to a block, for a block the
  macro creates itself;
- `@pllvm.insertion_point_before($value)` inserts before an existing
  instruction.

Name a generated result with `@pllvm.set_name($value, $name)` instead of
passing a name to every constructor.

### New blocks in the caller

`@pllvm.current_function()` returns the function containing the invocation,
and `@pllvm.split_block($ip)` moves the invocation's remaining instructions in
the current block into a new block and returns it. A macro can then create
additional blocks and wire the control flow:

```llvm
proc_macro define void @gen_if(value $cond) {
entry:
  $ip = call ptr @pllvm.current_insertion_point()
  $cont = call block @pllvm.split_block($ip)
  $f = call function @pllvm.current_function()
  $then = call block @pllvm.block($f, "macro.then")
  $then_ip = call ptr @pllvm.insertion_point_at_end($then)
  call void @pllvm.cond_br($ip, $cond, $then, $cont)
  call void @pllvm.br($then_ip, $cont)
  ret void
}
```

After the split, the original block ends at the invocation point and `$cont`
holds the instructions that followed it. The macro branches to its own block
and back to `$cont`.

A proc macro can also loop and name each generated instruction. The loop
counter and the accumulator are compile-time values, and the loop incoming
edges may reference instructions defined later in the body:

```llvm
proc_macro define void @gen_chain(value $start, value $step, i64 $count,
                                  symbol $prefix) {
entry:
  $ip = call ptr @pllvm.current_insertion_point()
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %acc = phi i64 [ $start, %entry ], [ %sum, %loop ]
  %index = call str @pllvm.int_to_str(%i)
  %name = call str @pllvm.str_concat($prefix, %index)
  %sum = call value @pllvm.add($ip, $acc, $step)
  call void @pllvm.set_name(%sum, %name)
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, $count
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

define i32 @sum4(i32 %start) {
entry:
  %step = add i32 1, 0
  @gen_chain!(value %start, value %step, i64 4, symbol %sum)
  %last = add i32 %sum3, 0
  ret i32 %last
}
```

`@pllvm.str_concat` concatenates strings or symbols, and
`@pllvm.int_to_str` formats an integer, so the generated results are named
`sum0` through `sum3`.

Procedural macros use the function-like invocation `@name!(...)` only. There are
no attribute or derive forms. Builder intrinsics mirror LLVM IR: modules,
functions, globals, types, constants, blocks, instructions, attributes, and
metadata. Handles are opaque, compiler-owned, and valid until the object is
erased. The current module is available through `@pllvm.current_module()`.

The sigil distinguishes value categories, not phases. `%name` is an ordinary
SSA value in the function currently being defined or executed; in a proc macro
that is the compiler-side macro function. `$name` is a meta value: a builder
handle, a `type`/`symbol`/`code`, a constant, a macro parameter, or a splice.
`$sum` is a `value` handle to the generated `add`; the generated function
receives its own runtime SSA name. A loop counter or scalar computation in the
macro is `%i`, not `$i`.

Inside a quote, `%name` is runtime code to emit and `$name` splices a meta
value. The quote boundary is what changes the meaning of `%`, not the sigil
itself.

## Quote and splice

`quote { ... }` is a compile-time expression of meta type `code`. Its body is
ordinary IR syntax, and evaluating it constructs the corresponding fragment
through the builder. It never produces text: the syntax builder pre-parses a
quote template and instantiates splice subtrees into a ParseTree.

Inside a quote, `$x` inserts a meta value into a syntactic position:

- `type` in any type position;
- `symbol` in a global, function, block, or attribute-name position;
- `code` where an item, block, or instruction sequence is expected;
- `value` as an operand;
- integer or floating-point values as constants or literal parameters.

The splice context determines the expected fragment kind. A mismatch is a
compile-time error. Quotes do not nest; a meta function may call another meta
function that returns `code` and splice the result.

## Meta functions

`meta define` declares a compile-time function. Meta functions used in
constants, static assertions, or configuration predicates must be pure: they may
use constants, LLVM scalar and aggregate operations, and calls to other pure
meta functions. They may not call builder intrinsics, inspect the module,
perform I/O, or mutate compiler state; the type constructors described in
[Computed types](types.md#computed-types) are the exception, since they only
intern a type. Ordinary SSA computations inside a meta function use `%`; meta
values use `$`. A meta function declared with `meta define type` returns a
compile-time type value.

```llvm
meta define i64 @page_size() {
entry:
  %a = mul i64 4, 1024
  %b = add i64 %a, 16
  ret i64 %b
}

const $PAGE_SIZE = i64 @page_size()
```

Configuration functions are pure `meta define i1` functions used by `meta if`.
They may use configuration predicates, scalar operations, and calls to other
config functions. Package features use the same builtin vocabulary as
`#[cfg(feature = "name")]`: `@pllvm.feature("name")` returns whether the
feature is active.

## Expansion order

1. Lex the source, including both branches of conditional compilation.
2. Evaluate configuration predicates, validate both branches, and prune
   untaken branches.
3. Expand hygienic macros over the token stream. Quote templates were
   pre-parsed at macro and meta-function definition collection; the syntax
   builder recursively instantiates splice subtrees and concatenates multiple
   template sections.
4. Parse the expanded stream; the parser splices the carried macro fragment
   trees instead of reparsing generated quote tokens.
5. Resolve names, check types, instantiate templates, and monomorphize.
6. Execute procedural macros and construct the module.
7. Verify the module and hand it to clang.

The order is fixed. Hygienic macros see syntax before type checking; procedural
macros see a checked module and mutate it through the builder.

## Builder and errors

Builder operations are declared as `@pllvm.*` external functions and are
available only during compile-time execution. Handles cross the JIT boundary as
opaque pointers. Strings are passed as pointer plus length; arrays as pointer
plus count. Operations that can fail return an `i32` status (`1` on success,
`0` on failure); creators return a handle or `0`. Failed operations store a message retrievable with
`@pllvm.last_error`, and `@pllvm.error` aborts with an explicit message.
Structural errors are caught by `@pllvm.verify_module`.

A failed meta execution fails the compilation. There is no silent fallback, and
the compiler verifies every generated module before code generation.

## Meta package

The toolchain ships `pllvm.meta`, a compile-time-only package of helpers for
meta code, templates, and procedural macros. It is written in pllvm and
compiled by the same frontend as user code. Import it like any other module:

```llvm
import pllvm.meta
```

The package adds no runtime symbols. Its helper interface is cached under
`--cache-dir` and invalidated when the compiler version, target,
configuration, or package source changes. The source-defined helpers include
`max_hfa_members`, `debug_metadata_version`, `@pllvm.meta.gen_add!`,
`@pllvm.meta.require_size!`, and `@pllvm.meta.require_align!`.

Assertions and constants can use the size, alignment, and type-kind helpers:

```llvm
static_assert @pllvm.meta.size_is(i32, 4), "i32 must be 4 bytes"
static_assert @pllvm.meta.align_is({ i32, i64 }, 8), "pair alignment"
static_assert @pllvm.meta.type_is_struct({ i32, i8 }), "expected a struct"

const $pair_size = i64 @pllvm.meta.type_size({ i32, i64 })
```

Procedural macros can use the `@pllvm.meta.*` builder wrappers, reflection
operations, and diagnostics helpers. Reflection covers type size, alignment,
kind, struct fields, array lengths, and function signatures. The wrappers are
aliases for the builder intrinsics, and `@pllvm.meta.error` and
`@pllvm.meta.warning` report source-located diagnostics.

```llvm
proc_macro define void @gen_add(type $ty, symbol $name) {
entry:
  $m = call module @pllvm.meta.current_module()
  $ft = call type @pllvm.meta.function_type($ty, [$ty, $ty], i1 0)
  $f = call function @pllvm.meta.function($m, $name, $ft)
  $bb = call block @pllvm.meta.block($f, "entry")
  $a = call value @pllvm.meta.param($bb, $ty, "a")
  $b = call value @pllvm.meta.param($bb, $ty, "b")
  $sum = call value @pllvm.meta.add($bb, $a, $b, "sum")
  call void @pllvm.meta.ret($bb, $sum)
  ret void
}
```

The package also provides codegen helpers for two-operand functions:
`gen_add!`, `gen_sub!`, `gen_mul!`, `gen_udiv!`, `gen_sdiv!`, `gen_urem!`,
`gen_srem!`, `gen_shl!`, `gen_lshr!`, `gen_ashr!`, `gen_and!`, `gen_or!`, and
`gen_xor!` for integers, and `gen_fadd!`, `gen_fsub!`, `gen_fmul!`,
`gen_fdiv!`, and `gen_frem!` for floating-point types. Each takes the operand
type and the generated symbol:

```llvm
import pllvm.meta

@pllvm.meta.gen_add!(type i32, symbol @add_i32)
@pllvm.meta.gen_fadd!(type float, symbol @add_f32)
```

This emits ordinary definitions into the current module:

```llvm
define i32 @add_i32(i32 %a, i32 %b) {
entry:
  %result = add i32 %a, %b
  ret i32 %result
}
```

Use the integer family with integer types and the `f` family with floats;
passing a float to `gen_add!` or an integer to `gen_fadd!` fails the module
verifier. `@pllvm.meta.gen_global!` creates a dso-local global with alignment,
and the builder wrappers include integer, float, pointer, array, vector, and
struct type construction plus function and global property setters. Debug metadata wrappers build files, compile units, basic and
composite types, members, derived types, subprograms, locations, lexical
blocks, and local variables, and attach subprograms and locations.
`@pllvm.meta.error!` and `@pllvm.meta.warning!` report source-located
diagnostics.

## Imports

Hygienic and procedural macro definitions are part of the module interface.
An importer can invoke them with the qualified or aliased name:

```llvm
import helpers as h

@h.declare_add!(type i32, symbol @sum)

define i32 @main() {
entry:
  %r = call i32 @sum(i32 20, i32 22)
  ret i32 %r
}
```

Hygienic expansion still renames macro-local SSA names; arguments and symbols
provided by the caller keep their spelling. Procedural macros receive the same
typed arguments and mutate the importing module. Both forms survive interface
cache hits because the interface records their source text.
