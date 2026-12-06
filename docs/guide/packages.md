# Packages and Builds

A package is a directory with a `pllvm.toml` manifest and one or more `.pll`
sources. Dependencies come from git repositories or local paths. There is no
central registry and no semantic-version solver. The package tool is written in
Python and uses uv-managed dependencies, but compiled programs do not depend on
Python.

The package model follows [Cargo][cargo], Rust's package manager and build tool.
Manifests, lockfiles, features, profiles, workspaces, and target selection use
the same ideas. pllvm implements its own format and tool, but the vocabulary
should feel familiar to Cargo users.

## Layout

```text
myapp/
  pllvm.toml
  pllvm.lock
  src/
    main.pll
    lib.pll            # optional library target
    bin/tool.pll       # additional binaries
  tests/
  benches/
  examples/
  build/               # build output
```

`pllvm.lock` pins git dependencies. `pllvm.toml` declares the package, its
targets, dependencies, features, profiles, and build hooks.

A minimal manifest needs only `[package]`:

```toml
[package]
name = "myapp"
version = "0.1.0"
```

`src/main.pll` is discovered automatically as a binary named after the package,
so a `[[bin]]` table is optional. Declare it when the target needs a different
name or path, or when it needs `required-features`:

```toml
[[bin]]
name = "tool"
path = "src/tool.pll"
required-features = ["tool"]
```

## Version control

`pllvm new` initializes a Git repository by default. If the destination is
already inside a Git worktree, it does not create a nested repository. A new
repository gets a `.gitignore` containing `/build/`.

Use `--vcs none` to skip repository setup:

```sh
pllvm new myapp --bin --vcs none
```

## Targets

Every target is a module. A library becomes an object plus an interface;
binaries, tests, benchmarks, and examples become executables. Test targets use
the generated harness by default and mark test functions with `#[test]`; set
`harness = false` for an executable test with its own `main`. See
[Testing](testing.md).

Targets can be declared explicitly or discovered from the standard layout:

| Kind | Explicit | Discovered |
|---|---|---|
| Library | `[lib]` | `src/lib.pll` |
| Binary | `[[bin]]` | `src/main.pll`, `src/bin/*.pll` |
| Test | `[[test]]` | `tests/*.pll`, `tests/*/main.pll` |
| Benchmark | `[[bench]]` | `benches/*.pll`, `benches/*/main.pll` |
| Example | `[[example]]` | `examples/*.pll`, `examples/*/main.pll` |

A package has at most one library. Target names are unique and do not have to
match the file name. An explicit target replaces a discovered target with the
same source path.

Other `.pll` files under `tests/`, `benches/`, and `examples/` are support
modules for that target group. A top-level `tests/*.pll` file is itself a test,
so shared helpers belong in a subdirectory such as `tests/support/helper.pll`.
The same rule applies to benchmarks and examples.

`required-features` hides a target unless all listed features are active:

```toml
[[test]]
name = "integration"
path = "tests/integration.pll"
required-features = ["integration"]
harness = true
```

`harness` defaults to true for test targets. It may be set to false for an
executable test that provides its own `main`; pllvm also infers false when the
source defines `@main` and has no `#[test]`.

### Library artifacts

A library produces the object and interface that package binaries link. Set
`crate-type` on `[lib]` to also emit linkable artifacts:

```toml
[lib]
name = "mylib"
crate-type = ["lib", "staticlib", "dylib"]
```

| `crate-type` | Output |
|---|---|
| `lib` | Object and interface for the package's binaries (default). |
| `staticlib` | `lib<name>.a` on Unix; `<name>.lib` on Windows. |
| `dylib` | `lib<name>.so` on Linux, `lib<name>.dylib` on macOS, and `<name>.dll` plus `<name>.dll.lib` on Windows. |

A static library bundles the package's objects together with the dependency
objects the build already links. A shared library links them itself, and its
consumers need the DLL import library on Windows. Windows shared libraries
export only symbols marked `dllexport`; combine it with `#[c_export]` to
generate the matching C header (see [C interoperability](../language/ffi.md)).
On macOS, a shared library uses `@rpath/lib<name>.dylib` as its default
install name. Consumers add the runtime search path with `[build].rpath` or
`--rpath`:

```toml
[build]
rpath = ["@loader_path/../lib"]
```
The artifacts are recorded in `build.json` under `artifacts`.

