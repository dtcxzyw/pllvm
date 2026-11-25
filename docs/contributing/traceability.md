# Design Traceability

This page maps the language design topics to their implementation and primary
tests. It is a navigation aid, not a second specification.

| Topic | Implementation | Tests |
|---|---|---|
| Types and constants | `lib/Sema/Sema.cpp`, `lib/SemIR/Stores.cpp` | `test/Sema`, `test/Execution/constant-*` |
| Attributes and metadata | `lib/Parse/InstructionParser.cpp`, `lib/IR/Lowering.cpp` | `test/CodeGen/attribute-*`, `test/Audit` |
| Modules and interfaces | `lib/Driver/Driver.cpp`, `lib/SemIR/Interface.cpp` | `test/Driver/interface-*`, `test/Driver/import-*` |
| Mangling | `lib/Sema/Sema.cpp`, `lib/Support/Demangle.cpp` | `test/CodeGen/tpl.pll`, `test/CodeGen/mangling-injectivity.test` |
| Conditional compilation | `lib/Parse/Conditional.cpp`, `lib/Support/Config.cpp` | `test/Driver/cfg-*`, `test/Execution/config-predicates.pll` |
| Templates | `lib/Sema/Sema.cpp` | `test/CodeGen/tpl.pll`, `test/Execution/template-*` |
| Macros and quotes | `lib/Parse/Macros.cpp`, `lib/Parse/SyntaxBuilder.cpp`, `lib/Meta/JITExecutor.cpp`, `lib/Meta/ValueABI.cpp` | `test/Execution/macro-*`, `test/Sema/macro-*`, `unittests/Parse/ParserTest.cpp`, `unittests/Parse/MacrosTest.cpp`, `unittests/Parse/SyntaxBuilderTest.cpp` |
| Procedural macros | `lib/Sema/Sema.cpp`, `lib/IR/Builder.cpp` | `test/Execution/proc_*`, `test/Execution/proc-*`, `test/Driver/proc-macro-verify.test` |
| Builder ABI and JIT | `lib/IR/Builder.cpp`, `lib/Meta/JIT.cpp`, `lib/Meta/JITRuntime.cpp`, `lib/Meta/JITExecutor.cpp` | `unittests/IR/BuilderTest.cpp`, `unittests/Meta/JITTest.cpp`, `test/Execution/meta-jit-*` |
| Code generation | `lib/CodeGen/CodeGen.cpp`, `lib/Driver/Driver.cpp` | `test/Driver/clang-handoff.test`, `test/Execution` |
| Debug and PGO | `lib/IR/Lowering.cpp`, `lib/Driver/Driver.cpp` | `test/Execution/debug-*`, `test/Driver/debug-*` |
| Package management | `python/pllvm_pkg/cli.py` | `python/tests/test_package.py`, `test/Driver/package*` |
| Standard library and C FFI | `lib/Driver/libc/*.pll`, `lib/Driver/LibcPackage.cpp`, `lib/CodeGen/CImport.cpp` | `test/Execution/libc-*`, `test/Execution/c-*` |
