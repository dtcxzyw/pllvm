# Compile-Time Types and Constants

## Runtime types

Runtime types are LLVM IR types. The [LLVM Language
Reference](https://llvm.org/docs/LangRef.html) defines them, their constants,
and their semantics; pllvm adds no runtime types.

## Struct field names

A named struct may give its fields names:

```llvm
%Conn = type {
  i32 fd,
  ptr addr,
  i64 bytes_read
}

%p = getelementptr %Conn, ptr %c, i32 0, i32 .bytes_read
```

A field designator is written where an aggregate index is expected and is
spelled as a dot followed by the field name. It resolves against the type
produced by the preceding index, so nested fields are written as a sequence:

```llvm
%y = getelementptr %Outer, ptr %p, i32 0, i32 .inner, i32 .y
```

`extractvalue` and `insertvalue` use the same designator without the leading
integer type:

```llvm
%x = extractvalue %Inner %value, .x
%next = insertvalue %Inner %value, i32 7, .x
```

Field names are compile-time metadata. They are erased before lowering, do not
change the LLVM type, ABI, mangling, or link name, and are carried through
module interfaces so imported types keep them. Adding, removing, or reordering
fields updates a `.field` reference automatically; a misspelled name is a
compile-time error.

Names are optional. Literal structs, union storage layouts, bitfields, and
padding fields remain positional and use numeric indices. A field name must be
unique within its struct. An unknown name or a designator on a non-struct type
is an error.

Static assertions can check field positions and offsets with
`@pllvm.meta.field_index_is` and `@pllvm.meta.field_offset_is`:

```llvm
static_assert @pllvm.meta.field_index_is(%Conn, "bytes_read", 2),
              "bytes_read moved"
static_assert @pllvm.meta.field_offset_is(%Conn, "bytes_read", 16),
              "bytes_read layout changed"
```

## Meta types

Meta values have a separate, small type system:

- Opaque handles: `type`, `symbol`, `code`, `module`, `function`, `global`,
  `block`, `value`, `attribute`, `metadata`.
- Compile-time scalars: LLVM integer and floating-point types. A scalar that
  enters the meta layer, such as a template argument, named constant, or macro
  argument, uses `$`; a scalar computed by a meta function's own SSA uses `%`.
- `str`: a UTF-8 byte string with an explicit length.
- `list<T>`: an immutable compile-time sequence of `T`.

`str` and `list<T>` exist because the builder API needs names and arrays of
types, values, and blocks. They never appear in generated IR. There are no
user-defined meta types and no `map`; meta code can use LLVM aggregates or
lists when it needs lookup structures.

## Template parameter types

A template parameter is either a type parameter or a value parameter.

- Value parameters have a declared type: `iN`, a scalar floating-point type, or
  `str`.
- Integer value parameters accept integer constant expressions and are
  range-checked against `iN`.
- Floating-point value parameters accept decimal literals or `0x...` bit
  patterns. Identity is the resulting bit pattern, so `0.0` and `-0.0` differ
  and NaN payloads are preserved.
- String value parameters accept string literals or `str` constants. Identity
  is the exact UTF-8 byte sequence.
- Pointer, aggregate, and list constants are not value parameters.

Type parameters may carry one of the built-in constraints:

| Constraint | Accepts |
|---|---|
| `any` | any type; the default |
| `integer` | `iN` for any `N` |
| `float` | any LLVM floating-point type |
| `ptr` | `ptr` in any address space |
| `numeric` | integer or floating-point |
| `scalar` | numeric or pointer |
| `vector` | vector with integer, float, or pointer elements |
| `aggregate` | array or struct, literal or named |
| `sized` | any sized type; excludes `void`, `label`, `token`, `metadata`, function types, and opaque structs |

Constraints are checked before monomorphization. There are no user-defined
traits, methods, associated types, or constraint expressions. The body is
checked after substitution at each instantiation; a constraint gates the
argument but does not prove the body's operations.

## Named constants

`const` defines an immutable compile-time value. It has no storage and no
address, and it is erased before code generation.

```llvm
const $PAGE_SIZE  = i64 4096
const $MASK       = i32 0xFF
const $GREETING   = str "hello"
const $WIDTHS     = list<i64> [8, 16]

@buffer = global [ $PAGE_SIZE x i8 ] zeroinitializer

define i32 @mask(i32 %x) {
entry:
  %r = and i32 %x, $MASK
  ret i32 %r
}
```

Constants may appear at module level or inside a function or block. A module
constant is visible throughout the module. A constant declared in a function is
function-scoped: it is visible from every block, may be referenced before its
textual definition, must be unique within the function, and shadows a module
constant of the same name.

Initializers may be literals, aggregates of literals, references to other
constants, simple integer expressions, calls to pure meta functions, or an
inline meta block. The integer expression language supports arbitrary-precision
`+`, `-`, `*`, `/`, `%`, shifts, and bitwise operators. It has no overflow or
wrapping during evaluation; the final value is checked against the declared
type. Division by zero and negative shift counts are errors.

Complex constants use pure meta code:

```llvm
meta define i64 @page_size() {
entry:
  %a = mul i64 4, 1024
  %b = add i64 %a, 16
  ret i64 %b
}

const $PAGE_SIZE = i64 @page_size()
```

A pure meta block or function may use constants, LLVM scalar and aggregate
operations, and calls to other pure meta functions. It may not call builder
intrinsics, inspect the module, perform I/O, or mutate compiler state. The call
graph is evaluated lazily with memoization and cycle detection.

Addressable constants remain LLVM globals:

```llvm
@answer = constant i32 42
```

Struct constants may use named elements instead of positional order:

```llvm
%Config = type { i32 timeout, i32 retries, ptr name }

@defaults = global %Config {
  .retries = i32 3,
  .name = ptr null,
  .timeout = i32 30,
}
```

Named elements are order-independent, may not repeat a field, and must cover
every field exactly once. The field type supplies the value type when the
element omits an explicit type; an explicit type must match the field. Named
and positional elements cannot be mixed in one aggregate. This keeps adding a
field from silently shifting every later initializer.

## Size, alignment, and field offsets

`sizeof`, `alignof`, and `offsetof` are integer constant expressions:

```llvm
const $SIZE = i64 sizeof(%Config)
const $ALIGN = i64 alignof(%Config)
const $OFFSET = i64 offsetof(%Config, .retries)

static_assert sizeof(%Config) == 16, "Config size changed"
static_assert offsetof(%Config, .retries) == 4, "Config layout changed"
```

The type argument uses the normal type grammar, including named and literal
types. The field argument is a field designator. Sizes and offsets use the
target pointer width.

## Computed types

A named type can name the result of a meta call. The call runs while the alias
is resolved, so the alias has the resulting type's kind and layout:

```llvm
meta define type @word_type() {
entry:
  %bits = call i64 @pllvm.target_pointer_width()
  %ty = call type @pllvm.integer_type(%bits)
  ret type %ty
}

%word = type @word_type()
@counter = global %word zeroinitializer
```

A `meta define type` function returns a compile-time type value. Type values
can be passed as `type T` arguments and collected in lists such as
`[i32, double]`. The constructors are:

| Constructor | Result |
|---|---|
| `@pllvm.integer_type(bits)` | integer type |
| `@pllvm.float_type(kind)` | floating-point type; `kind` follows `FloatKind` order |
| `@pllvm.pointer_type([address_space])` | pointer type |
| `@pllvm.array_type(element, count)` | array type |
| `@pllvm.vector_type(element, count[, scalable])` | vector type |
| `@pllvm.struct_type(fields, packed)` | literal struct type |
| `@pllvm.function_type(result, params, vararg)` | function type |

Constructors may be called directly in a type alias, as in
`%pair = type @pllvm.struct_type([i32, double], i64 0)`, or reused from a type
meta function. They are available in pure meta functions because they only
intern a type and emit no code.


## Static assertions

`static_assert` is a compile-time check that emits no runtime code:

```llvm
static_assert <condition>, "message"
```

The condition is one of:

- A call to a pure `meta define i1` function or a built-in predicate.
- A configuration predicate: `cfg(name)`, `llvm_version >= N`,
  `target_arch = "..."`, `target_os = "..."`, `target_env = "..."`,
  `target_pointer_width = "..."`, `target_feature = "..."`, optionally
  negated with `!`.
- An integer comparison over constant expressions: `==`, `!=`, `<`, `<=`,
  `>`, `>=`.

Examples:

```llvm
static_assert cfg(fast_path), "fast path must be enabled"
static_assert target_pointer_width = "64", "requires a 64-bit target"
static_assert $PAGE_SIZE >= 4096, "page size is too small"
static_assert @pllvm.meta.size_is(i32, 4), "i32 must be 4 bytes"
```

Module-level assertions are checked after conditional pruning. Assertions inside
templates are checked per instantiation after substitution. A failure reports
the message, source location, and template arguments. Conditions support `!`,
`&&`, `||`, and parentheses; `&&` binds more tightly than `||`.

`meta if` and `#[cfg]` use the same condition grammar.

## Target extension types

LLVM target extension types are written with their LLVM spelling:

```llvm
@image = external global target("spirv.Image", i32, 1)
```

Target extension types have no null or zero constant, so a global declaration
has no initializer.

Type parameters and integer parameters are preserved in SemIR, interfaces, and
mangled template arguments, and lower to `llvm::TargetExtType`. C import and
export reject target extension types because the C ABI has no corresponding
type.