### Windows subsystem

A binary target can select the PE subsystem:

```toml
[[bin]]
name = "tool"
path = "src/main.pll"
subsystem = "windows"
```

`console` is the default. `windows` produces a GUI-subsystem executable without
a console window. When `subsystem` is omitted, a binary that defines `wWinMain` or
`WinMain` selects `windows` automatically, and the compiler derives the C runtime
entry point from the defined symbol. An explicit `/ENTRY` link argument overrides
that choice. The setting is ignored for non-Windows targets.

Output lives under `build/<profile>` for a standalone package and
`build/<profile>/<package>` in a workspace. Binaries and library artifacts are
at the root; tests, benchmarks, and examples use their own subdirectories. A
cross-target build inserts the target triple below the profile directory. On
macOS, a debug build also writes `<output>.dSYM` next to the executable; the
artifact cache preserves the bundle on a cache hit. Set `[build] target-dir` in
`.pllvm/config.toml` or pass `--target-dir` to move the whole tree elsewhere;
see [Configuration](config.md).

## Dependencies

A dependency comes from git or a local path. There is no registry, so a bare
version requirement such as `foo = "1.0"` is rejected unless a `[patch]` entry
provides a git or path source.

```toml
[dependencies]
foo = { git = "https://github.com/example/foo", tag = "v1" }
bar = { git = "https://github.com/example/bar", rev = "3f2a1c9" }
local = { path = "../local" }
mono = { git = "https://github.com/example/mono", path = "packages/libx", rev = "abc123" }
```

`rev`, `tag`, and `branch` are mutually exclusive. `rev` is the reproducible
choice; tags and branches are resolved to a commit and recorded in the lockfile.
Git submodules are not followed automatically; declare them as dependencies.
The same package name can appear only once in the resolved graph. Use `[patch]`
to override a transitive dependency with a local path.

`[dev-dependencies]` are used by test, benchmark, and example targets. They are
not linked into normal library or binary builds, but they participate in
feature resolution and lockfile generation whenever those targets are built.
The same name may appear in `[dependencies]` and `[dev-dependencies]` when both
declarations use the same source.

```toml
[dev-dependencies.test-helper]
git = "https://github.com/example/test-helper"
tag = "v1"
optional = true
```

A dependency can be optional. Optional dependencies create an implicit feature
unless a `dep:<name>` entry suppresses it.

Target-specific tables select dependencies for one target. The key is an exact
target triple or a `cfg(...)` expression:

```toml
[target.'cfg(unix)'.dependencies]
posix = { path = "vendor/posix" }

[target.'cfg(target_arch = "aarch64")'.dev-dependencies]
arm-helper = { path = "vendor/arm-helper" }

[target.x86_64-pc-windows-msvc.build-dependencies]
win-tool = { path = "vendor/win-tool" }
```

The evaluator supports `target_arch`, `target_os`, `target_family`,
`target_env`, `target_vendor`, `target_pointer_width`, `unix`, `windows`, and
the `all`, `any`, and `not` combinators. Values for `target_arch` and
`target_os` use Rust's names. Without `--target`, conditions are evaluated for
the host triple. Target-specific dependencies are linked only when their
condition matches, and malformed expressions are rejected.

Build dependencies are host packages that run before a build script. They are
built for the host even when the package is cross-compiled, and they are
available through `PLLVM_BUILD_DEP_<NAME>_DIR`,
`PLLVM_BUILD_DEP_<NAME>_BUILD`, and `ctx.build_dependencies`. Build
dependencies cannot be optional.

`pllvm.lock` includes every dependency table for the workspace, including dev
dependencies and dependencies for targets that are not being built. Sources
remain pinned by path or git commit; there is no registry.

`pllvm fetch` downloads locked commits, `pllvm update` re-resolves tags and
branches, and `--offline` restricts work to cached or vendored sources.
`pllvm vendor` copies locked sources into `vendor/`; `pllvm vendor --check`
verifies that the vendor directory matches the lockfile.

## Features

`[features]` defines compile-time switches:

```toml
[features]
default = ["std"]
std = []
integration = ["dep:test-helper"]
fast = []
```

A feature value may name another feature, enable an optional dependency with
`dep:<name>`, enable a dependency feature with `<dependency>/<feature>`, or do
that only when the dependency is already active with `<dependency>?/<feature>`.
Optional dependencies create an implicit feature unless a `dep:<name>` entry
suppresses it.

