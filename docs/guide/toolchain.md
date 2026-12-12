# Toolchain

There are two layers. `pllvm compile` compiles one module. The package tool
resolves dependencies, builds modules, and links programs through clang. The
compiler does not need a manifest and downloads nothing.

## Package commands

The package tool is the normal entry point for applications:

```sh
pllvm new hello --bin          # create a package
pllvm init .                   # initialize a package in an existing directory
pllvm build                    # build the default targets
pllvm run                      # build and run the default binary
pllvm ubi                      # build to IR and run in the UB-aware interpreter
pllvm test                     # build and run test targets
pllvm bench                    # build and run benchmark targets
pllvm check                    # type-check without generating code
pllvm fix                      # apply compiler fix-its
pllvm clean                    # remove build output
```

`pllvm ubi` compiles the selected binary target and all of its package
modules to LLVM IR, links the modules, and executes the result with the
UB-aware interpreter instead of a native process. The interpreter is available
with LLVM 24 and newer. `--bin NAME` selects the target; the target name
becomes `argv[0]`, and arguments after `--` become `argv[1..]`:

```sh
pllvm ubi --bin coremark -- 0x0 0x0 0x66 1000 7 1 2000
```

The build also provides `llubi-ext`, a standalone driver for the same
interpreter. It takes one LLVM IR module, accepts the command-line options of
LLVM's `llubi`, and links pllvm's libc shims:

```sh
llubi-ext --entry-function main program.ll arg1 arg2
```

`llubi-ext` is available with LLVM 24 and newer and does not depend on the
pllvm compiler frontend or module syntax.

`pllvm test` uses the generated test harness for `#[test]` functions. The first
positional argument filters test names; `--lib` selects library unit tests,
`--tests` selects integration tests, and `--test NAME` selects one integration
target. The runner supports `--exact`, `--skip`, `--list`, `--ignored`,
`--include-ignored`, `--test-threads`, `--nocapture`, `--show-output`,
`--fail-fast`, `--shuffle`, `--seed`, and `--format=pretty|json`. Arguments
after `--` are passed to every test binary. See [Testing](testing.md).

Test targets that define their own `main` keep working as executables; set
`harness = false` to make that explicit. `pllvm fix` uses the compiler's
machine-readable fix-its and only writes files after a clean-tree or explicit
`--allow-dirty`/`--allow-staged`/`--allow-no-vcs` check.

`pllvm new` initializes a Git repository by default unless the package is
already inside one. Pass `--vcs none` to skip that. `pllvm init [path]` adds a
package to an existing directory without overwriting sources or an existing
manifest. It infers a library or binary from `src/lib.pll` or `src/main.pll`
unless `--lib` or `--bin` is given.

Dependencies are managed with `pllvm add`, `pllvm remove`, `pllvm fetch`,
`pllvm update`, and `pllvm vendor`. `pllvm add` writes a git dependency pinned
to a tag into `[dependencies]` by default. `--dev` selects
`[dev-dependencies]`, `--build` selects `[build-dependencies]`, and
`--target <triple-or-cfg>` selects a target-specific table:

```sh
pllvm add serde --git https://github.com/example/serde --tag v1
pllvm add test-helper --git https://github.com/example/helper --tag v1 --dev
pllvm add win-tool --git https://github.com/example/tool --tag v1 \
  --build --target x86_64-pc-windows-msvc
```

`--optional` marks a normal or dev dependency as optional; build dependencies
cannot be optional. `pllvm remove` takes the same `--dev`, `--build`, and
`--target` selectors. If a name exists in more than one table and the selectors
do not identify a single entry, the command reports the ambiguity instead of
guessing.

`pllvm tree` prints the resolved graph with dependency kinds (`normal`, `dev`,
`build`) and target conditions, and `pllvm metadata` prints a machine-readable
package description with the same dependency information.

Build and test commands report one target at a time. On a terminal they use a
single updating status line; in CI they print one `[done/total]` line per
target. Pass `-v` to `build`, `check`, `run`, `test`, or `bench` to print the
full compiler commands instead.

Target selection uses `--bin`, `--bins`, `--lib`, `--test`, `--bench`,
`--example`, `--tests`, `--benches`, `--examples`, and `--all-targets`.
Feature selection uses `--features LIST`, `--all-features`, or
`--no-default-features`. `-p NAME` and `--workspace` select packages in a
workspace. `-j N` limits concurrent compiler invocations.

Package commands also accept `--manifest-path`, `--target-dir`, `--config
KEY=VALUE`, `--locked`, `--frozen`, `--offline`, `--quiet`, `--color`, and
`--keep-going`. `--locked` rejects a missing or stale `pllvm.lock`; `--frozen`
adds `--offline`. `build`, `check`, `run`, `test`, and `bench` accept
`--message-format json` for one JSON object per build event. See
[Configuration](config.md) for discovery, precedence, aliases, and the JSON
event schema.

## Compiling one module

```sh
pllvm compile src/main.pll --module-path myapp -o main.o
clang main.o -o myapp
```

