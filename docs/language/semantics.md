# Semantics

## Runtime semantics

pllvm's runtime semantics are exactly the LLVM IR abstract machine described by
the LLVM Language Reference. The language does not define separate rules for
integers, floating point, overflow, memory, undefined behavior, poison,
provenance, or concurrency.

A pllvm program is a set of LLVM IR modules. Types, instructions, attributes,
and metadata have their LLVM meaning. Any restriction pllvm adds is an explicit
dialect restriction, never a silent redefinition.

## Execution model

Programs are compiled ahead of time. The frontend builds an in-memory LLVM
module; clang then generates object code, assembles, and links. There is no
runtime JIT and no interpreter in the deployment model.

Compile-time meta code may be JIT-compiled inside the compiler, but that is a
compiler implementation detail. Meta execution is erased before the runtime
program is produced, and it cannot change the runtime semantics of generated
code.

## Dialect version

pllvm's major version equals the LLVM major version it targets. pllvm 24.x
targets LLVM 24.

- During development, the dialect tracks LLVM nightly and the LLVM LangRef at
  the tracked revision is normative.
- A release line pins an LLVM release branch. The LLVM LangRef and the frozen
  pllvm dialect at that release are normative for that line.
- Features that require post-release LLVM changes are not part of a release
  line.

The compiler rejects constructs that the linked LLVM version does not support
and reports the version that introduced them.

## Portability and targets

The same source is valid on every supported target, subject only to target
facts that the source expresses explicitly. Target triple, data layout, address
spaces, calling conventions, target-specific attributes, and target-specific
intrinsics follow LLVM IR mechanisms. Portable code does not depend on them
implicitly.

Binary portability is not a goal. A program compiled for one target is not
expected to run on another.

## Safety and undefined behavior

There is no safe/unsafe split. A well-formed pllvm program can have undefined
behavior under the LLVM IR rules. The verifier checks that the generated module
is structurally valid; it does not prove the absence of undefined behavior.

Checked operations are library or macro facilities built from ordinary IR.
They emit explicit checks and do not add new language semantics.

## Compilation phases

The compiler normally proceeds in this order:

1. Parse the source, including both branches of conditional compilation.
2. Evaluate configuration predicates and prune untaken branches.
3. Expand hygienic macros.
4. Resolve names, check types, instantiate templates, and monomorphize.
5. Execute procedural macros and build the module in memory.
6. Verify the module with the LLVM verifier.
7. Hand the module to the clang driver for code generation and linking.

The exact implementation may fuse steps, but the observable order is fixed:
configuration, macro expansion, type checking and template instantiation,
procedural macro execution, verification.
