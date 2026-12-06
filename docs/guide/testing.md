# Testing

Test targets use a generated harness by default. A test function is an ordinary
`void ()` definition marked with `#[test]`; `#[ignore]` skips it unless the
runner asks for ignored tests.

```llvm
import pllvm.test.assert

@message = private constant [5 x i8] c"okay\00"

#[test]
define void @adds() {
entry:
  %sum = add i32 20, 22
  %ok = icmp eq i32 %sum, 42
  call void @assert(i1 %ok, ptr @message)
  ret void
}
```

`library/test/assert.pll` provides `assert`, `assert_eq_i64`, `assert_ne_i64`,
and `fail`. A failed assertion prints its message and exits with status 1. The
Python runner starts one process per test, so a failure or crash cannot affect
the other tests.

## Layout

`tests/*.pll` files and `tests/*/main.pll` directories are integration test
targets. One library unit-test executable is built from `src/lib.pll` when
`pllvm test` runs without an explicit target selection. `pllvm test --lib`
runs only the library tests; `pllvm test --tests` runs only integration tests;
`pllvm test --test integration` selects one integration target.

The first positional argument filters test names. Use `--exact` for exact
names and `--skip` to exclude names:

```sh
pllvm test
pllvm test adds
pllvm test --exact adds
pllvm test --skip slow
pllvm test --list
pllvm test --ignored
pllvm test --include-ignored
```

The runner also accepts `--test-threads N`, `--nocapture`, `--show-output`,
`--fail-fast`/`--no-fail-fast`, `--shuffle`, `--seed N`, and
`--format=pretty|json`. Arguments after `--` are passed to every test binary.

## Test targets without a harness

An existing test that defines its own `main` keeps working: pllvm infers
`harness = false` when the source has `@main` and no `#[test]`. Set the field
explicitly to be unambiguous:

```toml
[[test]]
name = "legacy"
path = "tests/legacy.pll"
harness = false
```

A harness target must not define `main`; the generated harness supplies it.

## Fix-its

`pllvm fix` runs a check, applies the compiler fix-its that do not overlap, and
repeats until the tree is clean. It refuses to modify a dirty or non-git tree
unless the corresponding `--allow-dirty`, `--allow-staged`, or `--allow-no-vcs`
flag is given. `--all`, `--all-targets`, `--lib`, `--tests`, and the other
package selection options choose what to check.

```sh
pllvm fix
pllvm fix --all-targets
pllvm fix --allow-dirty
```

## Current scope

The generated registry collects `#[test]` functions from the target root
module. Tests in imported support modules and unit-test harnesses for binary
targets are not registered yet; use an integration test target for those.
Benchmarks still use executable targets, and the test runner does not implement
a benchmark statistics harness.
