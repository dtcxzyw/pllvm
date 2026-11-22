# Command-Line Options

pllvm does not use `cl::opt` globals. Options are declared in
`include/pllvm/Driver/Options.td` using LLVM's TableGen option classes and the
parser is generated during the build with:

```sh
llvm-tblgen -I <llvm-include> -gen-opt-parser-defs \
  include/pllvm/Driver/Options.td -o build/dev/lib/Driver/Options.inc
```

`lib/Driver/Options.cpp` includes the generated file to define the stable option
IDs, the `OptTable` tables, and the typed `pllvm::Options` struct. CMake creates
the `pllvmOptionsInc` target and makes `pllvmDriver` depend on it, so a clean
build regenerates the parser automatically.

## Adding an option

1. Add a `Flag`, `Separate`, `Joined`, or `JoinedOrSeparate` record to
   `Options.td`.
2. Give it a `HelpText` and, where useful, a `MetaVarName`.
3. Add the corresponding field to `pllvm::Options`.
4. Read it in `Options::parse` with the generated `OPT_<name>` ID.
5. Add a unit test in `unittests/Driver/OptionsTest.cpp` and a lit test when
   the option changes compiler output.

Keep option names and help text stable once they are documented. Tool-only
options stay in the driver option table; they do not become library globals.

## Generated parser behavior

`Options::parse` rejects unknown arguments and missing option arguments before
the driver runs. `--help` and `--help-hidden` use the generated help table.
The driver consumes the typed struct, so option handling stays in one place and
can be tested without invoking the compiler.
