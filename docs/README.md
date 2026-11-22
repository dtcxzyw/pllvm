# pllvm Documentation

pllvm is a general-purpose programming language whose runtime semantics are the
LLVM IR abstract machine. Programs are written in LLVM IR syntax, extended with
templates, hygienic macros, and procedural macros that construct IR in memory
at compile time.

The compiler is under active development. This manual describes the intended
language and toolchain; the current tree contains the compiler scaffold and a
version stub.

## Where to start

| Goal | Start here |
|---|---|
| Build and run a first program | [Getting started](guide/getting-started.md) |
| Look up source syntax or semantics | [Language reference](language/README.md) |
| Call C libraries or export a C API | [C interoperability](language/ffi.md) |
| Work on the compiler | [Contributor guide](contributing/README.md) |

## How this manual is organized

- `language/` defines the language. It is the reference for runtime semantics,
  source syntax, modules, templates, macros, C interoperability, and
  attributes.
- `guide/` explains how to use the toolchain for common tasks such as building
  packages, debugging, and profiling.
- `contributing/` documents the compiler architecture, build, tests, and
  development workflow.

The language reference is normative for behavior. The guide shows how to apply
it. Working design notes and scratch material are not part of this manual.
