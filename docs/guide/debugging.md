# Debugging

pllvm emits source-level debug information for an IR-shaped language: the
source is SSA, and every instruction has an exact source location. A debugger
can set breakpoints, step, inspect functions, parameters, named SSA values, and
global variables, and print scalar and pointer values.

## What you get

With `-g`, each module gets a compile unit, files, subprograms, function
signatures, global variables, and source locations. Every instruction carries
`!dbg` metadata pointing at the `.pll` file, line, and column that produced it,
including instructions produced by templates, macros, and quotes.

Each generated subprogram has a `DISubroutineType` built from the LLVM function
type: the return type, every parameter type, and a trailing null for a variadic
function. A `void` return has no return type, and a variadic function produces
`DW_TAG_unspecified_parameters`. The signature also covers unnamed aggregate
types; those stay declarations, as described below.

Named SSA results and parameters get `DILocalVariable` records and
`#dbg_value`. A value is described at its definition and again immediately
before instructions that use it, which keeps parameters and named results
visible at their use sites after unrelated instructions and register
allocation. An alloca gets `#dbg_declare` and is not repeated as a value.
`-gline-tables-only` emits line tables without types, variables, or globals. A
function that supplies its own `!dbg` subprogram keeps manual control: pllvm
does not add generated variables to it.

Variable and function types are reconstructed from the LLVM type. `iN` becomes
a signed integer, `i1` a boolean, and floating-point types keep their width.
`ptr` becomes a `DW_TAG_pointer_type`; LLVM IR has opaque pointers, so the
pointee is unknown, while the size, alignment, and DWARF address space describe
the pointer itself. Arrays and fixed vectors keep their element type and
bounds. Structure types are forward-declared, so a debugger can name the type
and print scalars and addresses but not the fields of a pllvm-defined struct.

Named global definitions get a `DIGlobalVariableExpression` attached to the
global, with the compile unit's file and type. Global declarations do not.
SemIR does not record a source line for a global, so its declaration line is
the start of the compile unit's file. An explicit `!dbg` attachment on a global
suppresses the generated entry.

The compiler reads and preserves `#dbg_value`, `#dbg_declare`, and `#dbg_label`
records. Do not rewrite them to the legacy `llvm.dbg.*` intrinsics. Standard
LLVM DI metadata written directly in a `.pll` file is also preserved;
unsupported DI nodes are diagnosed instead of silently replaced.

## Build with debug info

`pllvm build` uses the `dev` profile, which enables full debug information,
matching Cargo's `dev` profile. To control it explicitly:

```toml
[profile.dev]
debug = "full"          # or "line-tables" / false
```

`pllvm compile` also accepts the clang-compatible debug flags directly:

```sh
pllvm compile src/main.pll --module-path hello -g -o main.o
```

The clang-compatible flags are available: `-g`, `-gline-tables-only` (or
`-gmlt`), `-gdwarf-4`, `-gdwarf-5`, `-gsplit-dwarf`, `-gpubnames`, `-gz`, and
`-gcodeview`.

In a manifest, `debug = "full"` or `debug = "line-tables"` sets the profile
default. A release profile commonly uses line tables only.

### macOS

On macOS, the linker does not copy DWARF into the executable. It records a debug
map pointing at the object files, so the objects must still exist when
`dsymutil` runs. When a debug build is linked for a macOS target, pllvm runs
`dsymutil` and writes `<output>.dSYM` next to the executable before deleting
its temporary objects. The bundle is what lldb reads for source-level
debugging:

```sh
pllvm build
lldb build/dev/hello
```

There is no `pllvm-lldb` wrapper; lldb finds the `.dSYM` bundle next to the
executable, so no extra flag is required. The `split-debuginfo` profile key is
accepted, but a macOS debug link always produces a `.dSYM` because pllvm does
not retain the temporary object files that an unpacked debug map would need.
Use `strip` to remove debug information from a release.

### Windows

Windows debuggers read CodeView, so `-g` and `-gline-tables-only` select CodeView
automatically when the target is Windows, and a debug link writes a PDB next to
the executable or DLL. `-gdwarf-4` or `-gdwarf-5` keeps DWARF on Windows when a
different consumer needs it, and `-gcodeview` selects CodeView explicitly.
Linux and macOS targets keep DWARF.

For the PDB to describe everything, link the same debug configuration: the
compiler already passes `/DEBUG` for Windows debug links. `llvm-readobj
--sections` shows the CodeView `.debug$S` and `.debug$T` sections in objects,
and `llvm-pdbutil dump -modules` reads the PDB.

## When verification fails

The compiler verifies each lowered function and the complete module before
codegen. A failure names the function and points at the source location of the
instruction the verifier rejected.

Use `--emit-ir-on-error <file>` to choose an exact path for the unverified
module, or `--keep-ir` to write it next to the requested output. `--keep-ir`
appends `.ll` to the output path, so `-o broken.o` produces `broken.o.ll`:

```sh
pllvm compile broken.pll --keep-ir -o broken.o
```

Neither option changes the normal output; a successful compile still writes the
requested object, assembly, or bitcode. To emit IR text as the primary output,
use `--emit-llvm-text -o broken.ll`. The saved module may not pass `llvm-as`; it
exists so you can compare generated IR with the source.

## Reproducible paths

Use `-fdebug-compilation-dir=<dir>`, `-ffile-prefix-map=<from=to>`, and
`-fdebug-prefix-map=<from=to>` to keep debug paths stable across machines.
These options do not change the source paths used in diagnostics.

## Limitations

- Struct and aggregate types are forward-declared; their fields and member
  layout are not described. LLVM IR has no struct memory object to attach field
  locations to, so a debugger can name and address a struct value but cannot
  expand its fields.
- Lexical scopes and inlined-at chains are not synthesized for template,
  macro, or quote code. SemIR records only a line and column for each generated
  instruction, not the expansion call site or scope nesting. Explicit
  `DILexicalBlock` and `DILocation` metadata written in a `.pll` file is
  preserved, including `inlinedAt`.
- `importC` declarations add only the debug information needed for line
  mapping.
- Optimized builds keep locations best-effort. Inlining and instruction
  movement can make a value appear as `<optimized out>`.
- Coverage instrumentation is out of scope.

`llvm-dwarfdump --debug-line <object>` shows the line table, and
`llvm-dwarfdump --debug-info <object>` shows variables and types. On macOS,
inspect the bundle with `llvm-dwarfdump --debug-line <output>.dSYM`.
