# Toolchain

The toolchain has two layers: `pllvm compile`, which compiles one module, and
the package tool, which resolves dependencies, compiles modules, and links
programs. The package tool invokes the compiler; the compiler does not require a
manifest and downloads nothing.

The compiler is a C++ program that links LLVM and clang in-process. MLIR is a
transitive dependency of the pinned clang build for ClangIR; pllvm does not use
MLIR APIs directly. The package tool is a Python 3.11+ program with uv-managed
dependencies that invokes the compiler and clang. Compiled programs do not
depend on Python.

## Compiler commands

```
pllvm compile [options] <file.pll>
pllvm demangle <symbol>
pllvm iface dump <module>
pllvm pgo merge <profraw...> [-o <file>]
pllvm pgo show <profile>
```

`pllvm compile` emits an object file, assembly, or bitcode for one module.
Linking is delegated to clang. `pllvm pgo merge` and `pllvm pgo show` wrap
`llvm-profdata`; see [Profiling](profiling.md). These commands belong to the
compiler, not the package tool.

| Option | Meaning |
|---|---|
| `-o <file>` | Output file. |
| `--module-path <path>` | Full module path for interface identity and template mangling. |
| `-I <dir>` | Module search directory. |
| `--package <name>=<dir>` | Map a dependency package to its interface or source root. |
| `--module-root <name>=<dir>` | Derive hierarchical module paths from files below a source or interface root. |
| `--cfg <name>` / `--cfg <name>=<value>` | Set a compile-time configuration flag. |
| `-isystem <dir>` | System include directory for `importC`. |
| `-D <name[=value]>` / `--c-define <name[=value]>` | Preprocessor define for `importC`. |
| `--c-include <dir>` | Additional C header search directory for `importC`. |
| `-std <standard>` | C standard used by `importC`. |
| `-l <library>` | Link against a library. |
| `-L <dir>` | Add a library search directory. |
| `--default-nounwind` / `--default-noundef` | Enable the opt-in attribute defaults. |
| `--default-fast-math=<flags>` | Set the compiler-wide fast-math default. |
| `-g`, `-gline-tables-only`, `-gmlt`, `-gdwarf-4`, `-gdwarf-5`, `-fdebug-compilation-dir=<dir>` | Debug info options. |
| `--target <triple>`, `--target=<triple>` | Target triple passed to clang. |
| `--target-cpu <cpu>` | Module default CPU. |
| `--target-features <list>` | Module default LLVM feature deltas. |
| `--tune-cpu <cpu>` | Module default tuning CPU. |
| `--pgo-generate`, `--pgo-use <file>`, `--pgo-sample <file>` | PGO modes. |
| `--pgo-context-sensitive` | Use context-sensitive instrumentation. |
| `--codegen-units <n>` | Split executable modules into codegen partitions. |
| `--lto <full\|thin>` | Emit bitcode and link with LTO. |
| `--strip <debug\|all>` | Strip debug or all symbols. |
| `--emit-header <file>` / `--emit-header-dir <dir>` | Write generated C headers. |
| `--check` | Parse and type-check without generating code or writing an output. |
| `--cache-dir <dir>` | Cache interfaces and objects. |
| `--pgo-kind` (`ir`, `cs`, or `sample`), `--pgo-cs` | PGO kind and context sensitivity. |
| `--pgo-sample-use <file>` | Sample profile; alias for `--pgo-sample`. |
| `-Rpass=<regex>`, `-Rpass-missed=<regex>`, `-Rpass-analysis=<regex>`, `-R<remark>` | Clang-compatible optimization remarks. |
| `-fsave-optimization-record[=<format>]`, `-foptimization-record-file=<file>`, `-foptimization-record-passes=<regex>` | Write an optimization record. |
| `-fdiagnostics-show-hotness` | Include profile hotness in remarks. |

Every `.pll` file is a separate compilation unit and module. A linking build
may compile imported modules into separate objects in the same driver
invocation and link them; imports never merge dependency bodies into the
importing module. Non-linking outputs use interfaces only.

## Package commands

The package tool is the normal entry point for applications:

