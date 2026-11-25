# pllvm

[![CI](https://github.com/dtcxzyw/pllvm/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/dtcxzyw/pllvm/actions/workflows/ci.yml)

pllvm is a general-purpose programming language built on a portable dialect of
LLVM IR. It keeps the IR explicit while adding the structure needed for larger
programs, and defines its semantics on the LLVM IR abstract machine.

The [language manual](docs/README.md) covers the language and toolchain. The
compiler is under active development; the manual describes the intended
language.

## Development setup

```sh
./setup.sh
```

The script is idempotent. It installs the system packages, the pinned
LLVM/clang/MLIR nightly, uv, the Python tooling environment, and the
pre-commit hook.

## Build and test

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
cmake --build --preset dev --target check-pllvm
```

## Learn more

- [Getting started](docs/guide/getting-started.md)
- [Language reference](docs/language/README.md)
- [Contributor guide](docs/contributing/README.md)
- [Release notes](docs/releases.md)

## License

pllvm is licensed under the Apache License 2.0. See [LICENSE](LICENSE).

## Disclaimer

pllvm is an independent project. It is not an official LLVM project and is not
affiliated with or endorsed by the LLVM Project. LLVM and its branding belong
to the LLVM community; the name is used here only to identify the IR dialect
that pllvm targets.
