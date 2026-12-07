# Testing

Tests run at several levels, from unit tests to host execution and cross-target
builds. Each level catches a different kind of failure.

## Test layers

- **Unit tests** cover the lexer, parser, type checker, template instantiation,
  quote expansion, hygiene, builder operations, and diagnostics.
- **Golden IR tests** compare source input with expected LLVM IR. Names and
  metadata are deterministic, so a diff is reviewed as an intentional change.
- **Execution tests** compile and run programs on the host.
- **Meta tests** exercise JIT-compiled meta functions, macros, procedural macros,
  and reflection.
- **Fuzzing** targets the parser, macro expansion, template instantiation, and
  builder operand handling.

Every fixed bug should come with a minimal regression test.

## Layout

```text
test/
  CodeGen/
  Driver/
  Execution/
  ExecutionWindows/
  Inputs/
  Link/
  MacOS/
  Meta/
  Parse/
  Sema/
  Support/
unittests/
  CodeGen/
  Driver/
  IR/
  MacOS/
  Meta/
  Parse/
  SemIR/
  Sema/
  Support/
  Syntax/
  python/tests/
```

Lit tests use `.test` and `.pll` files with FileCheck. Feature-specific
subdirectories live under the owning component suite, for example
`test/Sema/templates/`. Unit tests use LLVM's GoogleTest harness. Package-tool
tests use pytest under `python/tests/`.

## Running tests

```sh
ctest --preset dev
cmake --build --preset dev --target check-pllvm
```

To run a single lit test:

```sh
uv run lit -sv build/dev/test/Driver/version.test
```

Fuzz targets are built with `-DPLLVM_ENABLE_FUZZERS=ON`; the `fuzz` preset sets
this and selects clang++, because libFuzzer is not available in GCC. The
scheduled job runs the targets through `tools/run_fuzz.py`, which ignores a
failure only when the first frame of the reported stack belongs to LLVM or
clang. Failures in pllvm code keep their exit status.

## What to add

- A new syntax form needs a lit test in the owning component suite.
- A new optimization fact or ABI rule needs a golden IR test.
- A layout or calling-convention change needs an execution test on the affected
  target.
- A macro or template change should cover expansion, hygiene, and diagnostics.
- Debug-info changes should check locations through quotes, macros, and
  templates.
- PGO changes should exercise generation, merging, and use.

## Cross-target and platform tests

The primary execution platform is x86-64 Linux. Cross-compilation tests target
aarch64 and riscv64 through clang; aarch64 binaries also run under QEMU when the
cross toolchain is installed. Layout and ABI tests compare against clang for each
target.

macOS and Windows run the parser, Sema, Meta, CodeGen, and Support suites. The
`Driver` and `Execution` suites are gated to Linux because their golden objects
and host-execution commands assume an x86-64 Linux environment. The `Link` suite
builds static and shared artifacts and links programs against them on every
host. `ExecutionWindows` is gated to Windows and covers native executable
linking, exit codes, argv, and the PE subsystem.

`test/MacOS/` contains tests that are gated with
`REQUIRES: system-darwin`: Rust-compatible `target_arch`/`target_os` values,
dSYM creation, `--deployment-target`, and `--rpath`. They run in the macOS job
of the release workflow, alongside the rest of the lit suite.

Source features are gated by the dialect version, which equals the LLVM major
version. Lit exposes an `llvm-<major>` feature and a `%llvm_major` substitution.
Tests that need a newer LLVM use `REQUIRES` or `UNSUPPORTED`; manifest rows use
`min_llvm`, rows that only apply to one target set `target`, and textual
differences use `expect_llvm<major>` or version-specific FileCheck prefixes.
`ci.yml` runs the LLVM 24 nightly development line on Linux as the merge gate.
`release.yml` runs the supported LLVM 23 release line on Linux, macOS, and
Windows.
