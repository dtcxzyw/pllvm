# Profile-Guided Optimization

pllvm uses LLVM's profile formats, instrumentation, and profile-use passes. The
frontend preserves profile metadata and debug locations, keeps symbols stable,
and forwards the relevant flags to clang. Coverage is not supported.

## Modes

**IR instrumentation PGO** is the recommended mode. Build with
`--pgo-generate`, run the workload, merge `.profraw` files with `llvm-profdata`,
and rebuild with `--pgo-use`. LLVM inserts and consumes the counters; pllvm does
not add its own instrumentation.

For object, assembly, and executable output, pllvm forwards clang's
`-fprofile-generate` and `-fprofile-use` flags to the driver. Those clang flags
are not accepted by `pllvm compile` directly.

**Sample PGO** uses `--pgo-sample` or `--pgo-sample-use` with a profile from
`llvm-profgen`. It needs at least line-table debug info.

**Context-sensitive IR PGO** uses `--pgo-context-sensitive` (also
`--pgo-cs`/`--pgo-kind=cs`) and the corresponding use pass.

## Workflow with a package

```mermaid
flowchart LR
  Generate["build pgo-generate"] --> Run["run workload"]
  Run --> Merge["merge profiles"]
  Merge --> Use["build pgo-use"]
```

```sh
pllvm build --profile pgo-generate
pllvm run --profile pgo-generate
pllvm pgo merge pgo/*.profraw -o pgo/default.profdata
pllvm build --profile pgo-use
```

`pllvm run` sets `LLVM_PROFILE_FILE` so counters land in the profile's
`pgo-output` directory. If you run the binary directly, read that directory from
`build/<profile>/build.json` and set `LLVM_PROFILE_FILE` yourself.

`pllvm pgo merge` wraps `llvm-profdata merge`, and `pllvm pgo show` wraps
`llvm-profdata show`. Calling `llvm-profdata` directly also works.

PGO settings are fields of a profile you define; there is no built-in PGO
profile. A typical configuration looks like this:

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

## Compiling one module

```sh
pllvm compile src/main.pll --module-path myapp --pgo-generate -o main.o
pllvm compile src/main.pll --module-path myapp --pgo-use=pgo/default.profdata -o main.o
pllvm compile src/main.pll --module-path myapp --pgo-sample-use=sample.prof -o main.o
```

Use `--pgo-kind=ir|cs|sample` to select the kind. IR outputs carry
frontend-applied profile metadata; object, assembly, and executable outputs
leave instrumentation to clang.

## What stays stable

The frontend preserves `!prof` metadata you write: branch weights, function
entry counts, value profiles, and indirect-call targets. Function names and
template mangling stay stable because profiles are keyed by symbols and source
locations. Debug line information is preserved for sample profiles. `!prof` and
`llvm.instrprof.*` also pass through the builder API.

## Limitations

- Training and use builds must share the target, ABI, template definitions, and
  symbol mangling.
- C libraries compiled separately need their own PGO build.
- Source changes invalidate profile data; retrain or remap it.
- Coverage instrumentation and reporting are not supported.

## BOLT

BOLT is a post-link optimizer and is not integrated with pllvm. If you use it,
link with `-Wl,--emit-relocs` (for example via `[build] link-args`), keep
symbols, and use the BOLT tools from the same LLVM 24 toolchain.
