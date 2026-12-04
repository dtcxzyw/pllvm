# pllvm

pllvm is an IR-native language. A `.pll` file is an LLVM IR module with a
compile-time layer: templates, hygienic macros, procedural macros, imports, and
C interoperability. The compiler verifies the module and passes it to clang.
Compiled programs have no pllvm runtime.

This manual has three parts:

- The **user guide** shows how to build programs, manage packages, and use the
  toolchain.
- The **language reference** defines what pllvm adds to LLVM IR.
- The **contributor guide** explains how the compiler works and how to change
  it.

## Where to start

| Goal | Start here |
|---|---|
| Build and run a first program | [Getting started](guide/getting-started.md) |
| Look up pllvm syntax or behavior | [Language reference](language/index.md) |
| Call C libraries or export a C API | [C interoperability](language/ffi.md) |
| Port an existing C build to pllvm | [Porting C with portc](guide/portc.md) |
| Write IR that optimizes well | [Writing fast IR](guide/performance.md) |
| Work on the compiler | [Contributor guide](contributing/index.md) |

If you already write LLVM IR, start with [Source syntax](language/syntax.md).
If you are new to it, read the
[LLVM Language Reference](https://llvm.org/docs/LangRef.html) alongside the
language pages: pllvm keeps LLVM's types, instructions, and semantics and
documents only its additions.

## Reading paths

- **Using pllvm:** [Getting started](guide/getting-started.md) →
  [Packages](guide/packages.md) → [Toolchain](guide/toolchain.md).
- **Learning the language:** [Source syntax](language/syntax.md) →
  [Modules](language/modules.md) → [Templates](language/templates.md) and
  [Hygienic macros](language/macros.md).
- **Hacking on the compiler:** [Architecture](contributing/architecture.md) →
  [Building](contributing/building.md) → [Testing](contributing/testing.md).
