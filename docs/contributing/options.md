# Command-Line Options

Options belong to the driver, not to library globals. pllvm declares them in
`include/pllvm/Driver/Options.td` with LLVM's TableGen option classes. CMake
generates the parser with `llvm-tblgen -gen-opt-parser-defs` during the build.

## Adding an option

1. Add a `Flag`, `Separate`, `Joined`, or `JoinedOrSeparate` record to
   `Options.td`.
2. Give it a `HelpText` and, where useful, a `MetaVarName`.
3. Add the corresponding field to `pllvm::Options`.
4. Read it in `Options::parse` with the generated `OPT_<name>` ID.
5. Add a unit test in `unittests/Driver/OptionsTest.cpp`, and a lit test when
   the option changes compiler output.

Keep option names and help text stable once documented. Tool-only options stay
in the driver option table; they do not become library globals.

## Generated parser

`Options::parse` rejects unknown arguments and missing option arguments before
the driver runs. `--help` and `--help-hidden` use the generated help table. The
driver consumes the typed `Options` struct, so option handling stays in one place
and can be tested without invoking the compiler.
