# Building the Compiler

## Environment

`./setup.sh` provisions the development environment. It is idempotent and
installs the base system packages, LLVM/clang/MLIR nightly from apt.llvm.org,
uv, the locked Python tooling, and the pre-commit hook.

The compiler targets the pinned LLVM nightly development branch, currently 24.
The setup script also works around incomplete MLIR APT packages by creating
placeholder files for tool paths referenced by LLVM's CMake target files.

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
`LLVM_DIR`, `Clang_DIR`, and `MLIR_DIR`, and takes the C++ standard from
`llvm-config --cxxflags`. To use a different installation, point CMake at its
config directories:

```sh
cmake -S . -B build/custom -G Ninja \
  -DLLVM_DIR=/path/to/llvm/lib/cmake/llvm \
  -DClang_DIR=/path/to/clang/lib/cmake/clang \
  -DMLIR_DIR=/path/to/mlir/lib/cmake/mlir
```

`libzstd-dev` is required because `LLVMSupport` links zstd. CURL and LibEdit are
optional LLVM features; the build does not require their development packages.

## Build options

- `PLLVM_ENABLE_WERROR` treats warnings as errors.
- `PLLVM_ENABLE_ASAN` and `PLLVM_ENABLE_UBSAN` enable sanitizers.
- `CMAKE_BUILD_TYPE` selects the optimization level.

The dev preset enables warnings as errors. CI builds dev, ASan, and UBSan.

## Outputs

Libraries are written under `build/<preset>/lib`, and the compiler binary is
`build/<preset>/bin/pllvm`. `compile_commands.json` is generated for tooling.
