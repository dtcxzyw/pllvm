# User Guide

These pages are task-oriented. They assume you know the basics of LLVM IR; the
[language reference](../language/index.md) covers the pllvm additions, and the
[LLVM LangRef](https://llvm.org/docs/LangRef.html) defines the IR baseline.

| Task | Page |
|---|---|
| Build the compiler and run a first program | [Getting started](getting-started.md) |
| Create a package, add dependencies, and choose a profile | [Packages](packages.md) |
| Turn an existing C build into a pllvm package | [Porting C with portc](portc.md) |
| Use the compiler and package commands | [Toolchain](toolchain.md) |
| Write and run tests | [Testing](testing.md) |
| Write IR that optimizes well | [Writing fast IR](performance.md) |
| Debug at the source line level | [Debugging](debugging.md) |
| Optimize with profile-guided optimization | [Profiling](profiling.md) |

The examples use `pllvm` and `portc` as installed commands. From a source
checkout, use `build/dev/bin/pllvm` or add that directory to `PATH`.
