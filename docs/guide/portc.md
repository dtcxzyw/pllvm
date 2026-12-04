# Porting C with portc

`portc` turns an upstream C build into a normal pllvm package. It is a
generator, not a second build system: the result has `pllvm.toml` and
`src/*.pll` and is built with the ordinary `pllvm build` command.

It lives in `tools/portc/` and is run from a source checkout. The full tool
reference is in
[tools/portc/README.md](https://github.com/dtcxzyw/pllvm/blob/main/tools/portc/README.md).

## Quick start

```sh
python3 tools/portc/portc.py new libyaml \
  --url https://pyyaml.org/download/libyaml/yaml-0.2.5.tar.gz \
  --sha256 c642ae9b75fee120b2d96c712538bd2cf283228d2337df2cf2988e3c02678ef4 \
  --configure './configure --disable-shared' \
  --build 'make' --cflags '-O2 -g'
```

`new` fetches the archive, performs the native build, translates the C
translation units, and builds the generated package under `work/libyaml`.
Pass `--no-build` to stop after generation.

`--url` can also be a path to a local archive. Once `vendor/` exists, `fetch`
reuses it. `generate` and `build` do not fetch archives; they use the local
`vendor/` and `build/native-src/` trees. The generated package never downloads
anything; only bootstrapping a missing vendor tree needs the archive.

The generated project is ordinary pllvm:

```sh
cd work/libyaml
pllvm build --release
```

## What it does

1. Obtains the upstream archive in `vendor/` and verifies its SHA-256.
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
work/libyaml/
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
portc.py new NAME --url URL [options]   # fetch, generate, and build
portc.py generate RECIPE                # regenerate the package
portc.py build RECIPE [--regenerate]    # regenerate if asked, then build
portc.py fetch RECIPE                   # download and unpack only
portc.py clean RECIPE                   # remove pllvm build output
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
  not in the development build layout.

## Translation details

- **Comments** are copied from C source where a declaration or instruction
  location can be mapped. Comment extraction is best effort per location.
- **Struct fields** are named in generated LLVM types, and positional GEP
  indices are rewritten to field designators where the record layout is
  unambiguous.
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
url = "https://pyyaml.org/download/libyaml/yaml-0.2.5.tar.gz"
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
