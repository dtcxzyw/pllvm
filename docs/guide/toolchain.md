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
```

`pllvm compile` emits an object file, assembly, or bitcode for one module.
Linking is delegated to clang.

| Option | Meaning |
|---|---|
| `-o <file>` | Output file. |
| `--module-path <path>` | Full module path for interface identity and template mangling. |
| `-I <dir>` | Module search directory. |
| `--package <name>=<dir>` | Map a dependency package to its interface or source root. |
| `--cfg <name>` / `--cfg <name>=<value>` | Set a compile-time configuration flag. |
| `-isystem <dir>` | System include directory for `importC`. |
| `-D <name[=value]>` / `--c-define <name[=value]>` | Preprocessor define for `importC`. |
| `--c-include <dir>` | Additional C header search directory for `importC`. |
| `-std <standard>` | C standard used by `importC`. |
| `-l <library>` | Link against a library. |
| `--default-nounwind` / `--default-noundef` | Enable the opt-in attribute defaults. |
| `--default-fast-math=<flags>` | Set the compiler-wide fast-math default. |
| `-g`, `-gline-tables-only`, `-gdwarf-4`, `-gdwarf-5` | Debug info options. |
| `--target <triple>` | Target triple passed to clang. |
| `--target-cpu <cpu>` | Module default CPU. |
| `--target-features <list>` | Module default LLVM feature deltas. |
| `--tune-cpu <cpu>` | Module default tuning CPU. |
| `--pgo-generate`, `--pgo-use <file>`, `--pgo-sample <file>` | PGO modes. |
| `--pgo-context-sensitive` | Use context-sensitive instrumentation. |
| `--codegen-units <n>` | Split executable modules into codegen partitions. |
| `--lto <full\|thin>` | Emit bitcode and link with LTO. |
| `--strip <debug\|all>` | Strip debug or all symbols. |
| `--emit-header <file>` / `--emit-header-dir <dir>` | Write generated C headers. |
| `--cache-dir <dir>` | Cache interfaces and objects. |
| `--pgo-kind` (`ir`, `cs`, or `sample`), `--pgo-cs` | PGO kind and context sensitivity. |
| `--pgo-sample-use <file>` | Sample profile; alias for `--pgo-sample`. |

Every `.pll` file is a separate compilation unit and module. A linking build
may compile imported modules into separate objects in the same driver
invocation and link them; imports never merge dependency bodies into the
importing module. Non-linking outputs use interfaces only.

## Package commands

The package tool is the normal entry point for applications:

```
pllvm new <name> [--lib|--bin]
pllvm add <name> --git <url> [--rev|--tag|--branch] [--path <subdir>]
pllvm remove <name>
pllvm fetch [--offline]
pllvm update [name]
pllvm build [--profile <name>] [--target <triple>] [-j N]
pllvm run [--profile <name>] [-- args]
pllvm tree
pllvm clean
pllvm vendor
pllvm iface dump <module>
pllvm pgo merge <profraw...>
pllvm pgo show <profile>
```

`pllvm build` compiles the package's modules, builds dependencies in topological
order, and links binaries through clang. `pllvm run` builds and executes the
default binary. `pllvm tree` prints the resolved dependency graph.
`pllvm vendor` copies locked sources for offline builds.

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