`default` is active unless `--no-default-features` is passed. `--features a,b`
adds features, and `--all-features` enables everything. Features are unified
across the dependency graph, so two parents requesting different features
produce one build with both.

Active features become `--cfg feature=<name>`. Source tests them directly:

```llvm
#[cfg(feature = "fast")]
define i32 @value() {
entry:
  ret i32 1
}
```

The same test is available to config functions through
`@pllvm.feature("fast")`.

## Profiles

The built-in profiles are `dev`, `release`, and `bench`:

| Profile | `opt-level` | `debug` | `debug-assertions` |
|---|---|---|---|
| `dev` | 0 | true | true |
| `release` | 2 | false | false |
| `bench` | 3 | false | false |

`pllvm build`, `run`, `test`, and `check` default to `dev`; `pllvm bench`
defaults to `bench`. `--release` is shorthand for `--profile release`.

`lto`, `strip`, and `codegen-units` are unset in all three built-ins, so the
compiler receives no flag for them unless a profile sets one. Custom profiles
inherit from a base:

```toml
[profile.fast]
inherits = "release"
opt-level = 3
lto = "full"
```

Profile fields are `opt-level`, `debug`, `lto`, `strip`, `codegen-units`, and
`debug-assertions`. `[profile.<name>.cfg]` adds compile-time flags. The build
always passes `--cfg profile=<name>` and adds `--cfg debug_assertions` when
assertions are enabled. Debug information and assertions are independent.

PGO is not a built-in profile. It is configured with four fields inside a
profile that you define:

| Field | Meaning |
|---|---|
| `pgo` | `generate`, `use`, or `sample`. Unset disables PGO. |
| `pgo-kind` | `ir` (default), `cs` for context-sensitive IR, or `sample`. |
| `pgo-profile` | Profile file for `use` or `sample`, relative to the package root. Required when consuming a profile. |
| `pgo-output` | Directory for generated `.profraw` files, relative to the package root. `pllvm run` points `LLVM_PROFILE_FILE` here. |

For example:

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

See [Profiling](profiling.md) for the complete workflow. Debug fields include
`split-debuginfo` and `debug-info-format`.

`pllvm build --profile fast` selects a profile. The profile is part of the build
cache key.

## Workspaces

A manifest can define a workspace:

```toml
[workspace]
members = ["crates/*", "tools/cli"]
exclude = ["crates/experimental"]
default-members = ["crates/app"]
```

Members share one lockfile, one `vendor/` directory, and one output directory.
Artifacts live under `build/<profile>/<package>`. At the workspace root, package
commands operate on `default-members`, or on every member when no default is
listed. `--workspace` selects every member and `-p <name>` selects named
packages. `pllvm new` adds a package to `members` when run inside a workspace.
Set [configuration](config.md) `[build] target-dir` to share or relocate the
output directory.

A workspace can define shared package metadata and dependency templates:

```toml
[workspace.package]
version = "1.2.0"
authors = ["Example"]
license = "MIT"
repository = "https://github.com/example/project"
dialect = 3

[workspace.dependencies]
serde = { git = "https://github.com/example/serde", tag = "v1" }
local = { path = "crates/local" }
```

A member inherits a package field with a dotted key or the table form:

```toml
[package]
name = "app"
version.workspace = true
license = { workspace = true }

[dependencies]
serde = { workspace = true, features = ["derive"] }
local = { workspace = true, optional = true, default-features = false }
```

Member options `features`, `optional`, and `default-features` are merged with
the workspace template. Features are additive. A member cannot override the
source keys `path`, `git`, `rev`, `tag`, or `branch`, and workspace dependency
paths are resolved relative to the workspace root. Inheritance works in
`[dependencies]`, `[dev-dependencies]`, `[build-dependencies]`, and their
target-specific tables.

Workspace-level `[profile.*]` tables apply to members.
`[profile.<profile>.package.<name>]` overrides settings for one package.
`pllvm metadata` prints the workspace description as JSON.

## Build settings

The `[build]` table in the manifest controls the package's compile and link
inputs. It is distinct from the user-level `[build]` table in
[configuration](config.md), which selects the target directory, default target,
job count, and extra compiler flags.

