# Compiler Architecture

The compiler is a C++ program that links LLVM and clang in-process. MLIR is
present because the pinned clang build enables ClangIR; pllvm does not use MLIR
APIs directly. It parses an IR-like source language, executes compile-time code
through LLVM ORC, builds an in-memory LLVM module, verifies it, and hands it to
the clang driver for code generation and linking.

## Pipeline

1. Parse the source, including both branches of conditional compilation.
2. Evaluate configuration predicates and prune `meta if` branches.
3. Expand hygienic macros. Macro bodies are JIT-compiled and executed.
4. Resolve names, check types, instantiate templates, and monomorphize.
5. Execute procedural macros and build the module through the builder.
6. Verify the module with the LLVM verifier.
7. Hand the verified module to clang for code generation, assembly, and
   linking.

The parser covers LLVM IR syntax plus the meta notation. Ordinary IR is not
lowered from a separate high-level representation; the parser produces the
object layer directly.

## Components

The repository uses LLVM-like component libraries:

```
include/pllvm/          public headers
lib/
  Support/              diagnostics, source manager, utilities
  AST/                  parsed IR and meta constructs
  Parse/                lexer and parser
  Sema/                 name resolution, types, templates
  IR/                   LLVM IR construction and builder interfaces
  Meta/                 compile-time evaluation, JIT, builder
  CodeGen/              clang integration, ABI, code generation
  Driver/               CLI and pipeline
tools/pllvm/            compiler driver
unittests/              C++ unit tests
test/                   lit/FileCheck and execution tests
```

Dependencies point downward and stay acyclic:

```
Support -> AST -> Parse
               -> Sema
               -> IR -> Meta -> CodeGen -> Driver
```

Builder interfaces live in `pllvmIR` so `pllvmMeta` does not depend on
`pllvmCodeGen`.

## Meta execution

Meta code is JIT-compiled with LLVM ORC and runs in the compiler process with
the same LLVM IR semantics as runtime code. Builder intrinsics are declared as
`@pllvm.*` external functions; the JIT resolves them to C++ functions taking
opaque handles. Strings cross the boundary as pointer plus length, arrays as
pointer plus count. No runtime library is involved.

Every compilation unit owns one `LLVMContext` and one `Module`. Handles are
compiler-owned and stable until the object is erased. Erasing an object
invalidates its handle and its children. One meta execution mutates one module
at a time; parallel compilation uses separate contexts and modules.

## Verification and errors

The LLVM verifier runs after macro expansion and after procedural macro
execution, before clang sees the module. The builder validates operand types and
reports source locations; the verifier catches structural errors the builder
misses.

Recoverable failures use `llvm::Error` or `llvm::Expected<T>`. User errors go
through the diagnostic engine with stable IDs, source locations, notes, and
fix-its where possible. Fatal invariants use `llvm_unreachable`; exceptions and
RTTI are forbidden.

## Clang integration

The compiler prefers in-process clang driver APIs and falls back to invoking
`clang` as a subprocess where necessary. clang supplies the target backend, ABI
lowering, object emission, assembly, startup files, libc, and linking. ClangIR
is enabled by default in the nightly clang build, so MLIR is a required build
dependency; pllvm does not call MLIR APIs directly.

## Build system

CMake and Ninja build the component libraries and the `pllvm` tool. Each
component is its own static library, and the dependency graph above is enforced
by the link graph. `find_package(LLVM CONFIG)`, `find_package(Clang CONFIG)`,
and `find_package(MLIR CONFIG)` locate the toolchain.

## Package tool

The package tool is a separate Python 3.11+ layer, not part of the compiler
binary. It uses the uv-managed `tomlkit` dependency for comment-preserving
manifest reads and edits, resolves git and path dependencies, builds the package
graph, runs `build.py`, and invokes the C++ compiler and clang. Compiled programs
do not depend on Python.
