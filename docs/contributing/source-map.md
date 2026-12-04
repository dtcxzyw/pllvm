# Source Map

This page maps common language features to the code that implements them. Use
it when you know what you want to change but not where the code lives. The paths
are starting points, not an exhaustive index.

| Area | Start here | Tests |
|---|---|---|
| Types, constants, templates | `lib/Sema/Sema.cpp`, `lib/SemIR/Stores.cpp` | `test/Sema`, `test/Execution/template-*` |
| Syntax and conditional compilation | `lib/Parse`, `lib/Syntax` | `test/Parse`, `test/Driver/cfg-*` |
| Modules and interfaces | `lib/Sema`, `lib/SemIR/Interface.cpp`, `lib/Driver` | `test/Driver/interface-*`, `test/Driver/import-*` |
| Macros and quote expansion | `lib/Parse/Macros.cpp`, `lib/Parse/SyntaxBuilder.cpp` | `test/Execution/macro-*`, `test/Sema/macro-*`, `unittests/Parse` |
| Procedural macros and builder | `lib/Sema`, `lib/IR/Builder.cpp`, `lib/Meta` | `test/Execution/proc-*`, `unittests/IR/BuilderTest.cpp` |
| C import and export | `lib/CodeGen/CImport.cpp`, `lib/CodeGen/ExportHeader.cpp` | `test/Execution/c-*`, `unittests/CodeGen` |
| Code generation | `lib/IR/Lowering.cpp`, `lib/CodeGen/CodeGen.cpp` | `test/CodeGen`, `test/Execution` |
| Debug info and PGO | `lib/IR/Lowering.cpp`, `lib/Driver` | `test/Execution/debug-*`, `test/Driver/debug-*` |
| Package tool | `python/pllvm_pkg` | `python/tests` |

When a change affects the parser, add a focused lit or unit test next to the
existing coverage for that construct. For ABI or layout changes, add an
execution test on the affected target.
