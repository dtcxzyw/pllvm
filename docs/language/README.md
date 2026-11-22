# Language Reference

pllvm is an IR-native language. Runtime code is ordinary LLVM IR: modules,
types, SSA values, basic blocks, instructions, attributes, and metadata keep
their LLVM spelling and meaning. The language adds a compile-time layer for
templates, hygienic macros, and procedural macros. That layer is erased before
the program runs.

This reference describes the intended language. Runtime behavior is inherited
from the LLVM IR abstract machine; pllvm does not define its own integer,
floating-point, memory, or undefined-behavior semantics.

## The object layer and the meta layer

The **object layer** is the program that runs. It consists of LLVM modules,
functions, globals, instructions, attributes, and metadata. Ordinary IR syntax
is unchanged; no high-level constructs are lowered into it.

The **meta layer** runs during compilation. It contains templates, macros,
procedural macros, meta functions, compile-time constants, and configuration
predicates. Meta code is JIT-compiled, manipulates the IR through the LLVM API,
and disappears from the generated program.

All generated IR is built in memory. The compiler never produces textual IR as
an intermediate codegen path. After verification, the module is handed to the
clang driver for code generation and linking.

## Reading order

1. [Semantics](semantics.md) explains the execution model and the LLVM
   baseline.
2. [Source syntax](syntax.md) covers the surface notation.
3. [Types](types.md) covers runtime types, meta types, constants, and static
   assertions.
4. [Functions and instructions](functions.md) covers ordinary IR code.
5. [Modules](modules.md) covers imports, visibility, and link names.
6. [Templates](templates.md) covers typed parameterized definitions.
7. [Macros](macros.md) covers hygienic macros, procedural macros, and the
   builder.
8. [C interoperability](ffi.md) covers libc, header imports, and C exports.
9. [Attributes](attributes.md) covers codegen defaults and optimization facts.

The pages assume familiarity with LLVM IR. Readers new to LLVM should keep the
[LLVM Language Reference](https://github.com/llvm/llvm-project/blob/main/llvm/docs/LangRef.md)
open while reading.
