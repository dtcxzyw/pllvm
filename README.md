# pllvm

[![CI](https://github.com/dtcxzyw/pllvm/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/dtcxzyw/pllvm/actions/workflows/ci.yml)
[![Docs](https://img.shields.io/badge/docs-pllvm-blue)](https://dtcxzyw.github.io/pllvm/)

pllvm is a "general-purpose programming language" whose runtime semantics are
the LLVM IR abstract machine. A source file is an LLVM IR module, extended with
the compile-time features that hand-written IR normally lacks: templates,
hygienic macros, procedural macros, and a module system.

Because the runtime language is IR, the LLVM verifier, optimizer, and code
generators operate on exactly what you write. The compile-time layer runs inside
the compiler and is gone before the program is emitted.

## A first program

```llvm
import pllvm.libc.posix::{write}

@msg = private unnamed_addr constant [6 x i8] c"hello\0A"

define i32 @main() {
entry:
  %n = call i64 @write(i32 1, ptr @msg, i64 6)
  ret i32 0
}
```

The import pulls in libc declarations shipped with the toolchain. There is no
pllvm runtime and no hidden startup code; clang supplies the C startup files and
links against the system libc.

Templates parameterize an IR definition by types or constants, and macros are
compile-time functions that build or return code:

```llvm
template define T @add<T: integer>(T %a, T %b) {
entry:
  %r = add T %a, %b
  ret T %r
}

macro @twice($body: code) -> code {
  quote {
    $body
    $body
  }
}
```

`@add<i32>` instantiates the template for `i32`; `@twice!(...)` expands the
macro at compile time. Generated code carries no template or macro machinery.

## What pllvm adds

- `#[cfg]`, `meta if`, and pure meta functions for compile-time configuration.
- Templates with monomorphization, and hygienic and procedural macros.
- Module imports with selective lists, aliases, globs, and interfaces.
- `importC` for C headers, `#[c_export]` for C APIs, and bundled `pllvm.libc`
  declarations.
- Debug line tables, macOS `.dSYM` bundles for lldb, PGO, optimization remarks,
  and cross-target code generation through clang.
- A package tool that resolves dependencies, builds modules, links binaries,
  and runs tests and benchmarks.
- `portc`, which turns an existing C build into a pllvm package.
- `llubi-ext`, a standalone UB-aware interpreter for a single LLVM IR module.
  It accepts the same command-line options as LLVM's `llubi` and adds the
  bundled libc and POSIX shims.

## Build from source

```sh
# Linux or macOS
./setup.sh

# Windows (PowerShell, with the Visual Studio C++ workload installed)
.\setup.ps1

cmake --preset dev
cmake --build --preset dev
./build/dev/bin/pllvm --version
```

With LLVM 24 or newer, the build also produces `llubi-ext` next to `pllvm`.
It takes one LLVM IR module, mirrors upstream `llubi`'s options, and runs the
program with pllvm's libc and POSIX extensions:

```sh
./build/dev/bin/llubi-ext --entry-function main program.ll arg1 arg2
./build/dev/bin/llubi-ext --help
```

`llubi-ext` is part of the default `all` target and can also be built on its
own with `cmake --build --preset dev --target llubi-ext`. It links only the
UB-aware interpreter library, not the pllvm compiler frontend.

The setup scripts are idempotent and install the pinned LLVM/clang, uv, the
Python tooling environment, GoogleTest, and the pre-commit hook. The `release`,
`asan`, and `ubsan` presets use the same source tree with different build
settings.

The version in `llvm-version.txt` is the development default. Linux installs
that nightly from apt.llvm.org. Homebrew on macOS does not package every LLVM
nightly, so use the release line that Homebrew provides, or point the build at
an explicit LLVM installation:

```sh
# Homebrew shipped LLVM 23 when this manual was written.
LLVM_VERSION=23 LLVM_CHANNEL=release ./setup.sh

# Or use an existing llvm-config installation.
PLLVM_LLVM_PREFIX=/path/to/llvm ./setup.sh

# Or unpack an explicit nightly archive.
LLVM_ARCHIVE_URL=https://example.invalid/llvm-nightly.tar.xz \
LLVM_ARCHIVE_SHA256=<sha256> ./setup.sh
```

On macOS, check `brew info llvm` before choosing the version.

pllvm does not ship a self-contained toolchain. The compiler uses the LLVM
libraries it was built against, invokes the local clang for code generation and
linking, and runs the package tool with a local Python 3.11+ interpreter.

To build a release tree and install it:

```sh
./install.sh
export PATH="$HOME/.pllvm/bin:$PATH"
```

The default prefix is `~/.pllvm`; `./install.sh /path/to/prefix` and
`PREFIX=/path/to/prefix` override it. The script installs the compiler, `portc`,
the Python package tool, and the bundled library sources. Use
`PLLVM_INSTALL_PRESET=dev` to install a development build, or
`PLLVM_INSTALL_SKIP_BUILD=1` to install an existing `build/<preset>` tree.

## Create a package

```sh
./build/dev/bin/pllvm new hello --bin
cd hello
../build/dev/bin/pllvm run
```

`pllvm new` writes a `pllvm.toml` manifest and a `src/main.pll`. `pllvm build`
compiles and links the package, and `pllvm run` executes it.

## Debugging

The `dev` profile enables debug information. On macOS, `pllvm build` also writes
`build/dev/<name>.dSYM` next to the executable, so lldb can set source
breakpoints without a wrapper:

```sh
pllvm build
lldb build/dev/hello
```

## Documentation

- [Getting started](https://dtcxzyw.github.io/pllvm/guide/getting-started.html)
- [Language reference](https://dtcxzyw.github.io/pllvm/language/)
- [User guide](https://dtcxzyw.github.io/pllvm/guide/)
- [Contributor guide](https://dtcxzyw.github.io/pllvm/contributing/)

## Credits

The package model follows [Cargo](https://doc.rust-lang.org/cargo/), and the
compile-time layer follows Rust's
[generics](https://doc.rust-lang.org/reference/items/generics.html) and
[macros](https://doc.rust-lang.org/reference/macros.html). These links
acknowledge prior art; pllvm is not affiliated with the Rust or Cargo projects.

## License

pllvm is licensed under the Apache License 2.0. See [LICENSE](LICENSE).

## Disclaimer

pllvm is an independent project. It is not an official LLVM project and is not
affiliated with or endorsed by the LLVM Project. LLVM and its branding belong
to the LLVM community; the name is used here only to identify the IR dialect
that pllvm targets.
