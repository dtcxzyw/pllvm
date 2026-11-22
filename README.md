# pllvm

Portable llvm IR as a general purpose programming language

## Development setup

```sh
./setup.sh
```

The script is idempotent. It installs the system packages, LLVM/clang/MLIR
nightly, uv, the Python tooling environment, and the pre-commit hook.

## Build

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
cmake --build --preset dev --target check-pllvm
```
