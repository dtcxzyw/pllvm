# Compiler Architecture

The compiler is a C++ program that links LLVM and clang in-process. It parses an
IR-like source language into a compact syntax tree, checks it into a semantic
IR, builds an in-memory LLVM module, verifies it, and hands it to clang. MLIR is
a transitive dependency of the pinned clang build because ClangIR is enabled;
pllvm does not call MLIR APIs.

## Pipeline

1. Lex the source into a dense token buffer.
2. Evaluate configuration predicates, validate both branches, and prune the
   untaken branch.
3. Expand hygienic macros. Macro bodies are JIT-compiled and executed; quote
   templates are instantiated into syntax fragments.
4. Parse the expanded source. The parser splices macro fragments instead of
   reparsing generated text.
5. Check the parse tree into SemIR: resolve names, check types, instantiate
   templates, evaluate constants, and monomorphize.
6. Execute procedural macros and build the module through the builder.
7. Verify each lowered function, then verify the complete module.
8. Hand the module to clang for code generation, assembly, and linking.

```mermaid
flowchart TD
  Source["source .pll"] --> Lex["lex"]
  Lex --> Config["evaluate configuration"]
  Config --> Hygienic["expand hygienic macros"]
  Hygienic --> Parse["parse"]
  Parse --> Sema["check names and types, instantiate templates"]
  Sema --> Proc["execute procedural macros"]
  Proc --> Lower["lower to LLVM IR"]
  Lower --> Verify["verify"]
  Verify --> Clang["clang codegen and link"]
```

## Frontend data model

The frontend has no AST. It follows the data-oriented Carbon model:

- The lexer produces a `TokenizedBuffer`.
- The parser produces a postorder `ParseTree` in a dense vector, indexed by
  32-bit node IDs. Nodes carry syntax and subtree sizes.
- The parser is hand-written and enters module items, function headers, blocks,
  instructions, types, operands, constants, metadata attachments, operand
  bundles, block lists, and attribute lists. Constant and instruction operand
  grammar lives in `pllvmParse`; Sema supplies name resolution and SemIR
  construction through `InstructionParserHost`.
- Checking produces `SemIR`: dense instruction arrays, 32-bit typed IDs,
  interned scalar types, fixed-size instruction headers, and side tables for
  variable operands, attributes, and metadata. SemIR keeps parse-tree
  backreferences for diagnostics.
- Lowering consumes SemIR and constructs LLVM IR. It does not walk the parse
  tree.

## Components

The repository uses LLVM-like component libraries:

```text
include/pllvm/          public headers
lib/
  Support/              diagnostics, source manager, utilities
  Syntax/               tokenized buffer, parse tree, code fragments
  Parse/                lexer and parser
  SemIR/                semantic IR stores, typed ids, side tables
  Sema/                 name resolution, types, templates -> SemIR
  IR/                   LLVM IR construction and builder interfaces
  Meta/                 compile-time evaluation, JIT, macros, proc macros
  CodeGen/              clang integration, C import, ABI, code generation
  Driver/               CLI and pipeline
library/                bundled toolchain modules
tools/pllvm/            compiler driver
unittests/              C++ unit tests
test/                   lit/FileCheck and execution tests
```

Each arrow points from a component to the libraries it links. The graph is
acyclic, and `pllvmDriver` depends on every component:

```mermaid
flowchart RL
  Support["pllvmSupport"]
  Syntax["pllvmSyntax"]
  SemIR["pllvmSemIR"]
  IR["pllvmIR"]
  Meta["pllvmMeta"]
  Parse["pllvmParse"]
  CodeGen["pllvmCodeGen"]
  Sema["pllvmSema"]
  Driver["pllvmDriver"]

  Syntax --> Support
  SemIR --> Support
  SemIR --> Syntax
  IR --> SemIR
  IR --> Support
  Meta --> IR
  Meta --> SemIR
  Meta --> Syntax
  Meta --> Support
  Parse --> Meta
  Parse --> SemIR
  Parse --> Syntax
  Parse --> Support
  CodeGen --> IR
  CodeGen --> SemIR
  CodeGen --> Support
  Sema --> CodeGen
  Sema --> Meta
  Sema --> Parse
  Sema --> SemIR
  Sema --> Syntax
  Sema --> Support
  Driver --> Sema
  Driver --> CodeGen
  Driver --> Meta
  Driver --> Parse
  Driver --> SemIR
  Driver --> IR
  Driver --> Syntax
  Driver --> Support
```

Sema uses Meta as a compile-time evaluation service and CodeGen for C header
import and C ABI classification. Meta depends on Syntax, SemIR, and IR, but never
on Sema. CodeGen depends on SemIR and IR, but never on Sema or Meta. Builder
interfaces live in `pllvmIR`, so `pllvmMeta` does not depend on `pllvmCodeGen`.

## Meta execution

All meta code is compiled to LLVM IR and executed with LLVM ORC `LLJIT` through
`meta::JITExecutor`. Values cross the boundary as boxed meta-value handles:
strings expose pointer plus length, lists pointer plus count, and compiler
objects use opaque handles. Host helpers dispatch arithmetic, aggregates,
quotes, runtime calls, and builder intrinsics. Meta functions accept the full
LLVM instruction set; atomics, exception handling, varargs, and LLVM intrinsics
lower to real LLVM IR, and only operations that cross the compiler-object ABI
go through a host helper. The interpreter is retained only as an internal
reference and is not on the production path.

The JIT registers the `pllvmIR` builder C ABI on its main JITDylib. Builder calls
use the current builder, which also backs `@pllvm.current_module` and
`@pllvm.verify_module`. The driver owns one shared `LLVMContext`; each module
unit owns one `Module`. Handles are compiler-owned and stable until the object is
erased. Erasing an object invalidates its handle and its children.

Hygienic macros and procedural macros share the JIT executor. Hygienic expansion
builds syntax fragments through the quote builder ABI; procedural macros run
after checking and construct IR directly through the builder. The lowered module
is verified after procedural macro execution.

## Verification and errors

Hygienic macro expansion is syntax-only, so it has no LLVM module to verify. The
LLVM verifier runs after procedural-macro construction, per function during
lowering, and again on the complete module before clang sees it. The builder
validates operand types and reports source locations; per-function verification
maps a verifier failure back to the offending instruction. The verifier catches
structural errors the builder misses.

Recoverable failures use `llvm::Error` or `llvm::Expected<T>`. User errors go
through the diagnostic engine with stable IDs, source locations, notes, and
fix-its where possible. Fatal invariants use `llvm_unreachable`; exceptions and
RTTI are forbidden.

## Clang integration

The compiler prefers in-process clang driver APIs and falls back to invoking
`clang` where necessary. clang supplies the target backend, ABI lowering, object
emission, assembly, startup files, libc, and linking. The pinned clang build
enables ClangIR, which makes MLIR a build dependency; pllvm does not call MLIR
APIs.

## Build system

CMake and Ninja build the component libraries and the `pllvm` tool. Each
component is a static library, and the dependency graph above is enforced by the
link graph. `find_package(LLVM CONFIG)`, `find_package(Clang CONFIG)`, and
`find_package(MLIR CONFIG)` locate the toolchain.

## Package tool

The package tool is a separate Python 3.11+ layer. It reads and edits
`pllvm.toml` with `tomlkit`, resolves git and path dependencies, builds the
package graph, runs `build.py`, and invokes the compiler and clang. Compiled
programs do not depend on Python.
