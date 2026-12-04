# Debugging

pllvm emits debug information as source-location mapping, not as a
reconstruction of source-level types or variables. The language is IR-like and
values are SSA, so line tables are enough for breakpoints, stepping, and sample
PGO.

## What is emitted

- A `DICompileUnit`, `DIFile`, `DISubprogram`, and `DILocation` metadata graph
  once per module.
- `!dbg` on every instruction, mapping it to the `.pll` file, line, and column
  that produced it.
- Source locations through templates, macros, and quotes. Generated
  instructions use the location of the construct that produced them; the
  invocation site is recorded as the caller location when useful. No hidden
  generated source file is introduced.
- Procedural-macro builder calls accept an explicit source location. Without
  one, generated instructions inherit the invocation site.
- With `-g`, a `DILocalVariable` for every named SSA result and parameter,
  located by `#dbg_value`; an alloca gets `#dbg_declare` instead. The emitted
  IR keeps the source names. `-gline-tables-only` emits neither.

Variable types are reconstructed from the IR type: `iN` is a signed integer,
`i1` is a boolean, floating-point types keep their width, `ptr` is an address,
arrays and fixed vectors are arrays, and structures are forward-declared.
Member layouts of pllvm-defined aggregates are not emitted, so a debugger can
print scalars and addresses but not the fields of a structure.

A function that supplies its own `!dbg` subprogram keeps manual control; pllvm
does not add generated variables to it. Write `DILocalVariable` and
`llvm.dbg.value` yourself in that case.

The compiler reads `#dbg_value`, `#dbg_declare`, and `#dbg_label` records and
keeps them as debug records, so a source module that carries them can be
compiled by pllvm or produced by a generator that emits debug records. Do not
rewrite them to the legacy `llvm.dbg.*` intrinsics; the backend consumes the
record form.

Full DI types, composite type layouts, and named variable locations are not
emitted by the compiler. A debugger sees line-level information and SSA values.

Standard LLVM DI metadata written directly in a `.pll` file is preserved:
`DIFile`, `DICompileUnit`, `DIBasicType`, `DISubroutineType`, `DICompositeType`,
`DIDerivedType`, `DISubprogram`, `DILocation`, `DILexicalBlock`,
`DILocalVariable`, `DINamespace`, `DIGlobalVariable`,
`DIGlobalVariableExpression`, `DILabel`, and `DIExpression` (including its
operands). Debug intrinsics such as `llvm.dbg.value` and `llvm.dbg.declare`
keep their metadata arguments. A specialized DI node or field that pllvm does
not support is diagnosed instead of being replaced by an empty node.

## Building with debug info

Use the clang-compatible flags:

```sh
pllvm build --profile dev
pllvm compile src/main.pll --module-path hello -g -o main.o
```

`-g` emits full line tables; `-gline-tables-only` (or `-gmlt`) emits line tables
without other debug information. Format and packaging flags include `-gdwarf-4`,
`-gdwarf-5`, `-gsplit-dwarf`, `-gpubnames`, `-gz`, and `-gcodeview`.

The `[profile.dev]` defaults can set `debug = "full"`; release profiles often
use `debug = "line-tables"`. `split-debuginfo` and `debug-info-format` are
profile fields. `-gsplit-dwarf` writes a sibling `.dwo` file, and `-gz=zlib` or
`-gz=zstd` asks the backend to compress debug sections.

## Verification failures

The compiler verifies each function after lowering it and verifies the complete
module before code generation. A function-level failure names the function and
points at the source location of the instruction that the LLVM verifier
rejected.

When a failure leaves the module in an inspectable state, preserve it with
`--emit-ir-on-error <file>`, or use `--keep-ir` to write `<output>.ll` next to
the requested output. The file contains the unverified module, so it may not
pass `llvm-as`; it is there to compare the generated IR with the source.

```sh
pllvm compile broken.pll --keep-ir -o broken.o
```

## Reproducible paths

Source paths are the original `.pll` paths. Use
`-fdebug-compilation-dir=<dir>`, `-ffile-prefix-map=<from=to>`, and
`-fdebug-prefix-map=<from=to>` to make builds reproducible without changing the
source mapping used by diagnostics.

## Limitations

- Structure variables are forward-declared: their fields and layout are not
  described.
- `importC` declarations do not add debug types beyond what line mapping needs.
- Optimized builds keep locations best-effort; LLVM updates them through
  inlining and instruction movement, and a value can show as `<optimized out>`.
- Coverage instrumentation and reporting are out of scope.

## Checking debug info

`llvm-dwarfdump --debug-line <object>` shows the line table, and
`llvm-dwarfdump --debug-info <object>` shows the variables and their types.
Tests check that every instruction has a location, that locations survive
templates and macros, that `-g` describes named values and allocas, and that
path remapping produces reproducible output.
