# Procedural Macros

A procedural macro is a compile-time function that calls builder intrinsics and
constructs IR directly. It never returns tokens and nothing is reparsed. It runs
after name resolution and type checking, so it sees a checked module and can
insert functions, globals, types, blocks, instructions, attributes, and metadata.

The model follows Rust's [procedural
macros](https://doc.rust-lang.org/reference/procedural-macros.html): compiler
code runs at compile time and constructs code through an API. pllvm uses its own
builder ABI and IR objects.

## Defining a macro

```llvm
proc_macro define void @gen_add(type $ty, symbol $name) {
entry:
  $m = call module @pllvm.current_module()
  $ft = call type @pllvm.function_type($ty, [$ty, $ty], i1 0)
  $f = call function @pllvm.function($m, $name, $ft)
  $bb = call block @pllvm.block($f, "entry")
  $a = call value @pllvm.param($bb, $ty, "a")
  $b = call value @pllvm.param($bb, $ty, "b")
  $ip = call ip @pllvm.insertion_point_at_end($bb)
  call void @pllvm.set_insertion_point($ip)
  $sum = call value @pllvm.add($a, $b)
  call void @pllvm.ret($sum)
  ret void
}

@gen_add!(type i32, symbol @add_i32)
```

The macro builds a function named `@add_i32` that adds its two parameters.

## Extending the caller

A proc macro invoked inside a function body runs against the caller's block.
`@pllvm.current_block()` returns that block, `value` parameters carry the
caller's SSA values, and a `symbol` parameter can name a generated result:

```llvm
proc_macro define void @gen_sum3(value $a, value $b, value $c, symbol $out) {
entry:
  $ab = call value @pllvm.add($a, $b)
  $sum = call value @pllvm.add($ab, $c)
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

The generated adds are inserted at the invocation point. `%sum` names the second
result, so the following instruction can use it.

The builder keeps a current insertion point, starting at the invocation.
Instruction constructors emit there. Move the point with
`@pllvm.set_insertion_point($ip)`, where the point comes from:

- `@pllvm.insertion_point_at_end($bb)` for a block the macro creates;
- `@pllvm.insertion_point_before($value)` to insert before an existing
  instruction;
- `@pllvm.current_insertion_point()` to save and restore the current point.

Name a result with `@pllvm.set_name($value, $name)` instead of passing a name to
every constructor.

## Splitting blocks

`@pllvm.current_function()` returns the function containing the invocation.
`@pllvm.split_block()` moves the invocation's remaining instructions into a new
block and returns it. The macro can then create blocks and wire control flow:

```llvm
proc_macro define void @gen_if(value $cond) {
entry:
  $cont = call block @pllvm.split_block()
  $f = call function @pllvm.current_function()
  $then = call block @pllvm.block($f, "macro.then")
  call void @pllvm.cond_br($cond, $then, $cont)
  $then_ip = call ip @pllvm.insertion_point_at_end($then)
  call void @pllvm.set_insertion_point($then_ip)
  call void @pllvm.br($cont)
  ret void
}
```

After the split, the original block ends at the invocation point and `$cont`
holds the instructions that followed it. The macro branches to its own block and
back to `$cont`.

## Handles and sigils

The sigil distinguishes value categories, not phases. `%name` is an ordinary SSA
value in the function currently being defined or executed; in a procedural macro
that is the compiler-side macro function. `$name` is a meta value: a builder
handle, a `type`/`symbol`/`code`, a constant, a macro parameter, or a splice.

`$sum` is a `value` handle to a generated instruction. The generated function
receives its own runtime SSA name. A loop counter or scalar computation in the
macro is `%i`, not `$i`.

Inside a quote, `%name` is runtime code to emit and `$name` splices a meta value.
The quote boundary changes the meaning of `%`, not the sigil itself.

## Builder errors

Builder operations are declared as `@pllvm.*` external functions and are
available only during compile-time execution. Handles are opaque,
compiler-owned, and valid until the object is erased. A failed operation records
a message and reports a diagnostic, but the macro keeps running. It can test the
returned handle with `@pllvm.is_valid($handle)` and read the message with
`@pllvm.last_error()`:

```llvm
proc_macro define void @probe(value $v) {
entry:
  $valid = call i32 @pllvm.is_valid($v)
  $message = call str @pllvm.last_error()
  $cleared = call i32 @pllvm.clear_error()
  ret void
}
```

A later successful operation does not clear the stored message; call
`@pllvm.clear_error()`. `@pllvm.error` aborts with an explicit message, and
`@pllvm.verify_module` catches structural errors. A failed meta execution fails
the compilation; there is no silent fallback.

## The builder surface

Builder intrinsics mirror LLVM IR: modules, functions, globals, types, constants,
blocks, instructions, attributes, and metadata. There are type constructors for
integers, floats, pointers, arrays, vectors, structs, and function types, plus
function and global property setters. Debug metadata intrinsics build files,
compile units, basic and composite types, members, derived types, subprograms,
locations, lexical blocks, and local variables. The complete interface list is
in [Meta and builder reference](meta-reference.md).

Keep a procedural macro when generation is actually parameterized or repeated.
The compiler does not ship generators for trivial binary functions; a two-line
definition is clearer written directly:

```llvm
define i32 @add_i32(i32 %a, i32 %b) {
entry:
  %result = add i32 %a, %b
  ret i32 %result
}
```

## Flags and annotations

Builder instructions carry the same facts as source IR. Helpers such as
`@pllvm.add`, `@pllvm.sub`, and `@pllvm.mul` accept an optional trailing integer
flag mask. The generic `@pllvm.instruction` constructor exposes flags,
predicate, alignment, and fast-math fields directly. The mask uses the parser's
internal `nuw`, `nsw`, `nneg`, ... bit encoding; named flag constructors are not
exposed yet.

Attributes are built with `@pllvm.attribute_*` and attached with
`@pllvm.add_function_attr`, `@pllvm.add_return_attr`,
`@pllvm.add_param_attr`, `@pllvm.add_global_attr`, or
`@pllvm.add_call_site_attr`. Metadata uses `@pllvm.metadata_*` with
`@pllvm.attach_metadata`, `@pllvm.attach_value_metadata`,
`@pllvm.add_module_flag`, or `@pllvm.named_metadata`. Target CPU, features, and
tuning are set with `@pllvm.set_function_target_cpu`,
`@pllvm.set_function_target_features`, and `@pllvm.set_function_tune_cpu`.

```llvm
; $a, $b, and $f are handles from the surrounding macro.
$sum = call value @pllvm.add($a, $b, i64 1) ; nuw
$noundef = call attribute @pllvm.attribute_enum("noundef")
call void @pllvm.add_return_attr($f, $noundef)
```

## Imports

Procedural macro definitions are part of the module interface. An importer can
invoke them with the qualified or aliased name:

```llvm
import helpers as h

@h.declare_add!(type i32, symbol @sum)

define i32 @main() {
entry:
  %r = call i32 @sum(i32 20, i32 22)
  ret i32 %r
}
```

The macro receives the same typed arguments and mutates the importing module.
Interface caches record the source text, so the macro remains available after a
cache hit.

## When to use a procedural macro

Use a procedural macro when generation needs to inspect the module or construct
IR that cannot be expressed cleanly as syntax. For a typed definition
parameterized by types or constants, use a [template](templates.md). For a
syntax fragment, use a [hygienic macro](macros.md).
