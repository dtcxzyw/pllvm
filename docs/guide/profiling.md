# Profile-Guided Optimization

pllvm uses LLVM's profile formats, runtime, instrumentation, and profile-use
passes. The frontend preserves profile metadata, keeps symbols stable, emits
line tables for sample profiles, and passes flags to the clang driver. Coverage
is out of scope.

## Modes

**IR instrumentation PGO** is the recommended mode. Compile with
`-fprofile-generate`, run the workload, merge `.profraw` files with
`llvm-profdata`, and rebuild with `-fprofile-use=...`. LLVM's instrumentation
and profile-use passes insert and consume the counters; pllvm does not insert
its own.

**Sample PGO** uses `-fprofile-sample-use=...` with a profile produced by
`llvm-profgen`. It requires at least line-table debug info.

**Context-sensitive IRPGO** uses `-fcs-profile-generate` and the corresponding
use pass. The flags are passed through to clang and LLVM.

## Workflow

```sh
pllvm build --profile pgo-generate
# build.json records the resolved pgo-output directory
# run the built binary on a representative workload
pllvm pgo merge pgo/*.profraw -o pgo/default.profdata
pllvm build --profile pgo-use
```

`pllvm pgo merge` wraps `llvm-profdata merge`; `pllvm pgo show` wraps
`llvm-profdata show`. You can call `llvm-profdata` directly if you prefer.

The equivalent compiler flags are:

```sh
pllvm compile src/main.pll --module-path myapp --pgo-generate -o main.o
pllvm compile src/main.pll --module-path myapp --pgo-use=pgo/default.profdata -o main.o
pllvm compile src/main.pll --module-path myapp --pgo-sample-use=sample.prof -o main.o
```

Use `--pgo-kind=ir|sample` to select the profile kind and `--pgo-cs` for
context-sensitive instrumentation. IR outputs carry frontend-applied profile
metadata; object, assembly, and executable outputs leave PGO to clang.

## Manifest profiles

```toml
[profile.pgo-generate]
inherits = "release"
pgo = "generate"
pgo-kind = "ir"
pgo-output = "pgo"

[profile.pgo-use]
inherits = "release"
pgo = "use"
pgo-kind = "ir"
pgo-profile = "pgo/default.profdata"
```

PGO mode, profile path or hash, target, and semantic flags are part of the
build cache key.

## What the frontend preserves

- `!prof` metadata written by the programmer: branch weights, function entry
  counts, value profiles, and indirect-call targets.
- Stable function names and template mangling, because profiles are keyed by
  symbols and source locations.
- Debug line information for sample PGO.
- `!prof` and `llvm.instrprof.*` through the builder API for advanced users.

## Limitations

- Training and use builds must share target, configuration, ABI, template
  definitions, and symbol mangling.
- C libraries compiled separately need their own PGO build; pllvm instruments
  only the modules it compiles.
- Source changes invalidate profile data; retrain or remap.
- Coverage instrumentation and reporting are not supported.
