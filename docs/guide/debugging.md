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

## Reproducible paths

Source paths are the original `.pll` paths. Use `-fdebug-compilation-dir`,
`-ffile-prefix-map`, and `-fdebug-prefix-map` to make builds reproducible
without changing the source mapping used by diagnostics.

## Limitations

- No DI type metadata or source-level struct field names from pllvm-defined
  types.
- `importC` declarations do not add debug types beyond what line mapping needs.
- Optimized builds keep line mappings best-effort; LLVM updates them through
  inlining and instruction movement.
- Coverage instrumentation and reporting are out of scope.

## Checking debug info

`llvm-dwarfdump --debug-line <object>` shows the line table. Tests check that
every instruction has a location, that locations survive templates and macros,
and that path remapping produces reproducible output.
