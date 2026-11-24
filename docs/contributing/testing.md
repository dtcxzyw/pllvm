# Testing

## Test layers

- Unit tests cover the lexer, parser, type checker, template instantiation,
  quote expansion, hygiene, builder operations, and diagnostics.
- Golden IR tests compare source input with expected LLVM IR. Names and metadata
  are deterministic, and differences are reviewed as intentional.
- Execution tests compile and run generated programs on the host target.
- Meta tests exercise JIT-compiled meta functions, macro expansion, procedural
  macro construction, and reflection.
- Differential tests compare ABI and behavior with clang-generated C for calling
  conventions, layout, atomics, and floating point.
- Fuzzing targets the parser, macro expansion, template instantiation, and
  builder operand handling.
- Regression tests accompany every fixed bug with a minimal source test.

## Layout

```
test/
  Parse/
  Sema/
  CodeGen/
  Meta/
  Driver/
  Execution/
unittests/
  Support/
  Syntax/
  SemIR/
  IR/
python/tests/
```

Lit tests use `.test` and `.pll` files with FileCheck. Language-feature
subdirectories live under the owning component suite, for example
`test/Sema/templates/`. Unit tests use LLVM's GoogleTest harness under
`unittests/`. Execution tests cover the host and, when the cross toolchain is
installed, aarch64 under QEMU. Package-tool tests use pytest under
`python/tests/`.

## Running

```sh
ctest --preset dev
cmake --build --preset dev --target check-pllvm
```

`check-pllvm` runs lit with the built compiler. To run a single lit test:

```sh
uv run lit -sv build/dev/test/Driver/version.test
```

Parser and lexer fuzz targets are built with `-DPLLVM_ENABLE_FUZZERS=ON`.

## Verification

Hygienic macro expansion is syntax-only, so it has no LLVM module to verify.
The LLVM verifier runs after procedural-macro IR construction and again after
lowering, before clang sees the module. The builder validates operand types and
reports source locations; the verifier catches structural errors the builder
misses.

Verification failures are compiler bugs when caused by valid source, and user
errors when caused by a malformed explicit module. Every generated module is
checked in debug builds; release builds verify at the same points.

## Hygiene

Hygiene tests check that:

- Splicing the same `code` value twice produces independent fresh names.
- A quote does not capture runtime values from the enclosing scope.
- A macro does not capture names from the invocation site.
- Repeated quote evaluation diagnoses duplicate symbols at the quote location.
- Generated names are deterministic across runs.

## Cross-target and version tests

The primary execution platform is x86_64 Linux. Cross-compilation tests target
aarch64 and riscv64 through clang; aarch64 binaries also run under QEMU. Layout
and ABI tests compare against clang for each target.

Source features are gated by the dialect version, which equals the LLVM major
version. The merge gate runs against the pinned LLVM nightly revision;
release-line CI runs against the pinned LLVM release branch. `test/Driver/llvm-
differential.test` also assembles and disassembles emitted IR with a previous
LLVM installation and compares the canonical modules. Point
`PLLVM_PREVIOUS_LLVM_DIR` at that installation when configuring CMake; the test
is skipped when no previous `llvm-as` and `llvm-dis` are available. Set
`PLLVM_PREVIOUS_LLVM_VERSION=23` when running `setup.sh` to install that version
alongside the primary toolchain.

## Debug and PGO tests

Debug-info tests check that every instruction has a `!dbg` location, run
`llvm-dwarfdump --debug-line`, verify locations through quotes, macros, and
templates, and check reproducible path remapping.

PGO tests build with `--pgo-generate`, run a workload, merge profiles with
`llvm-profdata`, rebuild with `--pgo-use`, and verify the optimized binary and
profile metadata. Sample PGO is tested with line tables. Coverage is out of
scope.

## Parser coverage matrix

| Construct group | Parser/unit coverage | End-to-end coverage |
|---|---|---|
| Module items, aliases, comdats, globals | `unittests/Parse/ParserTest.cpp` | `test/CodeGen/surface-audit.pll`, `test/CodeGen/module-attributes.pll` |
| Types, named structs, arrays, vectors, pointers | `unittests/Sema/SemaTest.cpp` | `test/Execution/hello.pll`, `test/CodeGen/c-types.test` |
| Constants and block addresses | `unittests/IR/LoweringTest.cpp` | `test/Execution/asm-goto.pll` |
| Functions, attributes, personality, GC, prefix/prologue | `unittests/Sema/SemaTest.cpp` | `test/CodeGen/function-extras.pll`, `test/Driver/attribute-defaults.pll` |
| Memory, GEP, casts, PHI, select, vector ops | `unittests/IR/BuilderTest.cpp` | `test/CodeGen/aggregate-indices.pll` |
| Calls, invoke, callbr, operand bundles | `test/CodeGen/invoke-callbr.pll` | `test/Execution/asm-goto.pll` |
| Inline assembly | `test/Driver/inline-asm-target-constraints.pll` | `test/Execution/inline-asm.pll` |
| Atomics and fences | `test/Execution/atomics.pll` | `test/Execution/atomics.pll` |
| Intrinsics | `test/Driver/intrinsic-target-features*.pll` | `test/CodeGen/intrinsic-target-features*.pll` |
| Opcode families | `test/CodeGen/opcode-families.pll` | `test/CodeGen/exception-instructions.pll` |
| Metadata attachments and named metadata | `test/CodeGen/metadata.pll` | `test/Execution/debug-template.pll` |
| Templates, quotes, hygienic macros | `unittests/Parse/MacrosTest.cpp` | `test/Execution/macro-quote-local.pll`, `test/CodeGen/template-attributes.pll` |
| C FFI and importC | `test/Execution/c-types2.pll` | `test/Execution/c-export-api.pll` |
| Packages, interfaces, dependencies | `python/tests/test_package.py` | `test/Driver/package-dependency.test` |

New syntax must add a row here and a focused lit or unit test. The table is
reviewed when a construct family gains a new form.
