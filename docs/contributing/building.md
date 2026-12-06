# Building the Compiler

A development build uses CMake and Ninja. The setup scripts install the matching
LLVM toolchain and the rest of the development environment.

## Environment

`./setup.sh` provisions the development environment on Linux and macOS.
`./setup.ps1` does the same on Windows and assumes that MSVC is installed. It
imports the MSVC developer environment from `vcvars64.bat` so clang and
lld-link find the Visual Studio and Windows SDK libraries without starting
from a Developer Command Prompt. Both scripts are idempotent and install the
pinned LLVM/clang, uv, the locked Python tooling, and the pre-commit hook. They
also build or install GoogleTest.

The development line targets the LLVM 24 nightly branch. Release builds target
the supported released lines, currently LLVM 23. On Linux the setup script
installs either line from apt.llvm.org and works around incomplete MLIR
packages by creating placeholder files for tool paths referenced by LLVM's
CMake files. Nightly packages advance, so rerun `./setup.sh` before testing to
stay on the same snapshot as `ci.yml`.

To use the released line locally, request it explicitly:

```sh
LLVM_VERSION=23 LLVM_CHANNEL=release ./setup.sh
```

On macOS, `setup.sh` uses a matching Homebrew `llvm@<major>` formula when one
exists and otherwise falls back to `llvm`, then verifies the requested major.
Homebrew currently packages the LLVM 23 release line. Select it explicitly
instead of running the default nightly setup on macOS:

```sh
LLVM_VERSION=23 LLVM_CHANNEL=release ./setup.sh
```

Or use an existing installation, or supply a nightly archive:

```sh
PLLVM_LLVM_PREFIX=/path/to/llvm ./setup.sh

LLVM_ARCHIVE_URL=https://example.invalid/llvm-nightly.tar.xz \
LLVM_ARCHIVE_SHA256=<sha256> \
./setup.sh
```

`setup.sh` itself is unchanged; the version is selected with these environment
variables. `ci.yml` uses the nightly line on Linux, while the macOS CI job
selects the released line that Homebrew provides.

On Windows, `setup.ps1` looks for `llvm-config.exe` on `PATH`, in
`PLLVM_LLVM_PREFIX`, and in `%ProgramFiles%\LLVM`. It can install LLVM with
winget, install an MSI that contains development files, or unpack the full
release archive:

```powershell
.\setup.ps1 -LLVMArchiveUrl https://example.invalid/llvm-win64.tar.xz `
  -LLVMArchiveSha256 <sha256>
```

The official `LLVM-<version>-win64.msi` is built with
`LLVM_INSTALL_TOOLCHAIN_ONLY` and contains no headers, libraries, CMake
package files, or `llvm-config`; use the
`clang+llvm-<version>-x86_64-pc-windows-msvc.tar.xz` archive when building
pllvm. Its CMake package needs zlib and zstd, and its PDB support needs the
Visual Studio DIA SDK. `setup.ps1` installs static zlib and zstd through vcpkg
when `VCPKG_INSTALLATION_ROOT` or `VCPKG_ROOT` is set, and points
`MSVC_DIA_SDK_DIR` at the Visual Studio DIA SDK.

The build does not use MLIR APIs. MLIR is loaded only because the pinned Clang
was built with ClangIR. Python tooling is managed by uv through `pyproject.toml`
and `uv.lock`; run Python commands with `uv run`.

## Presets

| Preset | Purpose |
|---|---|
| `dev` | Debug build with warnings as errors. |
| `release` | Optimized build. |
| `asan` | AddressSanitizer build. |
| `ubsan` | UndefinedBehaviorSanitizer build. |
| `fuzz` | libFuzzer build for scheduled fuzzing. |

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
cmake --build --preset dev --target check-pllvm
```

`check-pllvm` runs the lit suite. `ctest` runs the C++ tests registered with
CMake; the lit suite is separate.

## Manual configuration

The top-level `CMakeLists.txt` locates LLVM with `llvm-config`, derives
`LLVM_DIR` and `Clang_DIR`, and takes the C++ standard from
`llvm-config --cxxflags`. It probes `PLLVM_LLVM_PREFIX`, Homebrew on macOS, and
`%ProgramFiles%\LLVM` on Windows before falling back to `PATH`. To use a
different installation:

```sh
cmake -S . -B build/custom -G Ninja \
  -DPLLVM_LLVM_PREFIX=/path/to/llvm
```

Passing `LLVM_DIR`, `Clang_DIR`, and `MLIR_DIR` explicitly also works;
`llvm-config` still supplies the prefix and C++ standard. The compiler invokes
the clang driver installed next to the linked LLVM; set `PLLVM_CLANG` to
override it.

`libzstd-dev` is required because `LLVMSupport` links zstd. CURL and LibEdit are
optional LLVM features and are not required.

## Build options

- `PLLVM_ENABLE_WERROR` treats warnings as errors.
- `PLLVM_ENABLE_ASAN` and `PLLVM_ENABLE_UBSAN` enable sanitizers.
- `PLLVM_ENABLE_FUZZERS` builds the libFuzzer targets.
- `CMAKE_BUILD_TYPE` selects the optimization level.

The dev preset enables warnings as errors. `ci.yml` builds dev, release, ASan,
and UBSan on Linux against the latest LLVM nightly, and runs the released
Homebrew LLVM line on macOS. `release.yml` builds and tests the released LLVM
line on Linux, macOS, and Windows. The `Driver` and `Execution` suites assume
x86-64 Linux objects and POSIX host execution, so they are excluded outside
Linux until they grow per-platform expectations; `test/MacOS/` covers the
platform-specific debugging and linking behavior.

## Outputs

Libraries are written under `build/<preset>/lib`, and the compiler binary is
`build/<preset>/bin/pllvm`. `compile_commands.json` is generated for tooling.

## Installing

`install.sh` builds the `release` preset and installs into a prefix. The
default prefix is `~/.pllvm`:

```sh
./install.sh
export PATH="$HOME/.pllvm/bin:$PATH"
PLLVM_INSTALL_PRESET=dev ./install.sh "$HOME/.local"
```

The installed files are relocatable, but the toolchain is not self-contained:
the compiler loads the LLVM shared libraries it was built against and invokes
that LLVM's clang, and package commands need a local Python 3.11+ interpreter.
Install the matching LLVM and Python on the machine that runs pllvm.

```text
<prefix>/bin/pllvm
<prefix>/bin/portc
<prefix>/share/pllvm/library/**/*.pll
<prefix>/share/pllvm/portc/*.py
<prefix>/share/pllvm/python/pllvm_pkg/*.py
```

The compiler looks for library sources relative to its own executable.
`PLLVM_LIBRARY_DIR` overrides the library root. Every `.pll` file below that
root is a module in the `pllvm` package. The package tool is invoked with the
Python interpreter on
`PATH`; set `PLLVM_PYTHON` to choose one explicitly. `PLLVM_PYTHONPATH`
overrides the installed package-tool directory.

## Documentation

The manual is an mdBook rooted at `book.toml` and sourced from `docs/`. With
mdBook 0.5 installed, build or preview it from the repository root:

```sh
mdbook build
mdbook serve --open
```

The HTML is written to `build/book`. The docs workflow builds the book on pull
requests and deploys `main` to GitHub Pages.