`pllvm compile` emits an object file, assembly, or bitcode. It does not link;
clang supplies the linker, startup files, libc, and platform libraries. The
`--module-path` value is the module's full path and is used for interfaces and
template mangling.

Imports need search paths or package mappings:

```sh
pllvm compile src/main.pll --module-path myapp -I src -o main.o
```

The package tool normally supplies these mappings. Use `--check` to parse and
type-check without writing an output.

Common options:

| Option | Meaning |
|---|---|
| `-o <file>` | Output file. |
| `--module-path <path>` | Full module path. |
| `-I <dir>` | Module search directory. |
| `--package <name>=<dir>` | Map a dependency package to its root. |
| `--cfg <name>[=<value>]` | Set a compile-time configuration value. |
| `--target <triple>` | Select the target triple. |
| `--shared` | Link a shared library. |
| `--static-lib` | Write a static library archive. |
| `--subsystem <name>` | Windows subsystem: `console` or `windows`. |
| `-g`, `-gline-tables-only` | Emit debug information. |
| `--deployment-target <version>` | Set the minimum macOS deployment target. |
| `--rpath <path>` | Add an rpath to the linked binary. Repeatable. |
| `--emit-header <file>` | Write generated C headers. |
| `--pgo-generate`, `--pgo-use=<file>` | Profile-guided optimization. |
| `--color <mode>` | Colored diagnostics: `auto` (default), `always`, or `never`. |
| `-Wextra` | Show extra warnings, such as skipped C macros. `-Wno-extra` turns them off again. |

`pllvm compile --help` lists the complete set, including C import paths, PGO
modes, LTO, stripping, optimization remarks, and output controls.

Other compiler commands are `pllvm demangle <symbol>` for template-mangled
names, `pllvm iface dump <module>` for module interfaces, and `pllvm pgo merge`
or `pllvm pgo show` for profiles.

## Targets and linking

`--target <triple>` selects the target. The triple, data layout, calling
conventions, and available features are passed to the compiler and clang.
Sources cannot set the target triple or data layout. Cross-compilation uses the
target's normal clang toolchain and sysroot; there is no separate platform
matrix.

`[build] target` in `.pllvm/config.toml` supplies the default triple, and
`--target` overrides it. A `[target.<triple>]` table can add `compile-flags`,
select a `linker` (passed to clang as `--ld-path`), choose the `ar` used for
`staticlib` archives, and set a `runner` for `run`, `test`, and `bench`. The
runner command is split with shell quoting and the built binary is appended.
See [Configuration](config.md).

The compiler emits object code, assembly, or bitcode. The clang driver performs
final code generation and linking and supplies the C ABI. Link flags belong in
the manifest or profile, not in a language declaration.

`--shared` links a shared library instead of an executable. On macOS the
default install name is `@rpath/<output>`, so consumers link it with an rpath
such as `--rpath @loader_path`. Pass a `-Wl,-install_name,...` linker argument
to override it. On Windows the linker also writes an import library next to the
output, named after the DLL (`foo.dll` produces `foo.dll.lib`). Symbols must be
marked `dllexport` to appear in the export table. `--static-lib` writes an
archive of the emitted objects and any `--link-object` inputs; the archive
format follows the target (COFF on Windows, Mach-O on macOS, and GNU elsewhere).

`--deployment-target` and `--rpath` are macOS/linker settings. The deployment
target is encoded in the target triple and applies to code generation, linking,
and C header import; it is rejected for non-macOS targets. `--rpath` adds a
runtime search path (`LC_RPATH` on macOS) and is rejected for Windows targets.
The package manifest exposes the same settings in `[build]`:

```toml
[build]
deployment-target = "13.0"
rpath = ["@loader_path/../lib"]
```

`--subsystem` selects the Windows PE subsystem for executables. `windows`
produces a GUI-subsystem binary without a console window; `console` keeps the
console. When the subsystem is not given, a program that defines `wWinMain` or
`WinMain` selects `windows` automatically. The driver derives the C runtime entry
point from the defined symbol: `wWinMainCRTStartup`, `WinMainCRTStartup`, or
`mainCRTStartup`. An explicit `/ENTRY` link argument overrides the derived entry.
The option is rejected for non-Windows targets, shared libraries, and archives.

The package `[codegen]` table sets the default CPU, features, and tuning. A
non-external function can override them with `#[target(...)]`; see
[Attributes](../language/attributes.md).

## Configuration

`--cfg name` sets a boolean flag. `--cfg name=value` sets a string value and
also sets the boolean flag. `#[cfg(...)]`, `meta if`, and `static_assert` use
these flags together with target and LLVM version predicates. Configuration is
evaluated before macro expansion and type checking, so it cannot depend on
runtime values or module contents.

## Related pages

- [Packages](packages.md) for manifests, dependencies, and profiles.
- [Debugging](debugging.md) for debug-info flags.
- [Profiling](profiling.md) for PGO workflows.
- [C interoperability](../language/ffi.md) for C include paths and exports.