```
pllvm new <name> [--lib|--bin] [--name <package>]
pllvm add <name> --git <url> --tag <tag> [--optional]
pllvm remove <name>
pllvm fetch [--offline]
pllvm update [name] [--offline]
pllvm build [target selection] [feature selection] [--profile <name>|--release]
            [--target <triple>] [-j N] [--offline] [--python <interpreter>]
            [--emit-llvm-text] [-p NAME|--workspace]
pllvm check [FILE] [target selection] [feature selection] [--profile <name>|--release]
            [--target <triple>] [-j N] [--offline] [--python <interpreter>]
            [-p NAME|--workspace]
pllvm export [feature selection] [--profile <name>|--release]
             [--target <triple>] [-j N] [--offline] [--python <interpreter>]
             [-o DIR] [--force] [-p NAME|--workspace]
pllvm run [--bin NAME|--example NAME] [feature selection]
          [--profile <name>|--release] [--target <triple>] [-j N] [--offline]
          [--python <interpreter>] [-p NAME|--workspace] [-- args]
pllvm test [NAME] [-v] [--no-run] [feature selection] [--profile <name>|--release]
           [--target <triple>] [-j N] [--offline] [--python <interpreter>]
           [-p NAME|--workspace] [-- args]
pllvm bench [NAME] [--no-run] [feature selection] [--profile <name>|--release]
            [--target <triple>] [-j N] [--offline] [--python <interpreter>]
            [-p NAME|--workspace] [-- args]
pllvm metadata [--no-deps] [--format-version N] [feature selection] [--offline]
               [-p NAME|--workspace]
pllvm tree
pllvm clean
pllvm vendor [--check] [--offline]
```

`feature selection` is `--features LIST`, `--all-features`, or
`--no-default-features`. Target selection uses `--bin`, `--bins`, `--lib`,
`--test`, `--bench`, `--example`, `--tests`, `--benches`, `--examples`, and
`--all-targets`. `pllvm build` compiles the selected targets, builds
dependencies in topological order, and links executables through clang.
`pllvm check` runs the same selection with the compiler's `--check` mode, which
validates sources without generating code; `pllvm check <file>` checks one
source with the package's flags and imports. `pllvm build --emit-llvm-text`
writes `<target>.ll` for each selected target instead of linking. `pllvm export`
writes the selected graph as LLVM IR and a Makefile. `pllvm run` builds and
executes one binary or example. `pllvm test` and `pllvm bench` build and run
every selected target; the exit status is the target's exit status, and
`pllvm test -v` prints the binary path and command for each target. `pllvm tree` prints the resolved
dependency graph. `pllvm vendor` copies locked sources for offline builds, and
`vendor --check` verifies that the vendor directory matches the lockfile.
`pllvm metadata` prints a Cargo-compatible JSON description of the package or
workspace. `-p <name>` and `--workspace` select packages in a workspace.
`--python` selects the Python interpreter used for build scripts, and
`--offline` restricts resolution to vendored or cached sources.

## Targets and linking

Targets follow clang. `--target <triple>` selects the target; the target
triple, data layout, calling conventions, and available features are passed to
the compiler and clang. Source files cannot set the target triple or data
layout; use `--target`. Cross-compilation uses the target's normal clang
toolchain and sysroot. There is no separate platform matrix.

The compiler emits object files, assembly, or bitcode. The clang driver performs
code generation, assembly, and linking, and supplies libc, startup files,
platform libraries, and the C ABI. Link flags belong in the package manifest or
profile, not in a language declaration.

The package tool maps `[codegen] target-cpu`, `target-features`, and `tune-cpu`
to the compiler defaults. A non-external function can override them with
`#[target(...)]`; see [Attributes](../language/attributes.md).

## Configuration

`--cfg name` sets a boolean flag; `--cfg name=value` sets a string value and
also sets the flag. `#[cfg(...)]` and `meta if` use these flags plus target and
LLVM version predicates. Conditions are evaluated before macro expansion and
type checking.

## Related pages

- [Packages](packages.md) for manifests, lockfiles, and profiles.
- [Debugging](debugging.md) for debug-info options.
- [Profiling](profiling.md) for PGO workflows.
- [C interoperability](../language/ffi.md) for C include paths and exports.
