# Getting Started

## Build the compiler

The setup script is idempotent and installs the system packages,
LLVM/clang, uv, the Python tooling, and the pre-commit hook. It supports Linux
and macOS; Windows uses `setup.ps1` and expects MSVC to be installed.

```sh
# Linux or macOS
./setup.sh

# Windows (PowerShell, with the Visual Studio C++ workload installed)
.\setup.ps1
```

Then configure and build from the repository root:

```sh
cmake --preset dev
cmake --build --preset dev
./build/dev/bin/pllvm --version
```

The dev preset uses Ninja, builds with warnings as errors, and writes binaries
to `build/dev/bin`. The `release`, `asan`, and `ubsan` presets use the same
source tree with different build settings.

## A first program

A package has a manifest and source files:

```
hello/
  pllvm.toml
  src/
    main.pll
```

`pllvm.toml`:

```toml
[package]
name = "hello"
version = "0.1.0"

[[bin]]
name = "hello"
path = "src/main.pll"
```

`src/main.pll`:

```llvm
import pllvm.libc.posix::{write}

@msg = private unnamed_addr constant [6 x i8] c"hello\0A"

define i32 @main() {
entry:
  %n = call i64 @write(i32 1, ptr @msg, i64 6)
  ret i32 0
}
```

The program imports the bundled `pllvm.libc.posix` declarations, writes six
bytes to standard output, and returns zero. There is no hidden startup or
runtime: clang supplies the C startup files and libc.

## Build and run

The package tool creates, builds, and runs packages:

```sh
pllvm new hello --bin
cd hello
pllvm build
pllvm run
```

The package tool is a uv-managed Python program that reads and edits
`pllvm.toml` with tomlkit. `pllvm build` compiles modules to objects and links
binaries through the clang driver. `pllvm run` builds the default binary and
executes it with the remaining arguments.

To compile one module directly, pass its full module path and output file:

```sh
pllvm compile src/main.pll --module-path hello -o main.o
clang main.o -o hello
```

`pllvm compile` emits an object file, assembly, or bitcode; linking is a clang
step. Imports need search paths or package mappings; the package tool supplies
them automatically.

## Next steps

- [Language reference](../language/README.md) for the full surface syntax.
- [Packages](packages.md) for dependencies, lockfiles, and profiles.
- [C interoperability](../language/ffi.md) for libc and C APIs.
