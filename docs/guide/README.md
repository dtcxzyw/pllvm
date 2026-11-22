# User Guide

This guide is task-oriented. It assumes you know the basics of LLVM IR; the
[language reference](../language/README.md) covers the pllvm additions, and the
[LLVM LangRef](https://llvm.org/docs/LangRef.html) defines the IR baseline.

| Task | Page |
|---|---|
| Build the compiler and run a first program | [Getting started](getting-started.md) |
| Create a package, add dependencies, and choose a build profile | [Packages](packages.md) |
| Use the compiler and package commands | [Toolchain](toolchain.md) |
| Write IR that optimizes well | [Writing fast IR](performance.md) |
| Debug at the source line level | [Debugging](debugging.md) |
| Optimize with profile-guided optimization | [Profiling](profiling.md) |

The compiler is under active development. The commands on these pages describe
the intended toolchain; not every command is implemented in the current tree.