```toml
[build]
libs = ["m", "pthread"]
link-search = ["native/lib"]
link-args = ["-rdynamic"]
deployment-target = "13.0"
rpath = ["@loader_path/../lib"]
sources = ["runtime/helper.c"]
resources = ["res/app.rc"]
```

`deployment-target` sets the minimum macOS version and is rejected for
non-macOS targets. On macOS, `rpath` entries become `LC_RPATH` load commands;
on ELF targets they become runtime search paths. Both fields are also accepted
as `--deployment-target` and `--rpath` on `pllvm compile`.

`libs` and `link-search` become linker flags. `link-args` passes extra arguments
to the linker driver. Local C sources listed in `sources` are compiled with clang
for the build target and linked into the package targets; they use the `[c]`
include directories, defines, and standard. `resources` names Windows resource
scripts. They are compiled with `llvm-rc` (or the `rc` found on `PATH`, or the
compiler named by `PLLVM_RC`) and the resulting resource objects are embedded in
Windows executables and shared libraries. Resource scripts are only supported for
Windows targets.

Modules under `src/**/*.pll` that are not a declared target are precompiled as
support objects and linked into the package binaries. They are imported by
their path below `src/`: `src/kernel/store.pll` is `kernel.store`, or `store`
when the stem is unique.

### C and codegen settings

`[c]` configures `importC`:

```toml
[c]
include-dirs = ["include"]
system-include-dirs = ["/usr/include"]
defines = ["_GNU_SOURCE", "FEATURE=1"]
standard = "c11"
```

`[codegen]` sets module defaults for target CPU, features, tuning, and the
opt-in defaults:

```toml
[codegen]
target-cpu = "x86-64-v3"
target-features = ["+avx2", "-avx512f"]
tune-cpu = "generic"
default-nounwind = true
default-noundef = true
default-fast-math = ["nnan", "ninf", "contract"]
```

`[codegen.modules.<name>]` overrides `opt-level` and `lto` for one module. The
name can be a module path, a package-relative source path, or a file stem. See
[Attributes](../language/attributes.md) for the semantics of these settings.

### Exported data

`[export]` names package-local data that should travel with an exported tree:

```toml
[export]
files = ["LICENSE"]
directories = ["assets"]
```

Files and directories keep their package-relative paths. C inputs, include
directories, PGO profiles, and link-search directories are discovered from
their existing manifest entries.

## Build pipeline

```mermaid
flowchart TD
  Manifest["pllvm.toml"] --> Resolve["resolve dependencies and features"]
  Resolve --> Deps["build dependencies"]
  Deps --> Compile["compile package modules"]
  Compile --> Link["link binaries, tests, and examples"]
```

## Build scripts

A custom `build.py` can generate sources or change linker flags:

```python
def build(ctx):
    ctx.rerun_if_changed("tools/tables.txt")
    ctx.run(["python3", "tools/gen_tables.py", "--out", ctx.out_dir])
    ctx.cfgs.append("generated-tables")
    ctx.default_build()
```

`ctx.default_build()` runs the normal compile and link at that point.
`ctx.compile()` compiles an extra module for code reached through declarations
rather than imports. The context also exposes `package`, `profile`, `target`,
`out_dir`, `env`, `link`, `link_search`, `extra_objects`, `extra_libs`, and
`build_dependencies`.

The script runs in the package root with user privileges and is not sandboxed.
Building an untrusted dependency runs its Python. Scripts are cached when their
tracked inputs are unchanged; a script without `rerun_if_changed` paths reruns
when any package file changes.

## Exporting a package

`pllvm export` writes fully preprocessed LLVM IR and a Makefile. The result
needs only clang, `ar`, and make:

```sh
pllvm export --release -o dist
```

The tree contains `ir/<module>.ll`, generated C headers, copied native inputs,
PGO profiles, exported data, a `Makefile`, and a `README.md`. The IR already has
the target triple, data layout, CPU, features, and tuning attributes. Use
`make`, `make bin`, `make test`, or the other Makefile targets to build it.
Cross-linking still needs the target toolchain and sysroot. The Makefile builds
every library target as a static archive; shared library artifacts are produced
by `pllvm build` only. Custom build scripts are rejected because they can
generate arbitrary code.

## Command reference

The package commands are described in [Toolchain](toolchain.md). For a complete
option list, run `pllvm <command> --help`.

[cargo]: https://doc.rust-lang.org/cargo/
