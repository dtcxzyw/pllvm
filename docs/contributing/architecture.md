# Compiler Architecture

The compiler is a C++ program that links LLVM and clang in-process. MLIR is
present because the pinned clang build enables ClangIR; pllvm does not use MLIR
APIs directly. It lexes and parses an IR-like source language into a compact
syntax tree, checks it into a semantic IR, constructs an in-memory LLVM module,
verifies it, and hands it to the clang driver for code generation and linking.

## Pipeline

1. Lex the source into a tokenized buffer.
2. Evaluate configuration predicates, validate both branches, and prune
   untaken branches.
3. Expand hygienic macros over the token stream. Macro bodies are JIT-compiled
   and executed; quote templates were pre-parsed for macros and meta functions,
   and the syntax builder recursively instantiates splice subtrees and
   concatenates multiple template sections.
4. Parse the expanded stream. The parser splices the carried macro fragment
   trees instead of reparsing generated quote tokens.
5. Check the parse tree into SemIR: resolve names, check types, instantiate
   templates, evaluate constants, and monomorphize.
6. Execute procedural macros and build the module through the builder.
7. Verify each lowered function, then verify the complete module.
8. Hand the verified module to clang for code generation, assembly, and
   linking.

## Frontend data model

The frontend has no AST. It follows the data-oriented Carbon model:

- The lexer produces a dense `TokenizedBuffer`.
- The parser produces a postorder `ParseTree` stored in a dense vector and
  indexed by 32-bit node IDs. Nodes carry syntax only, plus subtree sizes for
  fast traversal.
- The parser is hand-written and enters module items, function headers, blocks,
  instructions, types, operands, constants, metadata attachments, operand
  bundles, block lists, and attribute lists into postorder nodes. Constant,
  value-expression, and opcode-specific instruction operand grammar lives in
  `pllvmParse`; Sema supplies name resolution and SemIR construction through
  `InstructionParserHost`.
- Checking produces `SemIR`: dense instruction arrays, 32-bit typed IDs,
  interned scalar types, fixed-size instruction headers, and side tables for
  variable operands, attributes, and metadata. SemIR carries parse-tree
  backreferences for diagnostics.
- Lowering consumes SemIR and constructs LLVM IR. It does not walk the parse
  tree.

## Components

The repository uses LLVM-like component libraries:

```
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
library/libc/           bundled libc declarations
tools/pllvm/            compiler driver
unittests/              C++ unit tests
test/                   lit/FileCheck and execution tests
```

The component libraries depend only on the libraries listed for them, so the
link graph stays acyclic:

```
pllvmSupport
pllvmSyntax    -> pllvmSupport
pllvmSemIR     -> pllvmSupport pllvmSyntax
pllvmIR        -> pllvmSemIR pllvmSupport
pllvmMeta      -> pllvmIR pllvmSemIR pllvmSyntax pllvmSupport
pllvmParse     -> pllvmMeta pllvmSemIR pllvmSyntax pllvmSupport
pllvmCodeGen   -> pllvmIR pllvmSemIR pllvmSupport
pllvmSema      -> pllvmCodeGen pllvmMeta pllvmParse pllvmSemIR pllvmSyntax
                  pllvmSupport
pllvmDriver    -> all component libraries
```

Sema uses Meta as a compile-time evaluation service and CodeGen for C header
import and C ABI classification. Meta depends on Syntax, SemIR, and IR, but
never on Sema. CodeGen depends on SemIR and IR, but never on Sema or Meta.
Builder interfaces live in `pllvmIR`, so `pllvmMeta` does not depend on
`pllvmCodeGen`.

## Meta execution and builder ABI

All meta code is compiled to LLVM IR and executed with LLVM ORC `LLJIT` through
`meta::JITExecutor`. Values cross the boundary as boxed meta-value handles;
strings expose pointer plus length, lists pointer plus count, and compiler
objects use opaque handles. Host helpers dispatch arithmetic, aggregates,
quotes, runtime calls, and builder intrinsics. The interpreter is retained only
as an internal reference implementation and is not on the production path.
The JIT registers the `pllvmIR` builder C ABI on its main JITDylib. Builder
calls use the current builder, which also backs `@pllvm.current_module` and
`@pllvm.verify_module`.

Module interfaces are emitted in a versioned `pllvm-interface` format that
records the module path, target, configuration, visible functions, globals, and
type encodings. `pllvm iface dump` reads either source or an emitted `.plli`
file.

## Meta execution

Meta code is JIT-compiled with LLVM ORC and runs in the compiler process.
Builder intrinsics are declared as `@pllvm.*` external functions; the JIT
resolves them to C++ functions taking opaque handles. Strings cross the
boundary as pointer plus length, arrays as pointer plus count. No runtime
library is involved.

Hygienic macro bodies and procedural macros share the JIT executor. Quotes
construct code fragments through the quote builder ABI. At macro and
meta-function definition collection the syntax builder pre-parses quote
templates with placeholders for every splice kind and assigns template IDs;
quote pieces carry those IDs. Expansion instantiates runtime splice tokens into
ParseTree-backed `SyntaxFragment`s, recursively instantiates code-splice
arguments that carry template IDs, and concatenates multiple template sections
through `MacroInsertion`. The main parser splices the trees instead of
reparsing generated quote tokens. Procedural macros run in their post-check
phase and construct IR directly through the builder. The lowered module is
verified after procedural macro execution.

The driver owns one shared `LLVMContext`; every module unit owns one `Module`.
Handles are
compiler-owned and stable until the object is erased. Erasing an object
invalidates its handle and its children. One meta execution mutates one module
at a time; parallel compilation uses separate contexts and modules.

## Verification and errors

Hygienic macro expansion is syntax-only, so it has no LLVM module to verify.
The LLVM verifier runs after procedural-macro IR construction, per function
during lowering, and again on the complete module before clang sees it. The
builder validates operand types and reports source locations; per-function
verification maps a verifier failure back to the offending instruction's source
location, and the verifier catches structural errors the builder misses.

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
