# Templates

Templates are typed, parameterized IR definitions. Each distinct argument list
produces a concrete definition, and the optimizer decides whether to inline it.
They fill the role that generics fill in Rust; the design follows
[Rust's generics](https://doc.rust-lang.org/reference/items/generics.html) while
keeping pllvm's IR syntax.

## Definition and instantiation

```llvm
template define T @add<T: integer>(T %a, T %b) {
entry:
  %r = add T %a, %b
  ret T %r
}

define i32 @use(i32 %x, i32 %y) {
entry:
  %r = call i32 @add<i32>(i32 %x, i32 %y)
  ret i32 %r
}
```

Angle brackets after a symbol in callee or reference position start a template
argument list. In type position, `<N x T>` remains an LLVM vector type.

## Parameters

A template parameter is either a type parameter or a value parameter:

```llvm
template define i64 @add_n<i64 N>(i64 %x) {
entry:
  %r = add i64 %x, $N
  ret i64 %r
}

template define double @scale<double F>(double %x) {
entry:
  %r = fmul double %x, $F
  ret double %r
}
```

Value parameters may be integer, floating-point, or string constants. They are
referenced as `$name` in the body. Integer arguments are arbitrary precision and
range-checked against the parameter type. Floating-point identity is the IEEE
bit pattern; string identity is the exact UTF-8 bytes. Pointer, aggregate, and
list constants are not value parameters.

Type parameters may carry a built-in constraint such as `integer`, `float`,
`ptr`, or `sized`. [Types and constants](types.md#template-parameters) lists the
constraints. There are no user-defined traits.

## Checking and monomorphization

- The body is checked after substitution at every instantiation.
- A constraint gates the type argument; it does not prove that the body's
  operations are valid for that type.
- Template-local SSA names and blocks are fresh per instantiation. Caller names
  cannot be captured.
- Instantiation is memoized by template and arguments. A recursive request with
  the same key reuses the in-progress definition, so recursive functions and
  types are allowed.
- A configurable depth limit (256 distinct nested instantiations by default)
  diagnoses divergent instantiation.
- Each instantiation is emitted as a `linkonce_odr` symbol named by the defining
  module, template name, and canonical arguments.

Template names are unique within a module; the argument list is the only
overload dimension. There is no source-level overloading.

## Assertions in templates

`static_assert` inside a template is checked per instantiation, after
substitution:

```llvm
template define T @f<T: integer>(T %x) {
entry:
  static_assert @pllvm.meta.size_le(T, 8), "T must fit in 8 bytes"
  ret T %x
}
```

A failure reports the instantiation arguments and source location. Assertions
emit no runtime code.

## Imports

A module interface carries the source of each exported template, so an importer
can instantiate it without the defining module's source file:

```llvm
import foo::{id}

define i32 @use(i32 %x) {
entry:
  %r = call i32 @id<i32>(i32 %x)
  ret i32 %r
}
```

The instantiation is emitted in the importing module as `linkonce_odr` and is
mangled with the defining module path, not the importer. Constraints, attribute
defaults, target overrides, and nested instantiations are rechecked at each use
site.

## Choosing a mechanism

Use a template when the abstraction is a typed IR definition parameterized by
types or constants. Use a [hygienic macro](macros.md) when the abstraction is a
syntax fragment. Use a [procedural macro](proc-macros.md) when generation needs
to inspect or mutate IR directly through the builder.
