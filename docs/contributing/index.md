# Contributor Guide

The pllvm compiler is a C++ program that links LLVM and clang in-process. It
parses an IR-like source language into a compact syntax tree, checks it into a
semantic IR, builds an LLVM module, verifies it, and hands it to clang for code
generation and linking. MLIR is present only because the pinned clang build
enables ClangIR; pllvm does not use MLIR APIs.

| Topic | Page |
|---|---|
| How the compiler is put together | [Architecture](architecture.md) |
| Where a language feature is implemented | [Source map](source-map.md) |
| Set up, configure, and build | [Building](building.md) |
| Run the test suites | [Testing](testing.md) |
| Add a command-line option | [Command-line options](options.md) |
| Commit and release conventions | [Workflow](workflow.md) |

Repository-wide conventions live in `AGENTS.md`. The pages here explain the
reasoning and the tasks a human contributor performs.
