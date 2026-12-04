# Contributor Guide

The pllvm compiler is C++ and links LLVM and clang in-process. MLIR is a
transitive toolchain dependency required by ClangIR in the pinned clang build;
pllvm does not use MLIR APIs directly. It builds with CMake and Ninja, uses lit
and GoogleTest, and follows LLVM's coding standards.

This guide covers the parts a compiler contributor needs:

1. [Architecture](architecture.md): the compilation pipeline, components, and
   dependency graph.
2. [Building](building.md): toolchain setup, CMake presets, and sanitizer
   builds.
3. [Testing](testing.md): lit, unit tests, execution tests, and cross-target
   checks.
4. [Options](options.md): the TableGen command-line option workflow.
5. [Workflow](workflow.md): commits, style, pre-commit, and releases.

The full repository conventions are in `AGENTS.md`; the pages here explain the
reasoning and the tasks a human contributor performs.
