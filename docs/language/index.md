# Language Reference

pllvm source is LLVM IR with a compile-time layer. The
[LLVM Language Reference](https://llvm.org/docs/LangRef.html) remains the
reference for modules, types, instructions, attributes, and metadata. This part
of the manual documents what pllvm adds on top of that baseline.

A small program looks like this:

```llvm
import pllvm.libc.posix::{write}

@msg = private unnamed_addr constant [6 x i8] c"hello\0A"

define i32 @main() {
entry:
  %n = call i64 @write(i32 1, ptr @msg, i64 6)
  ret i32 0
}
```

The import brings libc declarations into scope, the body is ordinary IR, and
clang supplies startup code and linking.

## What pllvm adds

- **A compile-time layer.** Templates, hygienic macros, procedural macros, and
  meta functions generate or transform IR before the program is emitted. The
  layer is erased from the runtime program. The design follows Rust's
  [generics](https://doc.rust-lang.org/reference/items/generics.html) and
  [macros](https://doc.rust-lang.org/reference/macros.html).
- **Modules and imports.** Each file is a module with a path, an interface, and
  explicit imports.
- **C interoperability.** `importC` lowers C headers into pllvm declarations,
  and `#[c_export]` generates a C API and header.
- **Explicit codegen policy.** pllvm does not infer overflow flags, aliasing
  facts, alignment, or fast-math permissions for you. A few defaults are
  available as opt-ins.

## How this reference is organized

1. [Execution model](execution-model.md) explains the runtime, targets, and
   compilation phases.
2. [Source syntax](syntax.md) introduces the notation added to LLVM IR.
3. [Types and constants](types.md) covers field names, compile-time types,
   constants, layout, and assertions.
4. [Modules and imports](modules.md) describes file-to-module mapping,
   visibility, link names, and interfaces.
5. [Templates](templates.md), [hygienic macros](macros.md), and
   [procedural macros](proc-macros.md) cover the compile-time layer.
6. [C interoperability](ffi.md) covers declarations, `importC`, C exports, and
   the bundled libc package.
7. [Attributes and defaults](attributes.md) covers opt-in attributes, fast-math,
   and target settings.

Read the LLVM LangRef first if you need the IR syntax. The pages here assume
that baseline and describe only pllvm-specific behavior.
