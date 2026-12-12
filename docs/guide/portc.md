# Porting C with portc

`portc` turns an upstream C build into a normal pllvm package. It is a
generator, not a second build system: the result has `pllvm.toml` and
`src/*.pll` and is built with `pllvm build`.

The install script installs `portc` next to the compiler. It needs Python 3.11+
and the matching LLVM tools. The full tool reference is in
[tools/portc/README.md](https://github.com/dtcxzyw/pllvm/blob/main/tools/portc/README.md).

## Quick start

```sh
portc new libyaml \
  --source /path/to/yaml-0.2.5.tar.gz \
  --sha256 c642ae9b75fee120b2d96c712538bd2cf283228d2337df2cf2988e3c02678ef4 \
  --configure './configure --disable-shared' \
  --build 'make' --cflags '-O2 -g'
```

`new` unpacks the local archive, runs the native build, translates the C
translation units, and builds the generated package under `libyaml` in the
current directory. Pass `--no-build` to stop after generation.

`--source` is a local archive path. Once `vendor/` exists, `fetch` reuses it.
`generate` and `build` do not unpack archives; they use the existing `vendor/`
and `build/native-src/` trees. The generated package never downloads anything.

`--pllvm` defaults to `pllvm` on `PATH`; pass another compiler path when needed.
`--llvm-bin` defaults to the LLVM tools on `PATH`.

The generated project is ordinary pllvm:

```sh
cd libyaml
pllvm build --release
```

## What it does

1. Uses the local upstream archive named by `[upstream] source`, verifies its
   SHA-256, and unpacks it into `vendor/`.
2. Copies the tree to `build/native-src/` and runs the native configure and
   build commands.
3. Wraps the compiler and linker to record every command, so make, autotools,
   CMake, and Meson builds can be replayed.
4. Compiles each C translation unit with clang, then runs SROA and `instnamer`.
5. Adds C struct field names, integer macro constants, and source comments
   where they can be mapped reliably.
6. Writes `pllvm.toml`, a main module for each executable, shared support
   modules, a `Makefile`, and a `README.md`.
7. Builds the package unless `--no-build` is passed.

The frontend optimization level is `[translate] opt_level`, default `auto`,
which follows the native build's `-O` flag and falls back to `-O2`. This is
separate from the generated package's normal `[profile.*] opt-level`.

## Generated project

```text
libyaml/
  portc.toml       generation recipe
  pllvm.toml       normal package manifest
  src/
    run-parser.pll
    port/
      src/api.pll
      ...
  vendor/          unmodified upstream release
  build/
    native-src/    native build used for command discovery
```

`portc.toml` is generator input only. `pllvm build` reads only `pllvm.toml`.
Everything under `src/` that is not a declared library or binary is
precompiled as a support module and linked into the package binaries.

## Commands

```sh
portc new NAME --source ARCHIVE [options]  # unpack, generate, and build
portc generate RECIPE                      # regenerate the package
portc build RECIPE [--regenerate]          # regenerate if asked, then build
portc fetch RECIPE                         # unpack the local archive only
portc clean RECIPE                         # remove pllvm build output
```

Common options:

- `--skip-native` reuses the native tree and command log.
- `--rebuild-native` deletes and rebuilds the native tree.
- `--reconfigure` reruns `[native] configure`.
- `--target NAME` ports one native executable; the default is all.
- `--link-arg ARG` adds a final linker argument.
- `--no-macros` disables integer macro and enum constants.
- `--no-fields` disables C struct field names and GEP rewriting.
- `--opt-level auto|-O2|-O3` selects the frontend IR level.
- `--pllvm`, `--clang`, `--cxx`, and `--llvm-bin` select the tools when they are
  not on `PATH`.

## Translation details

- **Comments** are copied from C source where a declaration or instruction
  location can be mapped. Comment extraction is best effort per location.
- **Struct fields** are named in generated LLVM types, and positional GEP
  indices are rewritten to field designators where the record layout is
  unambiguous. Global byte-offset GEPs are rewritten when the base has a known
  record type; local byte-offset GEPs stay numeric.
- **Integer macros** such as `#define MAX_CLIENTS 128` become named, storage-free
  pllvm constants. Enum constants are handled the same way.
- **`__FILE__`** is replaced with pllvm's built-in `@__FILE__` global. `__LINE__`
  and `__func__` are expanded by clang; `__DATE__` and `__TIME__` follow the
  upstream build timestamp.

The generated project uses normal profiles, so `opt-level`, `lto`, debug info,
stripping, codegen units, PGO fields, and `[profile.*.cfg]` work as they do for
any other package.

## Recipe

`portc.toml` records the upstream source, native build, and translation
settings:

```toml
[upstream]
name = "libyaml"
version = "0.2.5"
source = "/path/to/yaml-0.2.5.tar.gz"
sha256 = "..."
license = "MIT"
license_file = "License"
description = "YAML 1.1 parser and emitter"

[native]
configure = ["./configure --disable-shared"]
build = ["make"]
stamp = "Makefile"
build_dir = "."
cflags = "-O2 -g"

[translate]
targets = []
opt_level = "auto"
cflags = []
strip = []
link_args = []
macros = true
fields = true
```

Placeholders in native commands are `{cc}`, `{cxx}`, `{cflags}`, `{jobs}`, and
`{native_src}`.

## Limits

- C only. C++ compile commands are skipped, and a target that needs them fails.
- Static builds are the reliable path. A target that needs a project-local
  shared library is reported instead of silently linking the native library.
- Builds that invoke `ld` directly or generate linker scripts need manual work.
- Every non-entry support module is linked into every binary. Projects that need
  disjoint object sets per binary need a custom build script.
- Tests are out of scope; the generated package builds and runs, but portc does
  not create a differential test harness.
