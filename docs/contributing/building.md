# Building the Compiler

## Environment

`./setup.sh` provisions the development environment on Linux and macOS.
`./setup.ps1` does the same on Windows and assumes that MSVC is already
installed. Both scripts are idempotent and install the pinned LLVM/clang, uv,
the locked Python tooling, and the pre-commit hook. They also build or install
GoogleTest for the C++ unit tests.

The compiler targets the pinned LLVM nightly development branch, currently 24.
On Linux the setup script installs it from apt.llvm.org and works around
incomplete MLIR APT packages by creating placeholder files for tool paths
referenced by LLVM's CMake target files. Nightly packages advance, so rerun
`./setup.sh` (or upgrade the installed llvm/clang packages) before testing to
keep local builds on the same snapshot as CI.

On macOS, `setup.sh` uses a matching Homebrew `llvm` formula when one exists.
Because Homebrew only packages LLVM releases, a nightly toolchain can be
supplied instead:

```sh
LLVM_ARCHIVE_URL=https://example.invalid/llvm-nightly.tar.xz \
LLVM_ARCHIVE_SHA256=<sha256> \
./setup.sh
```

On Windows, `setup.ps1` looks for `llvm-config.exe` on `PATH`, in
`PLLVM_LLVM_PREFIX`, and in `%ProgramFiles%\LLVM`. It can install LLVM with
winget, install a nightly MSI, or unpack a toolchain archive:

```powershell
.\setup.ps1 -LLVMInstallerUrl https://example.invalid/LLVM-24-nightly-win64.msi
.\setup.ps1 -LLVMArchiveUrl https://example.invalid/llvm-win64.tar.xz `
  -LLVMArchiveSha256 <sha256>
```

The build does not require MLIR APIs. MLIR is only needed when the linked Clang
was built with ClangIR, and Clang's own CMake package loads it in that case.

Python tooling is managed by uv through `pyproject.toml` and `uv.lock`. Run
Python commands with `uv run`; do not create ad hoc environments.

## Presets

The project provides CMake presets:

| Preset | Purpose |
|---|---|
| `dev` | Debug build with warnings as errors. |
| `release` | Optimized build. |
| `asan` | AddressSanitizer build. |
| `ubsan` | UndefinedBehaviorSanitizer build. |
| `fuzz` | libFuzzer build used by scheduled fuzzing. |

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
cmake --build --preset dev --target check-pllvm
```

The `check-pllvm` target runs the lit suite. `ctest` runs the C++ tests
registered with CMake; the lit suite is separate.

## Manual configuration

The top-level `CMakeLists.txt` locates LLVM with `llvm-config`, derives
`LLVM_DIR` and `Clang_DIR`, and takes the C++ standard from
`llvm-config --cxxflags`. It probes `PLLVM_LLVM_PREFIX`, Homebrew on macOS, and
`%ProgramFiles%\LLVM` on Windows before falling back to `PATH`. To use a
different installation, point CMake at it:

```sh
cmake -S . -B build/custom -G Ninja \
  -DPLLVM_LLVM_PREFIX=/path/to/llvm
```

Passing `LLVM_DIR`, `Clang_DIR`, and `MLIR_DIR` explicitly also works;
`llvm-config` still supplies the toolchain prefix and the C++ standard. The
compiler invokes the clang driver installed next to the linked LLVM for code
generation and linking; set `PLLVM_CLANG` to override it.

`libzstd-dev` is required because `LLVMSupport` links zstd. CURL and LibEdit are
optional LLVM features; the build does not require their development packages.

## Build options

- `PLLVM_ENABLE_WERROR` treats warnings as errors.
- `PLLVM_ENABLE_ASAN` and `PLLVM_ENABLE_UBSAN` enable sanitizers.
- `PLLVM_ENABLE_FUZZERS` builds the libFuzzer targets.
- `CMAKE_BUILD_TYPE` selects the optimization level.

The dev preset enables warnings as errors. CI builds dev, release, ASan, and
UBSan on Linux. macOS and Windows are supported by the setup scripts, but they have no
CI jobs: upstream does not publish LLVM nightly builds for those platforms, so
the jobs would test a different toolchain than the pinned development branch.
The `Driver` and `Execution` suites encode x86-64 Linux objects and host
execution with POSIX shell tooling, so they are excluded outside Linux until
they grow per-platform expectations.

## Outputs

Libraries are written under `build/<preset>/lib`, and the compiler binary is
`build/<preset>/bin/pllvm`. `compile_commands.json` is generated for tooling.

## Documentation

The manual is an mdBook rooted at `book.toml` and sourced from `docs/`. With
mdBook 0.5 installed, build or preview it from the repository root:

```sh
mdbook build
mdbook serve --open
```

The HTML is written to `build/book`. The docs workflow builds the book on pull
requests and deploys `main` to GitHub Pages.
