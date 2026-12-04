# Execution Model

## The runtime is LLVM IR

Runtime behavior is the LLVM IR abstract machine. The
[LLVM Language Reference](https://llvm.org/docs/LangRef.html) defines types,
instructions, undefined behavior, poison, provenance, memory, and concurrency.
pllvm does not redefine any of them.

A program is a set of LLVM IR modules. The compiler rejects constructs that the
linked LLVM version does not support and reports the version it needs.

## Ahead-of-time compilation

Programs are compiled ahead of time. The frontend builds an in-memory LLVM
module; clang emits object code, assembles, and links. There is no runtime JIT
and no interpreter in the deployment model.

Compile-time meta code is JIT-compiled inside the compiler. That is an
implementation detail: meta execution is erased before the runtime program is
produced and does not change the semantics of the generated code.

## Dialect version

pllvm's major version matches the LLVM major version it targets. pllvm 24.x
targets LLVM 24.

During development, the dialect follows the pinned LLVM nightly and the LangRef
at that revision is normative. A release line pins an LLVM release branch, and
the LangRef plus the frozen pllvm dialect at that release are normative for the
line. Features that require post-release LLVM changes do not belong to a
release line.

## Targets

The same source is valid on every supported target, subject to target facts the
source expresses explicitly. Target triples, data layouts, address spaces,
calling conventions, target attributes, and target intrinsics follow LLVM.

The compiler sets the target triple and data layout from the build target;
sources cannot override them. Default CPU, features, and tuning come from the
build target. A non-external function can override them with `#[target(...)]`.
Portable code does not depend on implicit target facts, and binary portability
is not a goal.

## Safety

There is no safe/unsafe split. A well-formed program can have undefined behavior
under the LLVM IR rules. The verifier checks that the module is structurally
valid; it does not prove the absence of undefined behavior. Checked operations
are library or macro facilities built from ordinary IR and add no new language
semantics.

## Compilation phases

1. Lex the source, including both branches of conditional compilation.
2. Evaluate configuration predicates, validate both branches, and prune the
   untaken branch.
3. Expand hygienic macros.
4. Parse the expanded source into a syntax tree.
5. Resolve names, check types, instantiate templates, and monomorphize.
6. Execute procedural macros and build the module.
7. Verify the module with the LLVM verifier.
8. Hand the module to the clang driver for codegen and linking.

The observable order is fixed: configuration, hygienic expansion, parsing, type
checking, procedural macro execution, verification. Untaken branches are
validated for syntax and extent but are never name-resolved or emitted.
