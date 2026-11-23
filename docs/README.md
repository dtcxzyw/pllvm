# pllvm Documentation

pllvm is a general-purpose programming language whose runtime semantics are the
LLVM IR abstract machine. Programs are written in LLVM IR syntax, extended with
templates, hygienic macros, and procedural macros that construct IR in memory
at compile time.

The compiler is under active development. This manual describes the language
and toolchain. The current tree compiles ordinary IR, conditional compilation,
templates, hygienic and procedural macros, imports, C headers, debug line
tables, and profile-guided optimization on the host target.

## Where to start

| Goal | Start here |
|---|---|
| Build and run a first program | [Getting started](guide/getting-started.md) |
| Look up pllvm-specific syntax or behavior | [Language reference](language/README.md) |
| Call C libraries or export a C API | [C interoperability](language/ffi.md) |
| Write IR that optimizes well | [Writing fast IR](guide/performance.md) |
| Work on the compiler | [Contributor guide](contributing/README.md) |
| Read the current release notes | [Release notes](releases.md) |

## How this manual is organized

- `language/` defines the language. It documents the additions to LLVM IR:
  source syntax, modules, templates, macros, C interoperability, and default
  policy. The [LLVM Language
  Reference](https://llvm.org/docs/LangRef.html) remains the reference for the
  IR baseline.
- `guide/` explains how to use the toolchain for common tasks such as building
  packages, debugging, and profiling.
- `contributing/` documents the compiler architecture, build, tests, and
  development workflow.

The language reference is normative for pllvm-specific behavior; the LLVM
LangRef defines the IR baseline. The guide shows how to apply the language. The
manual does not include working design notes or scratch material.

- [Design traceability](contributing/traceability.md)
