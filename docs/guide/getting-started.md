# Getting Started

## Build the compiler

The setup script installs the pinned LLVM/clang, uv, the Python tooling, and the
pre-commit hook. It is idempotent, so it is safe to run again after a toolchain
update.

```sh
# Linux or macOS
./setup.sh

# Windows (PowerShell, with the Visual Studio C++ workload installed)
.\setup.ps1
```

Then configure and build:

```sh
cmake --preset dev
cmake --build --preset dev
export PATH="$PWD/build/dev/bin:$PATH"
pllvm --version
```

The `dev` preset uses Ninja and writes binaries to `build/dev/bin`. The
`release`, `asan`, and `ubsan` presets build the same source with different
settings.

## Install to a prefix

`install.sh` builds the selected preset and installs the compiler, `portc`, the
Python package tool, and the bundled library sources:

```sh
./install.sh /usr/local
```

The default preset is `release`. Set `PLLVM_INSTALL_PRESET=dev` to install a
development build, or `PLLVM_INSTALL_SKIP_BUILD=1` to install an existing
`build/<preset>` tree.

## Your first program

Create a package and run it:

```sh
pllvm new hello --bin
cd hello
pllvm run
```

The last command builds the package and prints `hello, world`.

`pllvm new` writes a manifest and one source file:

```toml
# pllvm.toml
[package]
name = "hello"
version = "0.1.0"

[[bin]]
name = "hello"
path = "src/main.pll"
```

```llvm
# src/main.pll
import pllvm.libc.posix::{write}

@msg = private unnamed_addr constant [6 x i8] c"hello\0A"

define i32 @main() {
entry:
  %n = call i64 @write(i32 1, ptr @msg, i64 6)
  ret i32 0
}
```

The `[[bin]]` table is optional for this layout: `src/main.pll` is discovered
automatically and the binary takes the package name.

The import brings the `write` declaration from the bundled libc package into
scope. The body is ordinary LLVM IR. There is no pllvm runtime and no hidden
startup code: clang supplies the C startup files and links against libc.

## Compile one module

The package tool is the normal entry point, but the compiler can also compile a
single module. This is useful for inspecting IR or integrating with another
build system.

```sh
pllvm compile src/main.pll --module-path hello -o main.o
clang main.o -o hello
```

`pllvm compile` emits an object file, assembly, or bitcode. Linking is left to
clang. Imports need search paths or package mappings; `pllvm build` supplies
them automatically.

## Next steps

- [Packages](packages.md) explains manifests, dependencies, features, and
  profiles.
- [Language reference](../language/index.md) covers the syntax and the
  compile-time layer.
- [C interoperability](../language/ffi.md) shows how to call C libraries and
  export a C API.
