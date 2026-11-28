# Release Notes

## pllvm 24.0.0

The first toolchain release tracks LLVM 24 and defines the pllvm dialect on top
of the LLVM IR abstract machine.

- LLVM-IR-shaped source with `%` SSA values, `@` symbols, and ordinary IR
  instructions.
- Hand-written lexer and iterative parser feeding a postorder `ParseTree`.
- Dense SemIR with 16-byte instruction headers and parse-tree backreferences.
- `#[cfg]`, `meta if`, `const`, `static_assert`, and pure meta functions.
- Type and value templates with monomorphization and `_pllvm_v3_` mangling.
- Hygienic macros with `quote` and `$` splice, plus procedural macros.
- Module imports with selective lists, aliases, globs, and interface dumps.
- `importC`, bundled `pllvm.libc` declarations, and `#[c_export]` headers.
- Explicit attributes, target overrides, extension attributes, debug line
  tables, PGO instrumentation/use, and cross-target code generation.
- CMake/Ninja builds, lit and GoogleTest suites, sanitizer presets, and a
  tomlkit-based package tool.
- `pllvm export` writes preprocessed LLVM IR and a clang-only Makefile for a
  package graph.
