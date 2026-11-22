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

The LLVM verifier runs after macro expansion and after procedural macro
execution, before clang sees the module. The builder validates operand types and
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
version. The suite runs against the pinned LLVM release; upgrade branches run
differential tests between the old and new LLVM releases.

## Debug and PGO tests

Debug-info tests check that every instruction has a `!dbg` location, run
`llvm-dwarfdump --debug-line`, verify locations through quotes, macros, and
templates, and check reproducible path remapping.

PGO tests build with `--pgo-generate`, run a workload, merge profiles with
`llvm-profdata`, rebuild with `--pgo-use`, and verify the optimized binary and
profile metadata. Sample PGO is tested with line tables. Coverage is out of
scope.
