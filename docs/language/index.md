# Language Reference

pllvm is an IR-native language. The runtime part of a program is LLVM IR, so
the [LLVM Language Reference](https://llvm.org/docs/LangRef.html) is the
reference for modules, types, constants, functions, instructions, attributes,
and metadata. This manual documents only what pllvm adds to that baseline.

pllvm adds a compile-time layer for templates, hygienic macros, and procedural
macros, plus a source-level module and import model, C interoperability, and a
policy for codegen defaults. The compile-time layer is erased before the
program runs.

## What this reference covers

- [Execution model and dialect](execution-model.md): AOT compilation, dialect
  versioning, and the LLVM baseline.
- [Source syntax](syntax.md): the pllvm notation added to LLVM IR.
- [Compile-time types and constants](types.md): meta types, template parameter
  kinds, constants, and static assertions.
- [Modules](modules.md): imports, visibility, link names, and template
  mangling.
- [Templates](templates.md): typed parameterized definitions.
- [Macros](macros.md): hygienic macros, procedural macros, and the builder.
- [C interoperability](ffi.md): libc, header imports, and C exports.
- [Attributes and codegen defaults](attributes.md): pllvm's opt-in defaults
  and fast-math policy.

Read the LLVM LangRef first if you need the IR syntax. The pages here assume
that baseline and describe only the additions and decisions that are specific
to pllvm.
