# Execution Model and Dialect

## LLVM baseline

Runtime behavior is the LLVM IR abstract machine. The [LLVM Language
Reference](https://llvm.org/docs/LangRef.html) defines types, instructions,
undefined behavior, poison, provenance, memory, and concurrency. pllvm does not
redefine them.

A pllvm program is a set of LLVM IR modules. The compiler rejects constructs
that the linked LLVM version does not support and reports the required version.

## Execution model

Programs are compiled ahead of time. The frontend builds an in-memory LLVM
module; clang generates object code, assembles, and links. There is no runtime
JIT and no interpreter in the deployment model.

Compile-time meta code is JIT-compiled inside the compiler, but that is an
implementation detail. Meta execution is erased before the runtime program is
produced and does not change the runtime semantics of generated code.

## Dialect version

pllvm's major version equals the LLVM major version it targets. pllvm 24.x
targets LLVM 24.

- During development, the dialect tracks LLVM nightly and the LangRef at the
  tracked revision is normative.
- A release line pins an LLVM release branch. The LangRef and the frozen pllvm
  dialect at that release are normative for that line.
- Features that require post-release LLVM changes are not part of a release
  line.

## Targets

The same source is valid on every supported target, subject only to target
facts that the source expresses explicitly. Target triple, data layout, address
spaces, calling conventions, target-specific attributes, and target-specific
intrinsics follow LLVM mechanisms. The compiler sets the target triple and data
layout from the build target; source files cannot override them. Default CPU,
features, and tuning come from the build target; a non-external function may
override them with `#[target(...)]`. Portable code does not depend on target
facts implicitly. Binary portability is not a goal.

## Safety

There is no safe/unsafe split. A well-formed program can have undefined behavior
under the LLVM IR rules. The verifier checks that the generated module is
structurally valid; it does not prove the absence of undefined behavior.
Checked operations are library or macro facilities built from ordinary IR and
add no new language semantics.

## Compilation phases

1. Lex the source, including both branches of conditional compilation.
2. Evaluate configuration predicates, validate both branches, and prune
   untaken branches.
3. Expand hygienic macros over the token stream.
4. Parse the expanded stream into the syntax tree.
5. Resolve names, check types, instantiate templates, and monomorphize.
6. Execute procedural macros and build the module in memory.
7. Verify the module with the LLVM verifier.
8. Hand the module to the clang driver for code generation and linking.

The observable order is fixed: configuration, macro expansion, parsing, type
checking and template instantiation, procedural macro execution, verification.
Untaken branches are validated before pruning but are never checked or
emitted.
